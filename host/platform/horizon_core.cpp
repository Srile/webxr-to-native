// Meta's Rate and Review → __native.platform.rateAndReview(): the one request this host makes of what Meta ships in
// its Unity and Android (Kotlin) SDKs and not in the native C one that meta_platform.cpp opens. Neither of those
// SDKs implements such a request. Each hands a module name, a request name and a JSON string to one Java class and
// reads JSON back, and that class is Horizon OS's, lent to an app whose manifest declares the supplement
// (android/app/src/metaplatform/AndroidManifest.xml, merged for a game with app.metaAppId and
// platform.rateAndReview):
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
// name). The class is in an APK of the OS (a shared library of this app, by that manifest element), not in this
// one, so this app without Java reaches it over JNI. Its own class loader does not have it: Android gives an app
// with android:hasCode="false" a loader with no code path and no shared libraries (seen on Horizon OS v210:
// ClassNotFoundException, DexPathList[[]]). So the classes come from a PathClassLoader over the files the package
// manager lists as this app's shared libraries (ApplicationInfo.sharedLibraryFiles), which is what the framework
// would have built for an app with code.
//
// The page reaches exactly that one request. A general (module, request, json) native would hand every script in
// the page the rest of the platform service under the app's identity (Meta's users module alone has
// get_access_token, get_user_proof, get_linked_accounts, launch_block_flow), so there is none: module, request,
// payload and the app id (host.json app.metaAppId) are this file's, and the native takes no argument.
//
//   rateAndReview()   resolves { code, message }: the answer's status (0 is success) and its message. Rejects when
//                     there was nothing to ask (a Horizon OS without the supplement, a setup that threw or did not
//                     come back in CONNECT_TIMEOUT), or nothing answered in ANSWER_TIMEOUT.
//
// Connected at the first call, on a thread of its own (setup binds the platform service); a failed connection is
// tried again at the next call, an absent supplement is not. Answers are popped in horizonCoreTick, on the JS
// thread. The connection is the process's.
#ifdef __ANDROID__
#include "platform/horizon_core.h"
#include "js/natives.h"
#include "js/bind.h"
#include "js/engine.h"
#include "core/json.h"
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
// The request, as Meta's rate-and-review-kotlin 0.2.2 makes it (RateAndReview.rateAndReviewLauncher: API version 1,
// an empty payload) through core-kotlin's driver (cookie -1: none).
const char* const REVIEW_MODULE = "rate_and_review";
const char* const REVIEW_REQUEST = "rate_and_review_launcher";
const jint REVIEW_API_VERSION = 1, NO_COOKIE = -1;
#if defined(__aarch64__)
const char* const ABI = "arm64-v8a";
#elif defined(__x86_64__)
const char* const ABI = "x86_64";
#elif defined(__arm__)
const char* const ABI = "armeabi-v7a";
#else
const char* const ABI = "x86";
#endif
// The core keeps its own deadlines and answers with an error when one passes (Horizon OS v210's: 30 s to open the
// session in setup, 30 s for a request, 6 minutes for one it knows to show a dialog). These two are longer, for a
// core that does not keep its word: a setup that never comes back must not hold the page's promise for good, and a
// request nothing answers is let go of and no longer polled for.
const std::chrono::seconds CONNECT_TIMEOUT{45};
const std::chrono::minutes ANSWER_TIMEOUT{10};
// How often the answers are looked for while a request waits: a JNI call, not one per frame.
const std::chrono::milliseconds POLL_EVERY{50};

using Clock = std::chrono::steady_clock;
enum : int { Idle, Starting, Ready, Failed, Absent };  // Failed: tried again at the next call. Absent: for good.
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
bool g_bound = false;
std::string g_appId;  // host.json app.metaAppId: the app's, never the page's
struct Waiting { v8::Global<v8::Promise::Resolver> resolver; Clock::time_point deadline; };
std::vector<Waiting> g_connecting;    // rateAndReview() callers, while the setup thread runs
std::map<jlong, Waiting> g_requests;  // by the core's request id
Clock::time_point g_nextPoll;

v8::Local<v8::Value> error(v8::Isolate* iso, const std::string& msg) { return v8::Exception::Error(bind::str(iso, msg)); }

// The JS thread's JNIEnv. A thread the JVM does not know is attached once, for its life (detached as it ends), not
// at every poll.
JNIEnv* jsEnv() { thread_local JniEnv e(g_svc ? g_svc->javaVm : nullptr, "host-js"); return e.env; }

std::string utf8(JNIEnv* env, jstring s) {
  if (!s) return {};
  const char* c = env->GetStringUTFChars(s, nullptr); std::string out = c ? c : "";
  if (c) env->ReleaseStringUTFChars(s, c);
  return out;
}
// UTF-16: JNI's "UTF" calls are modified UTF-8, which breaks an answer with characters outside the BMP.
v8::Local<v8::String> toV8(v8::Isolate* iso, JNIEnv* env, jstring s) {
  v8::Local<v8::String> out = v8::String::Empty(iso);
  if (!s) return out;
  jsize n = env->GetStringLength(s); const jchar* c = env->GetStringChars(s, nullptr);
  if (c) { if (!v8::String::NewFromTwoByte(iso, (const uint16_t*)c, v8::NewStringType::kNormal, n).ToLocal(&out)) out = v8::String::Empty(iso); env->ReleaseStringChars(s, c); }
  return out;
}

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

// A class loader with the supplement in it: a PathClassLoader over this app's shared library files (the APK the OS
// lends an app that declares the supplement), its parent the activity's own loader, so an app whose loader already
// has the classes gets those. The native library path is each file's own, as the framework writes it. Null with
// `why`; `absent` when the OS lists no such file (no supplement on this Horizon OS, or a manifest without it).
jobject supplementLoader(JNIEnv* env, jobject activity, std::string& why, bool& absent) {
  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getLoader = env->GetMethodID(activityClass, "getClassLoader", "()Ljava/lang/ClassLoader;");
  jmethodID getInfo = getLoader ? env->GetMethodID(activityClass, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;") : nullptr;
  if (threw(env, "activity", why) || !getInfo) return nullptr;
  jobject parent = env->CallObjectMethod(activity, getLoader);
  if (threw(env, "getClassLoader", why)) return nullptr;
  jobject info = env->CallObjectMethod(activity, getInfo);
  if (threw(env, "getApplicationInfo", why) || !info) { if (why.empty()) why = "no application info"; return nullptr; }
  jfieldID filesField = env->GetFieldID(env->GetObjectClass(info), "sharedLibraryFiles", "[Ljava/lang/String;");
  if (threw(env, "ApplicationInfo.sharedLibraryFiles", why) || !filesField) return nullptr;
  jobjectArray files = (jobjectArray)env->GetObjectField(info, filesField);
  std::string dexPath, libraryPath;
  for (jsize i = 0, n = files ? env->GetArrayLength(files) : 0; i < n; ++i) {
    jstring s = (jstring)env->GetObjectArrayElement(files, i); std::string f = utf8(env, s);
    if (s) env->DeleteLocalRef(s);
    // The list also names native libraries ("libossdk.oculus.so"): only an archive of classes is a code path.
    const bool archive = f.size() > 4 && f[0] == '/' && f.find(':') == std::string::npos && (f.compare(f.size() - 4, 4, ".apk") == 0 || f.compare(f.size() - 4, 4, ".jar") == 0);
    if (!archive) continue;
    if (!dexPath.empty()) { dexPath += ':'; libraryPath += ':'; }
    dexPath += f; libraryPath += f + "!/lib/" + ABI;
  }
  if (dexPath.empty()) { absent = true; why = "no platform client core on this Horizon OS (the app has no shared library)"; return nullptr; }
  jclass loaderClass = env->FindClass("dalvik/system/PathClassLoader");
  jmethodID loaderInit = loaderClass ? env->GetMethodID(loaderClass, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V") : nullptr;
  if (threw(env, "PathClassLoader", why) || !loaderInit) return nullptr;
  jstring dex = env->NewStringUTF(dexPath.c_str()), lib = dex ? env->NewStringUTF(libraryPath.c_str()) : nullptr;
  if (threw(env, "PathClassLoader", why) || !lib) return nullptr;
  jobject loader = env->NewObject(loaderClass, loaderInit, dex, lib, parent);
  if (threw(env, "PathClassLoader()", why) || !loader) { if (why.empty()) why = "PathClassLoader(): null"; return nullptr; }
  return loader;
}

// Connects, on the setup thread. Returns why not (`absent`: for good), or "" with g_core filled in.
std::string connect(JNIEnv* env, jobject activity, const std::string& appId, bool& absent) {
  std::string why;
  jobject loader = supplementLoader(env, activity, why, absent);
  if (!loader) return why.empty() ? "no class loader" : why;
  jclass loaderClass = env->FindClass("java/lang/ClassLoader");
  jmethodID loadClass = loaderClass ? env->GetMethodID(loaderClass, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;") : nullptr;
  if (threw(env, "ClassLoader.loadClass", why) || !loadClass) return why.empty() ? "no ClassLoader.loadClass" : why;
  auto load = [&](const char* name) -> jclass { jstring n = env->NewStringUTF(name); return n ? (jclass)env->CallObjectMethod(loader, loadClass, n) : nullptr; };
  jclass coreClass = load(CORE_CLASS);
  if (threw(env, "no platform client core on this Horizon OS", why) || !coreClass) { absent = true; return why.empty() ? "no platform client core on this Horizon OS" : why; }
  jclass configClass = load(CONFIG_CLASS);
  if (threw(env, "platform client core", why) || !configClass) { absent = true; return why.empty() ? "platform client core: no config class" : why; }
  jclass messageClass = load(MESSAGE_CLASS);
  if (threw(env, "platform client core", why) || !messageClass) { absent = true; return why.empty() ? "platform client core: no message class" : why; }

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
  if (threw(env, "platform client core has another shape", why) || !data) { absent = true; return why.empty() ? "platform client core has another shape" : why; }

  jobject core = env->NewObject(coreClass, coreInit);
  if (threw(env, "HorizonPlatformCore()", why) || !core) return why.empty() ? "HorizonPlatformCore(): null" : why;
  jstring id = env->NewStringUTF(appId.c_str());
  jobject config = id ? env->NewObject(configClass, configInit, activity, id) : nullptr;
  if (threw(env, "AndroidHorizonPlatformConfig()", why) || !config) return why.empty() ? "AndroidHorizonPlatformConfig(): null" : why;
  env->CallVoidMethod(core, setup, config);
  if (threw(env, "setup", why)) return why;
  jlong session = env->CallLongMethod(core, getSession);
  if (threw(env, "getGlobalSessionId", why)) return why;

  // An attempt that failed left no global reference; one that got here is the process's connection.
  g_core.core = env->NewGlobalRef(core); g_core.messageClass = (jclass)env->NewGlobalRef(messageClass);
  if (!g_core.core || !g_core.messageClass) { env->ExceptionClear(); return "out of memory"; }
  g_core.makeRequest = makeRequest; g_core.messageCount = messageCount; g_core.popMessage = popMessage;
  g_core.requestId = requestId; g_core.statusCode = statusCode; g_core.statusMessage = statusMessage; g_core.data = data;
  g_core.session = session;
  return {};
}

void setupThread(void* javaVm, jobject activity, std::string appId) {
  std::string why = "no activity"; bool absent = false;
  {
    JniEnv e(javaVm, "host-horizon-core");
    if (e.env && activity) {
      // One frame for the whole connect: its local references go with it.
      if (e.env->PushLocalFrame(48) == 0) { why = connect(e.env, activity, appId, absent); e.env->PopLocalFrame(nullptr); }
      else { e.env->ExceptionClear(); why = "out of memory"; }
    }
  }
  if (why.empty()) { HOST_LOGI("Horizon platform client core: connected"); g_core.state.store(Ready); }
  else { HOST_LOGW("Horizon platform client core unavailable: %s", why.c_str()); g_core.error = why; g_core.state.store(absent ? Absent : Failed); }
}

// Makes the request for `r` and files it under the core's request id; rejects `r` when it could not be made.
void send(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::Promise::Resolver> r) {
  JNIEnv* env = jsEnv();
  if (!env || env->PushLocalFrame(8) != 0) { if (env) env->ExceptionClear(); r->Reject(ctx, error(iso, "rateAndReview: no JNI")).Check(); return; }
  std::string why; jlong id = 0;
  jstring module = env->NewStringUTF(REVIEW_MODULE), request = module ? env->NewStringUTF(REVIEW_REQUEST) : nullptr, json = request ? env->NewStringUTF("") : nullptr;
  if (!threw(env, "rateAndReview", why) && json) id = env->CallLongMethod(g_core.core, g_core.makeRequest, module, request, REVIEW_API_VERSION, json, NO_COOKIE);
  else if (why.empty()) why = "rateAndReview: out of memory";
  bool failed = !why.empty() || threw(env, "makeRequest", why);
  env->PopLocalFrame(nullptr);
  if (failed) { HOST_LOGW("Horizon platform client core: %s", why.c_str()); r->Reject(ctx, error(iso, why)).Check(); return; }
  auto it = g_requests.find(id);
  if (it != g_requests.end()) {  // an id handed out twice: the older request has no answer coming
    it->second.resolver.Get(iso)->Reject(ctx, error(iso, "rateAndReview: superseded")).Check(); g_requests.erase(it);
  }
  HOST_LOGI("rateAndReview: asked the store (request %lld)", (long long)id);
  g_requests[id] = Waiting{v8::Global<v8::Promise::Resolver>(iso, r), Clock::now() + ANSWER_TIMEOUT};
  g_nextPoll = {};
}

void pRateAndReview(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Promise::Resolver> r = v8::Promise::Resolver::New(ctx).ToLocalChecked(); a.GetReturnValue().Set(r->GetPromise());
  int state = g_core.state.load();
  // The first call, or one after a connection that failed: (another) setup thread. One at a time.
  if ((state == Idle || state == Failed) && g_core.state.compare_exchange_strong(state, Starting)) {
    std::thread(setupThread, g_svc->javaVm, (jobject)g_svc->activity, g_appId).detach();
    state = Starting;
  }
  if (state == Ready) send(iso, ctx, r);
  else if (state == Absent) r->Reject(ctx, error(iso, g_core.error)).Check();
  else g_connecting.push_back(Waiting{v8::Global<v8::Promise::Resolver>(iso, r), Clock::now() + CONNECT_TIMEOUT});
}

// Pops what the OS has answered. One local frame a message, so a burst cannot run the reference table out. A
// message that answers no request of this page's is dropped (none is expected: the core queues answers a session,
// and this client opens no session of its own to be told things on). popMessage's flag says not to wait for one.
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
      const jint code = env->GetIntField(m, g_core.statusCode);
      v8::Local<v8::String> message = toV8(iso, env, (jstring)env->GetObjectField(m, g_core.statusMessage));
      v8::Local<v8::Object> o = v8::Object::New(iso);
      bind::setNum(ctx, o, "code", code); bind::set(ctx, o, "message", message);
      { v8::String::Utf8Value text(iso, message); HOST_LOGI("rateAndReview: request %lld answered with status %d %s", (long long)it->first, (int)code, *text ? *text : ""); }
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
  g_svc = &svc; g_connecting.clear(); g_requests.clear();  // a page loaded again: what the last one waited for is not this one's
  const Json& id = svc.config->at("app").at("metaAppId");
  g_bound = svc.config->at("platform").bo("rateAndReview") && id.type == Json::String && !id.str.empty();
  if (!g_bound) return;
  g_appId = id.str;
  bind::fn(ctx, platform, "rateAndReview", pRateAndReview);
  HOST_LOGI("platform.rateAndReview: the store's rating prompt bound");
}

void horizonCoreTick(HostServices& svc) {
  if (g_connecting.empty() && g_requests.empty()) return;
  const Clock::time_point now = Clock::now();
  if (now < g_nextPoll) return;
  g_nextPoll = now + POLL_EVERY;
  const int state = g_core.state.load();
  v8::Isolate* iso = svc.engine->isolate(); v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = svc.engine->context(); v8::Context::Scope cs(ctx);
  if (!g_connecting.empty()) {
    std::vector<Waiting> callers;
    if (state != Starting) callers.swap(g_connecting);
    else for (auto it = g_connecting.begin(); it != g_connecting.end();) { if (now < it->deadline) ++it; else { callers.push_back(std::move(*it)); it = g_connecting.erase(it); } }
    for (Waiting& w : callers) {
      v8::Local<v8::Promise::Resolver> r = w.resolver.Get(iso);
      if (state == Ready) send(iso, ctx, r);
      else r->Reject(ctx, error(iso, state == Starting ? "the platform client core did not connect in time" : g_core.error)).Check();
    }
  }
  if (!g_requests.empty()) {
    if (state == Ready) { if (JNIEnv* env = jsEnv()) drain(iso, ctx, env); }
    for (auto it = g_requests.begin(); it != g_requests.end();) {
      if (now < it->second.deadline) { ++it; continue; }
      v8::Local<v8::Promise::Resolver> r = it->second.resolver.Get(iso); it = g_requests.erase(it);
      r->Reject(ctx, error(iso, "rateAndReview: no answer")).Check();
    }
  }
  iso->PerformMicrotaskCheckpoint();
}
}  // namespace host
#endif  // __ANDROID__
