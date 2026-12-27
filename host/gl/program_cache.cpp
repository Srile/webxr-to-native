// The GL program binary cache bound to GLES and to __native (gl/program_cache.h; the logic is core/program_cache.h).
// Not including gl/gl_proxy.h is deliberate: everything here already runs on the thread that owns the GL context.
#include "gl/program_cache.h"
#include "gl/webgl_bind.h"
#include "core/log.h"
#include "core/program_cache.h"
#include "js/bind.h"
#include "js/natives.h"
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace host {
namespace pgc {
namespace {

pgcache::Stats g_stats;
std::mutex g_cfgMu; std::string g_cfgDir; bool g_cfgOn = false;   // install (page thread) -> the first link

// The GL thread's own state.
enum class State { Unset, On, Off };
State g_state = State::Unset;
std::string g_dir, g_vendor, g_renderer, g_version;
std::vector<uint32_t> g_formats;
std::unordered_map<uint32_t, std::map<std::string, uint32_t>> g_attribs;
std::unordered_set<uint32_t> g_varyings;
pgcache::LazyShaders g_lazy;

void compileAttached(uint32_t program) {
  if (g_lazy.empty() || !glIsProgram(program)) return;
  GLuint sh[8] = {}; GLsizei n = 0;
  glGetAttachedShaders(program, 8, &n, sh);
  for (GLsizei i = 0; i < n; ++i) g_lazy.ensureCompiled(sh[i], [](uint32_t s) { glCompileShader(s); });
}

struct DriverGl : pgcache::Gl {
  static bool linked(uint32_t p) { GLint st = GL_FALSE; glGetProgramiv(p, GL_LINK_STATUS, &st); return st == GL_TRUE; }
  bool programBinary(uint32_t p, uint32_t format, const std::string& b) override {
    glProgramBinary(p, format, b.data(), (GLsizei)b.size());
    return linked(p);
  }
  bool linkRetrievable(uint32_t p) override {
    compileAttached(p);
    glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(p);
    return linked(p);
  }
  bool getBinary(uint32_t p, uint32_t& format, std::string& b) override {
    GLint len = 0; glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0 || (size_t)len > pgcache::kMaxBinaryBytes) return false;
    b.resize((size_t)len); GLsizei got = 0; GLenum f = 0;
    glGetProgramBinary(p, len, &got, &f, b.data());
    if (got <= 0) return false;
    b.resize((size_t)got); format = f;
    return true;
  }
  bool reflectionSound(uint32_t p) override {
    GLint uniforms = 0, uniformMaxLen = 0, attribs = 0, attribMaxLen = 0;
    glGetProgramiv(p, GL_ACTIVE_UNIFORMS, &uniforms);
    glGetProgramiv(p, GL_ACTIVE_UNIFORM_MAX_LENGTH, &uniformMaxLen);
    glGetProgramiv(p, GL_ACTIVE_ATTRIBUTES, &attribs);
    glGetProgramiv(p, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &attribMaxLen);
    return pgcache::activeNamesSound(
        uniforms, uniformMaxLen,
        [&](uint32_t i, int32_t size, int32_t* len, char* buf) {
          GLsizei got = 0; GLint sz = 0; GLenum type = 0;
          glGetActiveUniform(p, (GLuint)i, (GLsizei)size, &got, &sz, &type, buf);
          *len = (int32_t)got;
        },
        attribs, attribMaxLen,
        [&](uint32_t i, int32_t size, int32_t* len, char* buf) {
          GLsizei got = 0; GLint sz = 0; GLenum type = 0;
          glGetActiveAttrib(p, (GLuint)i, (GLsizei)size, &got, &sz, &type, buf);
          *len = (int32_t)got;
        });
  }
};

std::string glStr(GLenum name) { const char* s = (const char*)glGetString(name); return s ? s : ""; }

// First link: the driver's binary formats and strings, and the folder. Off for good when any is missing.
bool ready() {
  if (g_state != State::Unset) return g_state == State::On;
  g_state = State::Off;
  { std::lock_guard<std::mutex> l(g_cfgMu); if (!g_cfgOn || g_cfgDir.empty()) return false; g_dir = g_cfgDir; }
  GLint n = 0; glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &n);
  if (n <= 0) { HOST_LOGI("gl program cache off: the driver lists no program binary format"); return false; }
  std::vector<GLint> f((size_t)n, 0); glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, f.data());
  for (GLint x : f) g_formats.push_back((uint32_t)x);
  g_vendor = glStr(GL_VENDOR); g_renderer = glStr(GL_RENDERER); g_version = glStr(GL_VERSION);
  std::error_code ec; std::filesystem::create_directories(fsPath(g_dir), ec);
  if (ec) { HOST_LOGW("gl program cache off: cannot make %s (%s)", g_dir.c_str(), ec.message().c_str()); return false; }
  g_state = State::On;
  HOST_LOGI("gl program cache: %s (%d binary formats; %s, %s)", g_dir.c_str(), n, g_renderer.c_str(), g_version.c_str());
  return true;
}

bool readyForCache(uint32_t sh) {
  if (g_lazy.canSkipCompile(sh)) return true;
  GLint compiled = GL_FALSE; glGetShaderiv(sh, GL_COMPILE_STATUS, &compiled);
  return compiled == GL_TRUE;
}

// The program's vertex and fragment sources as GL holds them; false unless it has exactly those two compiled/deferred shaders.
bool sources(uint32_t program, pgcache::KeyInput& in, uint32_t attached[2]) {
  GLuint sh[4] = {}; GLsizei n = 0; glGetAttachedShaders(program, 4, &n, sh);
  if (n != 2) return false;
  bool vs = false, fs = false;
  for (GLsizei i = 0; i < n; ++i) {
    if (!readyForCache(sh[i])) return false;
    GLint type = 0, len = 0; glGetShaderiv(sh[i], GL_SHADER_TYPE, &type); glGetShaderiv(sh[i], GL_SHADER_SOURCE_LENGTH, &len);
    std::string* dst = type == GL_VERTEX_SHADER && !vs ? &in.vertexSource : type == GL_FRAGMENT_SHADER && !fs ? &in.fragmentSource : nullptr;
    if (!dst || len <= 1) return false;
    dst->resize((size_t)len); GLsizei got = 0;
    glGetShaderSource(sh[i], len, &got, dst->data());
    dst->resize(got > 0 ? (size_t)got : 0);
    (type == GL_VERTEX_SHADER ? vs : fs) = true;
    attached[i] = sh[i];
  }
  return vs && fs && !in.vertexSource.empty() && !in.fragmentSource.empty();
}

void stats(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setNum(ctx, o, "hits", g_stats.hits.load(std::memory_order_relaxed));
  bind::setNum(ctx, o, "misses", g_stats.misses.load(std::memory_order_relaxed));
  bind::setNum(ctx, o, "writes", g_stats.writes.load(std::memory_order_relaxed));
  bind::setNum(ctx, o, "refused", g_stats.refused.load(std::memory_order_relaxed));
  bind::setNum(ctx, o, "compilesSkipped", g_stats.compilesSkipped.load(std::memory_order_relaxed));
  (void)o->SetIntegrityLevel(ctx, v8::IntegrityLevel::kFrozen);
  a.GetReturnValue().Set(o);
}

}  // namespace

void shaderSource(uint32_t shader, const char* src, int32_t len) {
  g_lazy.onSource(shader);
  glShaderSource(shader, 1, &src, &len);
}

void compileShader(uint32_t shader) {
  if (!ready() || !glIsShader(shader)) { glCompileShader(shader); return; }
  g_lazy.onCompile(shader);
}

void detachShader(uint32_t program, uint32_t shader) {
  glDetachShader(program, shader);
  if (!glIsShader(shader)) g_lazy.onDeleted(shader);
}

void deleteShader(uint32_t shader) {
  glDeleteShader(shader);
  if (!glIsShader(shader)) g_lazy.onDeleted(shader);
}

void getShaderiv(uint32_t shader, uint32_t pname, int32_t* out) {
  switch (g_lazy.onGetShaderiv(shader, pname, [](uint32_t s) { glCompileShader(s); })) {
    case pgcache::QueryAction::ReturnTrue: *out = GL_TRUE; return;
    case pgcache::QueryAction::ReturnZero: *out = 0; return;
    case pgcache::QueryAction::PassThrough: glGetShaderiv(shader, pname, out); return;
  }
}

std::string getShaderInfoLog(uint32_t shader) {
  if (g_lazy.onGetShaderInfoLog(shader, [](uint32_t s) { glCompileShader(s); })) return {};
  GLint len = 0; glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
  std::string buf((size_t)(len > 0 ? len : 0) + 1, '\0'); GLsizei got = 0;
  glGetShaderInfoLog(shader, (GLsizei)buf.size(), &got, buf.data());
  buf.resize(got > 0 ? (size_t)got : 0);
  return buf;
}

void linkProgram(uint32_t program) {
  if (!ready() || g_varyings.count(program) || !glIsProgram(program)) {
    compileAttached(program);
    glLinkProgram(program);
    return;
  }
  pgcache::KeyInput in; uint32_t attached[2] = {};
  if (!sources(program, in, attached)) {
    compileAttached(program);
    glLinkProgram(program);
    return;
  }
  in.vendor = g_vendor; in.renderer = g_renderer; in.version = g_version;
  if (auto it = g_attribs.find(program); it != g_attribs.end()) in.attribs = it->second;
  DriverGl gl; pgcache::DiskFiles files;
  const auto out = pgcache::link(gl, files, g_stats, g_dir, program, pgcache::programKey(in), g_formats);
  if (out == pgcache::Outcome::Hit) {
    const uint32_t skipped = g_lazy.markCached(attached, 2);
    if (skipped) g_stats.compilesSkipped.fetch_add(skipped, std::memory_order_relaxed);
  } else if (out == pgcache::Outcome::Refused) {
    HOST_LOGW("gl program cache: a program loaded from its binary has active uniforms or attributes with missing or empty names; its file is deleted and it is linked from its shaders");
  }
}

void bindAttribLocation(uint32_t program, uint32_t index, const char* name) {
  glBindAttribLocation(program, index, name);
  if (name && glIsProgram(program)) g_attribs[program][name] = index;
}

void transformFeedbackVaryings(uint32_t program, int32_t count, const char* const* names, uint32_t mode) {
  glTransformFeedbackVaryings(program, count, names, mode);
  g_varyings.insert(program);
}

void deleteProgram(uint32_t program) {
  GLuint sh[8] = {}; GLsizei n = 0;
  if (!g_lazy.empty() && glIsProgram(program)) glGetAttachedShaders(program, 8, &n, sh);
  g_attribs.erase(program); g_varyings.erase(program);
  glDeleteProgram(program);
  for (GLsizei i = 0; i < n; ++i) if (!glIsShader(sh[i])) g_lazy.onDeleted(sh[i]);
}

void install(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  {
    std::lock_guard<std::mutex> l(g_cfgMu);
    g_cfgOn = !svc.filesDir.empty() && (!svc.config || svc.config->at("gl").bo("programCache", true));
    g_cfgDir = g_cfgOn ? pgcache::cacheDirFor(svc.filesDir) : std::string();
  }
  // Read-only: the page cannot replace or delete it.
  v8::Isolate* iso = isolateOf(ctx);
  v8::Local<v8::Function> f = v8::Function::New(ctx, stats).ToLocalChecked();
  f->SetName(bind::str(iso, "shaderCacheStats"));
  (void)native->DefineOwnProperty(ctx, bind::str(iso, "shaderCacheStats"), f, (v8::PropertyAttribute)(v8::ReadOnly | v8::DontDelete));
}

}  // namespace pgc
}  // namespace host
