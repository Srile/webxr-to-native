// The GL program binary cache bound to GLES and to __native (gl/program_cache.h; the logic is core/program_cache.h).
// Not including gl/gl_proxy.h is deliberate: everything here already runs on the thread that owns the GL context.
#include "gl/program_cache.h"
#include "gl/webgl_bind.h"
#include "core/log.h"
#include "core/program_cache.h"
#include "js/bind.h"
#include "js/natives.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace host {
namespace pgc {
namespace {

// install (the page's thread, before its first GL call) -> the GL thread's first shader or program call.
std::atomic<bool> g_wanted{false};
std::mutex g_cfgMu; std::string g_cfgDir, g_cfgBuild; uint64_t g_cfgMaxBytes = 0;

// The driver, one GL call for one.
struct DriverGl : pgcache::Driver {
  bool isShader(uint32_t s) override { return glIsShader(s) == GL_TRUE; }
  bool isProgram(uint32_t p) override { return glIsProgram(p) == GL_TRUE; }
  void shaderSource(uint32_t s, const char* src, int32_t len) override { glShaderSource(s, 1, &src, &len); }
  void compileShader(uint32_t s) override { glCompileShader(s); }
  void getShaderiv(uint32_t s, uint32_t pname, int32_t* out) override { glGetShaderiv(s, pname, out); }
  std::string getShaderInfoLog(uint32_t s) override {
    GLint len = 0; glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
    std::string buf((size_t)(len > 0 ? len : 0) + 1, '\0'); GLsizei got = 0;
    glGetShaderInfoLog(s, (GLsizei)buf.size(), &got, buf.data());
    buf.resize(got > 0 ? (size_t)got : 0);
    return buf;
  }
  void detachShader(uint32_t p, uint32_t s) override { glDetachShader(p, s); }
  void deleteShader(uint32_t s) override { glDeleteShader(s); }
  int attachedShaders(uint32_t p, uint32_t* out, int max) override { GLsizei n = 0; glGetAttachedShaders(p, max, &n, out); return n; }
  void bindAttribLocation(uint32_t p, uint32_t index, const char* name) override { glBindAttribLocation(p, index, name); }
  void transformFeedbackVaryings(uint32_t p, int32_t count, const char* const* names, uint32_t mode) override { glTransformFeedbackVaryings(p, count, names, mode); }
  void deleteProgram(uint32_t p) override { glDeleteProgram(p); }
  bool programDeleteStatus(uint32_t p) override { GLint st = GL_FALSE; glGetProgramiv(p, GL_DELETE_STATUS, &st); return st == GL_TRUE; }
  uint32_t derivativeHint() override { GLint h = 0; glGetIntegerv(GL_FRAGMENT_SHADER_DERIVATIVE_HINT, &h); return (uint32_t)h; }
  void linkProgram(uint32_t p, bool retrievable) override {
    if (retrievable) glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(p);
  }
  bool linkStatus(uint32_t p) override { GLint st = GL_FALSE; glGetProgramiv(p, GL_LINK_STATUS, &st); return st == GL_TRUE; }
  bool programBinary(uint32_t p, uint32_t format, const void* data, size_t size) override {
    glProgramBinary(p, format, data, (GLsizei)size);
    return linkStatus(p);
  }
  bool getProgramBinary(uint32_t p, uint32_t& format, std::string& b) override {
    GLint len = 0; glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0 || (size_t)len > pgcache::kMaxBinaryBytes) return false;
    b.resize((size_t)len); GLsizei got = 0; GLenum f = 0;
    glGetProgramBinary(p, len, &got, &f, b.data());
    if (got <= 0) return false;
    b.resize((size_t)got); format = f;
    return true;
  }
  // Only whether each name is there at all: the first bytes are enough (core/gl_names.h reads whole names).
  bool namesSound(uint32_t p) override {
    char buf[8]; GLsizei len = 0; GLint size = 0, n = 0; GLenum type = 0;
    glGetProgramiv(p, GL_ACTIVE_UNIFORMS, &n); if (n < 0) return false;
    for (GLint i = 0; i < n; ++i) { buf[0] = 0; glGetActiveUniform(p, (GLuint)i, sizeof buf, &len, &size, &type, buf); if (!buf[0]) return false; }
    n = 0; glGetProgramiv(p, GL_ACTIVE_ATTRIBUTES, &n); if (n < 0) return false;
    for (GLint i = 0; i < n; ++i) { buf[0] = 0; glGetActiveAttrib(p, (GLuint)i, sizeof buf, &len, &size, &type, buf); if (!buf[0]) return false; }
    n = 0; glGetProgramiv(p, GL_ACTIVE_UNIFORM_BLOCKS, &n); if (n < 0) return false;
    for (GLint i = 0; i < n; ++i) { buf[0] = 0; glGetActiveUniformBlockName(p, (GLuint)i, sizeof buf, &len, buf); if (!buf[0]) return false; }
    return true;
  }
};

// The GL thread's own state.
enum class State { Unset, On, Off };
std::atomic<State> g_state{State::Unset};  // written there; shaderCacheStats reads it
pgcache::Stats g_stats;
DriverGl g_driver;
pgcache::DiskStore g_store;
std::unique_ptr<pgcache::ProgramCache> g_cache;
// Time inside the shader calls and the link calls below, cache or no cache (shaderCacheStats, for comparing the two).
std::atomic<uint64_t> g_shaderUs{0}, g_linkUs{0};
struct Timed {
  std::atomic<uint64_t>& into; std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  explicit Timed(std::atomic<uint64_t>& a) : into(a) {}
  ~Timed() { into.fetch_add((uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed); }
};

std::string glStr(GLenum name) { const char* s = (const char*)glGetString(name); return s ? s : ""; }

// The first shader or program call: the driver's binary formats and strings, and the folder. Off for good when any
// is missing, or when the folder says the cache killed this build before.
void init() {
  g_state.store(State::Off, std::memory_order_relaxed);
  std::string dir, build; pgcache::DiskStore::Limits limits;
  { std::lock_guard<std::mutex> l(g_cfgMu); dir = g_cfgDir; build = g_cfgBuild; limits.maxBytes = g_cfgMaxBytes; }
  GLint n = 0; glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &n);
  if (n <= 0) { HOST_LOGI("gl program cache off: the driver lists no program binary format"); return; }
  std::vector<GLint> f((size_t)n, 0); glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, f.data());
  std::vector<uint32_t> formats; for (GLint x : f) formats.push_back((uint32_t)x);
  const std::string renderer = glStr(GL_RENDERER), version = glStr(GL_VERSION);
  const pgcache::Digest env = pgcache::envDigest(glStr(GL_VENDOR), renderer, version, build);
  using Open = pgcache::DiskStore::Open;
  const Open opened = g_store.open(dir, env, limits, [] { return (uint64_t)wgl::drawCalls.load(std::memory_order_relaxed); });
  if (opened == Open::Failed) { HOST_LOGW("gl program cache off: %s: %s", dir.c_str(), g_store.error().c_str()); return; }
  if (opened == Open::Disabled) {
    HOST_LOGW("gl program cache off: %u launches of this build in a row died while a program binary was loading; it stays off until the app or the driver is updated", g_store.crashes());
    return;
  }
  if (opened == Open::Recovered)
    HOST_LOGW("gl program cache: the last launch died while a program binary was loading; the cache starts empty (after %u such launches in a row it stays off)", limits.maxCrashes);
  g_cache = std::make_unique<pgcache::ProgramCache>(g_driver, g_store, g_stats, env, std::move(formats));
  g_state.store(State::On, std::memory_order_relaxed);
  HOST_LOGI("gl program cache: %s%s (%d binary format%s, at most %llu MB; %s, %s)", dir.c_str(), opened == Open::Emptied ? ", empty for this build and driver" : "",
            n, n == 1 ? "" : "s", (unsigned long long)(limits.maxBytes >> 20), renderer.c_str(), version.c_str());
}

// The cache when host.json asks for one and the driver and the folder allow it; null: the GL call is made as it is.
inline pgcache::ProgramCache* cache() {
  if (!g_wanted.load(std::memory_order_relaxed)) return nullptr;
  if (g_state.load(std::memory_order_relaxed) == State::Unset) init();
  return g_cache.get();
}

void stats(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Object> o = v8::Object::New(iso);
  auto num = [&](const char* k, double v) { bind::setNum(ctx, o, k, v); };
  const pgcache::DiskStore::Counts& c = g_store.counts();
  // enabled: host.json (or the property) asks for it. active: the driver and the folder allow it (known after the first shader call).
  bind::set(ctx, o, "enabled", v8::Boolean::New(iso, g_wanted.load(std::memory_order_relaxed)));
  bind::set(ctx, o, "active", v8::Boolean::New(iso, g_state.load(std::memory_order_relaxed) == State::On));
  num("hits", g_stats.hits.load(std::memory_order_relaxed)); num("misses", g_stats.misses.load(std::memory_order_relaxed));
  num("bypassed", g_stats.bypassed.load(std::memory_order_relaxed)); num("refused", g_stats.refused.load(std::memory_order_relaxed));
  num("corrupt", g_stats.corrupt.load(std::memory_order_relaxed)); num("stored", g_stats.stored.load(std::memory_order_relaxed));
  num("written", c.written.load(std::memory_order_relaxed)); num("evicted", c.evicted.load(std::memory_order_relaxed));
  num("dropped", c.dropped.load(std::memory_order_relaxed) + c.failed.load(std::memory_order_relaxed));
  num("files", c.files.load(std::memory_order_relaxed)); num("bytes", (double)c.bytes.load(std::memory_order_relaxed));
  num("compiles", g_stats.compiles.load(std::memory_order_relaxed)); num("compilesSkipped", g_stats.compilesSkipped.load(std::memory_order_relaxed));
  num("shaderMs", (double)g_shaderUs.load(std::memory_order_relaxed) / 1000.0); num("linkMs", (double)g_linkUs.load(std::memory_order_relaxed) / 1000.0);
  (void)o->SetIntegrityLevel(ctx, v8::IntegrityLevel::kFrozen);
  a.GetReturnValue().Set(o);
}

}  // namespace

void shaderSource(uint32_t shader, const char* src, int32_t len) {
  Timed t(g_shaderUs);
  if (auto* c = cache()) c->shaderSource(shader, src, len); else glShaderSource(shader, 1, &src, &len);
}

void compileShader(uint32_t shader) {
  Timed t(g_shaderUs);
  if (auto* c = cache()) c->compileShader(shader); else glCompileShader(shader);
}

void detachShader(uint32_t program, uint32_t shader) {
  if (auto* c = cache()) c->detachShader(program, shader); else glDetachShader(program, shader);
}

void deleteShader(uint32_t shader) {
  if (auto* c = cache()) c->deleteShader(shader); else glDeleteShader(shader);
}

void getShaderiv(uint32_t shader, uint32_t pname, int32_t* out) {
  Timed t(g_shaderUs);
  if (auto* c = cache()) c->getShaderiv(shader, pname, out); else glGetShaderiv(shader, pname, out);
}

std::string getShaderInfoLog(uint32_t shader) {
  Timed t(g_shaderUs);
  if (auto* c = cache()) return c->getShaderInfoLog(shader);
  return g_driver.getShaderInfoLog(shader);
}

void linkProgram(uint32_t program) {
  Timed t(g_linkUs);
  auto* c = cache();
  if (!c) { glLinkProgram(program); return; }
  if (c->linkProgram(program) == pgcache::Outcome::Refused)
    HOST_LOGW("gl program cache: the driver did not take a program's binary back, or gave a program that cannot name its uniforms, attributes or blocks; it is linked from its shaders");
}

void bindAttribLocation(uint32_t program, uint32_t index, const char* name) {
  if (auto* c = cache()) c->bindAttribLocation(program, index, name); else glBindAttribLocation(program, index, name);
}

void transformFeedbackVaryings(uint32_t program, int32_t count, const char* const* names, uint32_t mode) {
  if (auto* c = cache()) c->transformFeedbackVaryings(program, count, names, mode); else glTransformFeedbackVaryings(program, count, names, mode);
}

void deleteProgram(uint32_t program) {
  if (auto* c = cache()) c->deleteProgram(program); else glDeleteProgram(program);
}

void install(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  bool on = svc.config && svc.config->at("gl").bo("programCache", false);
#ifdef __ANDROID__
  // A/B without repacking, as debug.webxr.glthread: `adb shell setprop debug.webxr.programcache 1` (or 0) before launch.
  { char v[PROP_VALUE_MAX] = {}; if (__system_property_get("debug.webxr.programcache", v) > 0 && (v[0] == '0' || v[0] == '1')) { on = v[0] == '1'; HOST_LOGI("gl program cache %s (debug.webxr.programcache)", on ? "on" : "off"); } }
#endif
  on = on && !svc.filesDir.empty();
  {
    std::lock_guard<std::mutex> l(g_cfgMu);
    g_cfgDir = on ? pgcache::cacheDirFor(svc.filesDir) : std::string(); g_cfgBuild = svc.appBuild;
    const double mb = svc.config ? svc.config->at("gl").n("programCacheMB", 32) : 32;
    g_cfgMaxBytes = (uint64_t)std::min(1024.0, std::max(1.0, mb)) << 20;
  }
  g_wanted.store(on, std::memory_order_relaxed);
  // Read-only: the page cannot replace or delete it.
  v8::Isolate* iso = isolateOf(ctx);
  v8::Local<v8::Function> f = v8::Function::New(ctx, stats).ToLocalChecked();
  f->SetName(bind::str(iso, "shaderCacheStats"));
  (void)native->DefineOwnProperty(ctx, bind::str(iso, "shaderCacheStats"), f, (v8::PropertyAttribute)(v8::ReadOnly | v8::DontDelete));
}

}  // namespace pgc
}  // namespace host
