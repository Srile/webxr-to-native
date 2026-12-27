#include "net/http.h"
#include "net/http_body.h"
#include "core/log.h"
namespace host {

void Http::init(JavaVM* vm, Loop* loop, std::vector<std::string> allow) {
  vm_ = vm; loop_ = loop; allow_ = std::move(allow);
  for (int i = 0; i < 4; ++i) threads_.emplace_back([this] { worker(); });
}

// HttpURLConnection has no cross-thread abort that is safe from an unattached thread: the transfers in flight see
// stop_ instead, between hops and between the 64 KiB reads of a body (perform), so a quit waits for one read at most.
void Http::cancelInflight() {}

void Http::worker() {
  JNIEnv* env = nullptr; JavaVMAttachArgs args{JNI_VERSION_1_6, "host-http", nullptr}; vm_->AttachCurrentThread(&env, &args);
  for (;;) {
    std::pair<HttpRequest, std::function<void(HttpResponse)>> job;
    { std::unique_lock<std::mutex> lk(mu_); cv_.wait(lk, [&] { return stop_ || !q_.empty(); }); if (stop_ && q_.empty()) break; job = std::move(q_.front()); q_.pop(); }
    HttpResponse r = perform(env, job.first);
    auto cb = job.second; loop_->post([cb, r] { cb(r); });
  }
  vm_->DetachCurrentThread();
}

namespace {
// A Java string as UTF-8 (empty for null); frees the local reference.
std::string utf8(JNIEnv* env, jstring s) {
  if (!s) return {};
  const char* c = env->GetStringUTFChars(s, nullptr); std::string out = c ? c : ""; if (c) env->ReleaseStringUTFChars(s, c);
  env->DeleteLocalRef(s); return out;
}
bool failed(JNIEnv* env) { if (!env->ExceptionCheck()) return false; env->ExceptionClear(); return true; }
// A failed step of a request: the pending Java exception (if one) goes to the host log with what was being done, and
// is cleared. The page gets a fixed string instead (`what`, in HttpResponse::error): Throwable.toString() names local
// and peer addresses and ports ("failed to connect to /10.0.0.2 (port 443) from /192.168.1.7 (port 51324)"), and
// Conscrypt's messages carry native pointers ("ssl=0x7b4c1e8a08: I/O error during system call").
bool failedAt(JNIEnv* env, const char* what, const std::string& url) {
  if (!env->ExceptionCheck()) return false;
  jthrowable ex = env->ExceptionOccurred();
  env->ExceptionClear();
  std::string msg;
  jclass cls = ex ? env->GetObjectClass(ex) : nullptr;
  if (cls) {
    jmethodID toStr = env->GetMethodID(cls, "toString", "()Ljava/lang/String;");
    jstring s = toStr ? (jstring)env->CallObjectMethod(ex, toStr) : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear(); else msg = utf8(env, s);
    env->DeleteLocalRef(cls);
  }
  if (ex) env->DeleteLocalRef(ex);
  HOST_LOGW("http: %s %s: %s", what, url.c_str(), msg.empty() ? "(no exception text)" : msg.c_str());
  return true;
}

// One request on one URL, redirects not followed: the response, and in `next` the absolute Location of a 3xx
// (resolved against `url` by java.net.URL), which the caller follows or not.
HttpResponse once(JNIEnv* env, const std::atomic<bool>& stop, const std::string& url, const std::string& method, const std::string* body,
                  const std::vector<std::pair<std::string, std::string>>& headers, bool dropAuth, std::string& next) {
  HttpResponse out; out.url = url; env->PushLocalFrame(32);
  jclass URL = env->FindClass("java/net/URL"), HUC = env->FindClass("java/net/HttpURLConnection");
  jmethodID urlCtor = env->GetMethodID(URL, "<init>", "(Ljava/lang/String;)V");
  jobject u = nullptr, conn = nullptr;
  jstring jurl = env->NewStringUTF(url.c_str());
  u = env->NewObject(URL, urlCtor, jurl);
  if (failed(env) || !u) { out.error = "bad url"; goto done; }
  conn = env->CallObjectMethod(u, env->GetMethodID(URL, "openConnection", "()Ljava/net/URLConnection;"));
  if (failedAt(env, "openConnection failed", url) || !conn) { out.error = "openConnection failed"; goto done; }
  if (!env->IsInstanceOf(conn, HUC)) { out.error = "not an http(s) URL: " + url; goto done; }  // file:, jar: ... (network.allow "*")
  {
    jstring m = env->NewStringUTF(method.c_str());
    env->CallVoidMethod(conn, env->GetMethodID(HUC, "setRequestMethod", "(Ljava/lang/String;)V"), m);
    if (failed(env)) { out.error = "unsupported method " + method; goto done; }  // ProtocolException (PATCH, ...)
    env->DeleteLocalRef(m);
  }
  env->CallVoidMethod(conn, env->GetMethodID(HUC, "setConnectTimeout", "(I)V"), 15000);
  env->CallVoidMethod(conn, env->GetMethodID(HUC, "setReadTimeout", "(I)V"), 30000);
  // Every hop comes back to Http::perform, which checks it against network.allow before following it.
  env->CallVoidMethod(conn, env->GetMethodID(HUC, "setInstanceFollowRedirects", "(Z)V"), JNI_FALSE);
  {
    jmethodID setHeader = env->GetMethodID(HUC, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V");
    for (auto& h : headers) {
      if (!Http::sendsHeader(h.first, dropAuth)) continue;
      jstring k = env->NewStringUTF(h.first.c_str()), v = env->NewStringUTF(h.second.c_str());
      env->CallVoidMethod(conn, setHeader, k, v); failed(env);  // a header Java refuses is left out, as before
      env->DeleteLocalRef(k); env->DeleteLocalRef(v);
    }
  }
  if (body) {
    env->CallVoidMethod(conn, env->GetMethodID(HUC, "setDoOutput", "(Z)V"), JNI_TRUE);
    jobject os = env->CallObjectMethod(conn, env->GetMethodID(HUC, "getOutputStream", "()Ljava/io/OutputStream;"));
    if (failedAt(env, "connection failed", url) || !os) { out.error = "connection failed"; goto done; }
    jclass OS = env->FindClass("java/io/OutputStream"); jbyteArray arr = env->NewByteArray((jsize)body->size()); env->SetByteArrayRegion(arr, 0, (jsize)body->size(), (const jbyte*)body->data());
    env->CallVoidMethod(os, env->GetMethodID(OS, "write", "([B)V"), arr);
    bool wrote = !failedAt(env, "write failed", url);
    if (wrote) { env->CallVoidMethod(os, env->GetMethodID(OS, "close", "()V")); wrote = !failedAt(env, "write failed", url); }
    if (!wrote) { out.error = "write failed"; goto done; }
  }
  out.status = env->CallIntMethod(conn, env->GetMethodID(HUC, "getResponseCode", "()I"));
  if (failedAt(env, "connection failed", url) || out.status < 0) { out.status = 0; out.error = "connection failed"; goto done; }
  out.statusText = utf8(env, (jstring)env->CallObjectMethod(conn, env->GetMethodID(HUC, "getResponseMessage", "()Ljava/lang/String;"))); failed(env);
  {
    jmethodID hk = env->GetMethodID(HUC, "getHeaderFieldKey", "(I)Ljava/lang/String;"), hv = env->GetMethodID(HUC, "getHeaderField", "(I)Ljava/lang/String;");
    for (int i = 0; i < 200; ++i) {
      jstring k = (jstring)env->CallObjectMethod(conn, hk, i), v = (jstring)env->CallObjectMethod(conn, hv, i);
      if (failed(env) || !v) { if (k) env->DeleteLocalRef(k); break; }
      if (!k) { env->DeleteLocalRef(v); continue; }  // the status line
      std::string ks = utf8(env, k); out.headers.push_back({ks, utf8(env, v)});
    }
  }
  if (out.status >= 300 && out.status < 400 && out.status != 304) {
    jstring locKey = env->NewStringUTF("Location");
    jstring loc = (jstring)env->CallObjectMethod(conn, env->GetMethodID(HUC, "getHeaderField", "(Ljava/lang/String;)Ljava/lang/String;"), locKey);
    if (!failed(env) && loc) {
      jmethodID rel = env->GetMethodID(URL, "<init>", "(Ljava/net/URL;Ljava/lang/String;)V");
      jobject abs = env->NewObject(URL, rel, u, loc);
      if (!failed(env) && abs) next = utf8(env, (jstring)env->CallObjectMethod(abs, env->GetMethodID(URL, "toString", "()Ljava/lang/String;")));
      failed(env);
      if (!next.empty()) goto done;  // followed by the caller: the redirect's own body is not read
    }
  }
  // No body follows a 204 or a 304, and none is read: for a 304 that carries the Content-Length of the entity it stands
  // for (which it may), HttpURLConnection would wait for those bytes until the read timeout and the fetch would fail.
  if (out.status == 204 || out.status == 304) goto done;
  {
    jobject is = env->CallObjectMethod(conn, env->GetMethodID(HUC, out.status >= 400 ? "getErrorStream" : "getInputStream", "()Ljava/io/InputStream;"));
    if (failedAt(env, "stream open failed", url)) {
      out.error = "stream open failed";
      out.body.clear();
      out.status = 0;
      goto done;
    }
    if (is) {
      jclass IS = env->FindClass("java/io/InputStream"); jmethodID rd = env->GetMethodID(IS, "read", "([B)I"); jbyteArray buf = env->NewByteArray(65536);
      http_body::readAll(method, out, [&](std::string& dst, std::string& err) -> int {
        if (stop.load()) { err = "cancelled"; return -2; }
        jint n = env->CallIntMethod(is, rd, buf);
        if (failedAt(env, "read failed", url)) { err = "read failed"; return -2; }
        if (n < 0) return -1;
        if (n == 0) return 0;
        size_t at = dst.size();
        dst.resize(at + (size_t)n);
        env->GetByteArrayRegion(buf, 0, n, (jbyte*)dst.data() + at);
        if (failedAt(env, "read failed", url)) { err = "read failed"; return -2; }
        return (int)n;
      });
      env->CallVoidMethod(is, env->GetMethodID(IS, "close", "()V")); failed(env);
    } else if (out.status < 400) {
      http_body::readAll(method, out, [](std::string&, std::string&) { return -1; });
    }
  }
done:
  if (conn && env->IsInstanceOf(conn, HUC)) { env->CallVoidMethod(conn, env->GetMethodID(HUC, "disconnect", "()V")); failed(env); }
  env->PopLocalFrame(nullptr);
  return out;
}
}  // namespace

// Redirects are followed here one hop at a time (HttpURLConnection's own following would check only the first URL
// against network.allow): Http::redirect (net/http_common.cpp) decides each hop, as net/http_curl.cpp does.
HttpResponse Http::perform(JNIEnv* env, const HttpRequest& r) {
  std::string url = r.url, method = r.method; bool sendBody = !r.body.empty(), dropAuth = false;
  for (int hop = 0; ; ++hop) {
    if (stop_) { HttpResponse out; out.error = "cancelled"; return out; }
    std::string next;
    HttpResponse out = once(env, stop_, url, method, sendBody ? &r.body : nullptr, r.headers, dropAuth, next);
    if (!out.error.empty() || next.empty()) return out;
    if (!redirect(hop, r.url, next, out.status, method, sendBody, dropAuth, out)) return out;
    url = next;
  }
}
}
