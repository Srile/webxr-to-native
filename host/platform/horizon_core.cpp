// The Meta Platform SDK's newer requests → __native.platform.coreInit / coreRequest: what Meta ships in its Unity and
// Android (Kotlin) SDKs and not in the native C one that meta_platform.cpp opens. Rate and Review is the first.
// Neither of those SDKs implements such a request. Each hands a module name, a request name and a JSON string to one
// Java class and reads JSON back, and that class is Horizon OS's, added to an app whose manifest declares the
// supplement (android/app/src/metaplatform/AndroidManifest.xml, merged for a game with app.metaAppId):
//
//   horizonos.supplement.hzplatformclientcore.HorizonPlatformCore
//     <init>()
//     setup(HorizonPlatformConfig)       an AndroidHorizonPlatformConfig(Context, String appId)
//     getGlobalSessionId(): long
//     makeRequest(String module, String request, int apiVersion, String json, int cookie): long   the request's id
//     getMessageCount(long session): int
//     popMessage(long session, boolean yield): Message     fields requestId, statusCode, statusMessage, data
//
// (the signatures the Kotlin SDK's core-kotlin 0.2.2 calls; the Unity SDK's AndroidClient calls the same methods by
// name). The class is in the OS, not the APK, so this app without Java reaches it over JNI, through the activity's
// class loader.
//
//   coreInit(appId)                                  connects, on a thread of its own (setup binds the platform
//                                                    service). Resolves true; rejects with why not: a Horizon OS
//                                                    without the supplement, a setup that threw.
//   coreRequest(module, request, apiVersion, json)   resolves { code, message, data }: the answer's status (0 is
//                                                    success), its message and its JSON. Rejects when the request
//                                                    could not be made, or nothing answered in ANSWER_TIMEOUT.
//
// Answers are popped in horizonCoreTick, on the JS thread. The connection is the process's.
#ifdef __ANDROID__
#include "platform/horizon_core.h"
#include "js/natives.h"
#include "js/bind.h"
#include "js/engine.h"
#include "core/log.h"
#include "android/jni_env.h"
#include <atomic>
#include <chrono>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace host {
namespace {
const char* const CORE_CLASS = "horizonos.supplement.hzplatformclientcore.HorizonPlatformCore";
const char* const CONFIG_CLASS = "horizonos.supplement.hzplatformclientcore.AndroidHorizonPlatformConfig";
const char* const MESSAGE_CLASS = "horizonos.supplement.hzplatformclientcore.Message";
const char* const SETUP_SIG = "(Lhorizonos/supplement/hzplatformclientcore/HorizonPlatformConfig;)V";
const char* const POP_SIG = "(JZ)Lhorizonos/supplement/hzplatformclientcore/Message;";
// A request the OS never answers must not be polled for (a JNI call per loop turn) for good.
const std::chrono::seconds ANSWER_TIMEOUT{60};

enum : int { Idle, Starting, Ready, Failed };
// The connection. All but `state` is written by the setup thread before `state` leaves Starting, and only read after.
struct Core {
  std::atomic<int> state{Idle}; std::string error;
  jobject core = nullptr; jclass messageClass = nullptr;  // global refs; the class keeps the field ids valid
  jmethodID makeRequest = nullptr, messageCount = nullptr, popMessage = nullptr;
  jfieldID requestId = nullptr, statusCode = nullptr, statusMessage = nullptr, data = nullptr;
  jlong session = 0;
};
Core g_core;
HostServices* g_svc = nullptr;
struct Waiting { v8::Global<v8::Promise::Resolver> resolver; std::chrono::steady_clock::time_point deadline; };
std::vector<Waiting> g_inits;         // coreInit() callers, while the setup thread runs
std::map<jlong, Waiting> g_requests;  // by the core's request id

v8::Local<v8::Value> error(v8::Isolate* iso, const std::string& msg) { return v8::Exception::Error(bind::str(iso, msg)); }

std::string utf8(JNIEnv* env, jstring s) {
  if (!s) return {};
  const char* c = env->GetStringUTFChars(s, nullptr); std::string out = c ? c : "";
  if (c) env->ReleaseStringUTFChars(s, c);
  return out;
}
// UTF-16 both ways: JNI's "UTF" calls are modified UTF-8, which breaks a JSON answer with characters outside the BMP.
v8::Local<v8::String> toV8(v8::Isolate* iso, JNIEnv* env, jstring s) {
  v8::Local<v8::String> out = v8::String::Empty(iso);
  if (!s) return out;
  jsize n = env->GetStringLength(s); const jchar* c = env->GetStringChars(s, nullptr);
  if (c) { if (!v8::String::NewFromTwoByte(iso, (const uint16_t*)c, v8::NewStringType::kNormal, n).ToLocal(&out)) out = v8::String::Empty(iso); env->ReleaseStringChars(s, c); }
  return out;
}
jstring toJava(JNIEnv* env, v8::Isolate* iso, v8::Local<v8::Value> v) { v8::String::Value s(iso, v); return env->NewString((const jchar*)*s, *s ? s.length() : 0); }

// Clears a pending Java exception into `why` ("<what>: <its toString()>"). False when none was pending.
bool threw(JNIEnv* env, const char* what, std::string& why) {
  if (!env->ExceptionCheck()) return false;
  jthrowable t = env->ExceptionOccurred(); env->ExceptionClear();
  std::string text = "java exception";
  if (t) {
    jclass object = env->FindClass("java/lang/Object");
    jmethodID toString = object ? env->GetMethodID(object, "toString", "()Ljava/lang/String;") : nullptr;
    jstring s = toString ? (jstring)env->CallObjectMethod(t, toString) : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear(); else if (s) text = utf8(env, s);
    if (s) env->DeleteLocalRef(s);
    if (object) env->DeleteLocalRef(object);
    env->DeleteLocalRef(t);
  }
  why = std::string(what) + ": " + text;
  return true;
}

// Connects, on the setup thread. Returns why not, or "" with g_core filled in.
std::string connect(JNIEnv* env, jobject activity, const std::string& appId) {
  std::string why;
  // Through the app's class loader: FindClass on a native thread sees the boot class path only.
  jmethodID getLoader = env->GetMethodID(env->GetObjectClass(activity), "getClassLoader", "()Ljava/lang/ClassLoader;");
  if (threw(env, "getClassLoader", why)) return why;
  jobject loader = env->CallObjectMethod(activity, getLoader);
  if (threw(env, "getClassLoader", why) || !loader) return why.empty() ? "no class loader" : why;
  jclass loaderClass = env->FindClass("java/lang/ClassLoader");
  jmethodID loadClass = loaderClass ? env->GetMethodID(loaderClass, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;") : nullptr;
  if (threw(env, "ClassLoader.loadClass", why) || !loadClass) return why.empty() ? "no ClassLoader.loadClass" : why;
  auto load = [&](const char* name) { return (jclass)env->CallObjectMethod(loader, loadClass, env->NewStringUTF(name)); };
  jclass coreClass = load(CORE_CLASS);
  if (threw(env, "no platform client core on this Horizon OS", why) || !coreClass) return why.empty() ? "no platform client core on this Horizon OS" : why;
  jclass configClass = load(CONFIG_CLASS);
  if (threw(env, "platform client core", why) || !configClass) return why.empty() ? "platform client core: no config class" : why;
  jclass messageClass = load(MESSAGE_CLASS);
  if (threw(env, "platform client core", why) || !messageClass) return why.empty() ? "platform client core: no message class" : why;

  // Each lookup only after the one before it found its member: no JNI call may run with an exception pending.
  jmethodID coreInit = env->GetMethodID(coreClass, "<init>", "()V");
  jmethodID setup = coreInit ? env->GetMethodID(coreClass, "setup", SETUP_SIG) : nullptr;
  jmethodID getSession = setup ? env->GetMethodID(coreClass, "getGlobalSessionId", "()J") : nullptr;
  jmethodID makeRequest = getSession ? env->GetMethodID(coreClass, "makeRequest", "(Ljava/lang/String;Ljava/lang/String;ILjava/lang/String;I)J") : nullptr;
  jmethodID messageCount = makeRequest ? env->GetMethodID(coreClass, "getMessageCount", "(J)I") : nullptr;
  jmethodID popMessage = messageCount ? env->GetMethodID(coreClass, "popMessage", POP_SIG) : nullptr;
  jmethodID configInit = popMessage ? env->GetMethodID(configClass, "<init>", "(Landroid/content/Context;Ljava/lang/String;)V") : nullptr;
  jfieldID requestId = configInit ? env->GetFieldID(messageClass, "requestId", "J") : nullptr;
  jfieldID statusCode = requestId ? env->GetFieldID(messageClass, "statusCode", "I") : nullptr;
  jfieldID statusMessage = statusCode ? env->GetFieldID(messageClass, "statusMessage", "Ljava/lang/String;") : nullptr;
  jfieldID data = statusMessage ? env->GetFieldID(messageClass, "data", "Ljava/lang/String;") : nullptr;
  // An older supplement has another shape (an early one took a JSON string in setup): not this client's to drive.
  if (threw(env, "platform client core has another shape", why) || !data) return why.empty() ? "platform client core has another shape" : why;

  jobject core = env->NewObject(coreClass, coreInit);
  if (threw(env, "HorizonPlatformCore()", why) || !core) return why.empty() ? "HorizonPlatformCore(): null" : why;
  jobject config = env->NewObject(configClass, configInit, activity, env->NewStringUTF(appId.c_str()));
  if (threw(env, "AndroidHorizonPlatformConfig()", why) || !config) return why.empty() ? "AndroidHorizonPlatformConfig(): null" : why;
  env->CallVoidMethod(core, setup, config);
  if (threw(env, "setup", why)) return why;
  jlong session = env->CallLongMethod(core, getSession);
  if (threw(env, "getGlobalSessionId", why)) return why;

  g_core.core = env->NewGlobalRef(core); g_core.messageClass = (jclass)env->NewGlobalRef(messageClass);
  g_core.makeRequest = makeRequest; g_core.messageCount = messageCount; g_core.popMessage = popMessage;
  g_core.requestId = requestId; g_core.statusCode = statusCode; g_core.statusMessage = statusMessage; g_core.data = data;
  g_core.session = session;
  return {};
}

void setupThread(void* javaVm, jobject activity, std::string appId) {
  std::string why = "no activity";
  {
    JniEnv e(javaVm, "host-horizon-core");
    if (e.env && activity) {
      // One frame for the whole connect: its local references go with it.
      if (e.env->PushLocalFrame(32) == 0) { why = connect(e.env, activity, appId); e.env->PopLocalFrame(nullptr); }
      else { e.env->ExceptionClear(); why = "out of memory"; }
    }
  }
  if (why.empty()) { HOST_LOGI("Horizon platform client core: connected"); g_core.state.store(Ready); }
  else { HOST_LOGW("Horizon platform client core unavailable: %s", why.c_str()); g_core.error = why; g_core.state.store(Failed); }
}

void pCoreInit(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Promise::Resolver> r = v8::Promise::Resolver::New(ctx).ToLocalChecked(); a.GetReturnValue().Set(r->GetPromise());
  std::string appId = bind::string(a, 0);
  if (appId.empty()) { r->Reject(ctx, error(iso, "coreInit: no app id")).Check(); return; }
  int idle = Idle;
  if (g_core.state.compare_exchange_strong(idle, Starting)) std::thread(setupThread, g_svc->javaVm, (jobject)g_svc->activity, appId).detach();
  int state = g_core.state.load();
  if (state == Ready) r->Resolve(ctx, v8::True(iso)).Check();
  else if (state == Failed) r->Reject(ctx, error(iso, g_core.error)).Check();
  else g_inits.push_back(Waiting{v8::Global<v8::Promise::Resolver>(iso, r), {}});
}

void pCoreRequest(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Promise::Resolver> r = v8::Promise::Resolver::New(ctx).ToLocalChecked(); a.GetReturnValue().Set(r->GetPromise());
  if (g_core.state.load() != Ready || a.Length() < 2) { r->Reject(ctx, error(iso, "coreRequest: not connected")).Check(); return; }
  JniEnv e(g_svc->javaVm); JNIEnv* env = e.env;
  if (!env || env->PushLocalFrame(8) != 0) { if (env) env->ExceptionClear(); r->Reject(ctx, error(iso, "coreRequest: no JNI")).Check(); return; }
  jstring module = toJava(env, iso, a[0]), request = toJava(env, iso, a[1]);
  jstring json = toJava(env, iso, a.Length() > 3 && a[3]->IsString() ? a[3] : bind::str(iso, "{}").As<v8::Value>());
  std::string why; jlong id = 0;
  if (!threw(env, "coreRequest", why)) id = env->CallLongMethod(g_core.core, g_core.makeRequest, module, request, (jint)bind::i32(a, 2, 1), json, (jint)0);
  bool failed = !why.empty() || threw(env, "makeRequest", why);
  env->PopLocalFrame(nullptr);
  if (failed) { r->Reject(ctx, error(iso, why)).Check(); return; }
  auto it = g_requests.find(id);
  if (it != g_requests.end()) {  // an id handed out twice: the older request has no answer coming
    it->second.resolver.Get(iso)->Reject(ctx, error(iso, "coreRequest: superseded")).Check(); g_requests.erase(it);
  }
  g_requests[id] = Waiting{v8::Global<v8::Promise::Resolver>(iso, r), std::chrono::steady_clock::now() + ANSWER_TIMEOUT};
}

// Pops what the OS has answered. One local frame a message, so a burst cannot run the reference table out.
void drain(v8::Isolate* iso, v8::Local<v8::Context> ctx, JNIEnv* env) {
  std::string why;
  for (int guard = 0; guard < 64; ++guard) {
    jint n = env->CallIntMethod(g_core.core, g_core.messageCount, g_core.session);
    if (threw(env, "getMessageCount", why) || n <= 0) break;
    if (env->PushLocalFrame(8) != 0) { env->ExceptionClear(); break; }
    jobject m = env->CallObjectMethod(g_core.core, g_core.popMessage, g_core.session, (jboolean)JNI_TRUE);
    bool stop = threw(env, "popMessage", why) || !m;
    auto it = stop ? g_requests.end() : g_requests.find(env->GetLongField(m, g_core.requestId));
    if (it != g_requests.end()) {
      v8::Local<v8::Object> o = v8::Object::New(iso);
      bind::setNum(ctx, o, "code", env->GetIntField(m, g_core.statusCode));
      bind::set(ctx, o, "message", toV8(iso, env, (jstring)env->GetObjectField(m, g_core.statusMessage)));
      bind::set(ctx, o, "data", toV8(iso, env, (jstring)env->GetObjectField(m, g_core.data)));
      v8::Local<v8::Promise::Resolver> r = it->second.resolver.Get(iso); g_requests.erase(it);
      r->Resolve(ctx, o).Check();
    }
    env->PopLocalFrame(nullptr);
    if (stop) break;
  }
  if (!why.empty()) HOST_LOGW("Horizon platform client core: %s", why.c_str());
}
}  // namespace

void installHorizonCore(v8::Local<v8::Context> ctx, v8::Local<v8::Object> platform, HostServices& svc) {
  g_svc = &svc; g_inits.clear(); g_requests.clear();  // a page loaded again: what the last one waited for is not this one's
  bind::fn(ctx, platform, "coreInit", pCoreInit); bind::fn(ctx, platform, "coreRequest", pCoreRequest);
}

void horizonCoreTick(HostServices& svc) {
  if (g_inits.empty() && g_requests.empty()) return;
  int state = g_core.state.load();
  if (state == Starting && g_requests.empty()) return;
  v8::Isolate* iso = svc.engine->isolate(); v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = svc.engine->context(); v8::Context::Scope cs(ctx);
  if (state != Starting && !g_inits.empty()) {
    std::vector<Waiting> inits; inits.swap(g_inits);
    for (Waiting& w : inits) {
      v8::Local<v8::Promise::Resolver> r = w.resolver.Get(iso);
      if (state == Ready) r->Resolve(ctx, v8::True(iso)).Check(); else r->Reject(ctx, error(iso, state == Failed ? g_core.error : "coreInit: not started")).Check();
    }
  }
  if (!g_requests.empty()) {
    if (state == Ready) { JniEnv e(svc.javaVm); if (e.env) drain(iso, ctx, e.env); }
    auto now = std::chrono::steady_clock::now();
    for (auto it = g_requests.begin(); it != g_requests.end();) {
      if (now < it->second.deadline) { ++it; continue; }
      v8::Local<v8::Promise::Resolver> r = it->second.resolver.Get(iso); it = g_requests.erase(it);
      r->Reject(ctx, error(iso, "coreRequest: no answer")).Check();
    }
  }
  iso->PerformMicrotaskCheckpoint();
}
}  // namespace host
#endif  // __ANDROID__
