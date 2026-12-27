#pragma once
// The GL program binary cache (core/program_cache.h is its logic and its file format): a program the page links is
// loaded from the binary the driver gave for the same shaders on an earlier run, and its shaders are then never
// compiled. Opt-in: host.json gl.programCache (default false; Android: `adb shell setprop debug.webxr.programcache
// 0|1` over it), gl.programCacheMB (the folder's limit, default 32). Without it every function below is the GL call
// it is named after and nothing is read, written or deferred.
//
// The generated natives call these in place of the GL function (host/gl/webgl_table.py, CALL_AS), so they run where the
// GL call would: on the GL thread when the queue is on (gl_queue.h), on the page's thread otherwise. Their state is
// that thread's alone; only the counters are read from the page's thread. Files are written by the store's own thread.
#include <cstdint>
#include <string>
#include <v8.h>

namespace host {
struct HostServices;
namespace pgc {

// glShaderSource. With the cache: a compile still pending for the shader's old text runs first.
void shaderSource(uint32_t shader, const char* src, int32_t len);
// glCompileShader. With the cache: deferred until a link misses or the page asks for the result.
void compileShader(uint32_t shader);
// glDetachShader / glDeleteShader.
void detachShader(uint32_t program, uint32_t shader);
void deleteShader(uint32_t shader);
// glGetShaderiv / glGetShaderInfoLog. With the cache: a pending compile runs first; a shader whose program came from
// a binary answers compiled, with an empty log.
void getShaderiv(uint32_t shader, uint32_t pname, int32_t* out);
std::string getShaderInfoLog(uint32_t shader);
// glLinkProgram. With the cache, for a program of one vertex and one fragment shader without transform feedback: a hit
// is glProgramBinary + GL_LINK_STATUS; anything else compiles what is pending, links, and keeps the binary.
void linkProgram(uint32_t program);
// glBindAttribLocation (the bindings are part of the program's key).
void bindAttribLocation(uint32_t program, uint32_t index, const char* name);
// glTransformFeedbackVaryings (a program with them is always linked by the driver).
void transformFeedbackVaryings(uint32_t program, int32_t count, const char* const* names, uint32_t mode);
// glDeleteProgram.
void deleteProgram(uint32_t program);

// Reads host.json and installs __native.shaderCacheStats() -> frozen { enabled, active, hits, misses, bypassed,
// refused, corrupt, stored, written, evicted, dropped, files, bytes, compiles, compilesSkipped, shaderMs, linkMs }
// for this process (core/program_cache.h Stats; of the binaries stored, written reached the folder and dropped did
// not: it was full of what this launch uses, or the write failed; shaderMs / linkMs: time inside the shader and link
// calls above, with or without the cache). Called by installWebGL.
void install(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);

}  // namespace pgc
}  // namespace host
