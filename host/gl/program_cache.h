#pragma once
// The GL program binary cache (core/program_cache.h is its logic and its file format): a program the page links is
// loaded from the binary the driver gave for the same shaders on an earlier run, in a millisecond or two instead of
// the tens of milliseconds a link takes on Quest. host.json gl.programCache (default true) turns it off.
//
// The generated natives call these in place of the GL function (host/gl/webgl_table.py, CALL_AS), so they run where the
// GL call would: on the GL thread when the queue is on (gl_queue.h), on the page's thread otherwise. Their state is
// that thread's alone; only the counters are read from the page's thread.
#include <cstdint>
#include <string>
#include <v8.h>

namespace host {
struct HostServices;
namespace pgc {

// glShaderSource: stores the source in GL and clears any deferred/cached compile state for the shader.
void shaderSource(uint32_t shader, const char* src, int32_t len);
// glCompileShader: deferred while the program cache is active; compiled lazily on a cache miss or pre-link query.
void compileShader(uint32_t shader);
// glDetachShader / glDeleteShader: releases shader tracking once GL actually deletes the object.
void detachShader(uint32_t program, uint32_t shader);
void deleteShader(uint32_t shader);
// glGetShaderiv / glGetShaderInfoLog: answers success/empty for shaders of a cache-hit program, or compiles a deferred shader.
void getShaderiv(uint32_t shader, uint32_t pname, int32_t* out);
std::string getShaderInfoLog(uint32_t shader);
// glLinkProgram through the cache: with exactly one vertex and one fragment shader attached (their sources read
// back from GL), a hit is glProgramBinary + GL_LINK_STATUS (skipping glCompileShader); anything else compiles and links.
void linkProgram(uint32_t program);
// glBindAttribLocation, remembered for the program's key (the binding is part of what the link made).
void bindAttribLocation(uint32_t program, uint32_t index, const char* name);
// glTransformFeedbackVaryings: a program with them is always linked normally.
void transformFeedbackVaryings(uint32_t program, int32_t count, const char* const* names, uint32_t mode);
// glDeleteProgram, forgetting what was remembered for the program and any attached shaders GL deletes with it.
void deleteProgram(uint32_t program);

// __native.shaderCacheStats() -> frozen { hits, misses, writes, refused, compilesSkipped } (this process's links), and
// the cache's folder (<appCacheDir>/gl-program-cache, core/program_cache.h cacheDirFor). Called by installWebGL.
void install(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);

}  // namespace pgc
}  // namespace host
