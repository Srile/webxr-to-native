#pragma once
// Names the GL driver gives back (glGetActiveUniform, glGetActiveAttrib, glGetTransformFeedbackVarying,
// glGetActiveUniformBlockName), read without trusting the driver's length queries. Pure C++17 with the GL call
// behind a callback, so host/tests/gl_names_test.cpp runs it against synthetic drivers.
//
// Sizing the name buffer solely from GL_ACTIVE_UNIFORM_MAX_LENGTH (or the attribute, varying, or block
// equivalent) + 1 hands the page an empty or cut-off name when a driver answers 0 or less than the longest name:
// three.js's parseUniform reads `/(\w+)(\])?(\[|\.)?/g.exec(name)[1]` and throws "Cannot read properties of null"
// on "" or a name cut right after '.' or '[', and a name cut anywhere else silently addresses the wrong uniform.
// Here the driver's length only ever makes the buffer larger: it starts at kNameBuffer (WebGL 2's identifier limit
// is 1024 characters) and grows while the driver fills it to the last byte.
#include <cstdint>
#include <cstring>
#include <string>

namespace host {
namespace glnames {

inline constexpr size_t kNameBuffer = 1024;         // the first buffer, whatever the driver's length query said
inline constexpr size_t kMaxNameBuffer = 1u << 20;  // a name that still fills this is returned as it is

struct Name {
  std::string text;
  bool hintShort = false;  // the driver's length query was 0 or less than this name needs (worth one log line)
};

// read(bufSize, &length, buf): the GL call with that buffer (length: the characters written, without the NUL).
// hint: what the driver's max-length query answered (a length that includes the NUL), 0 when it answered nothing.
template <class F>
inline Name readName(int32_t hint, F&& read) {
  size_t size = hint > 0 && (size_t)hint + 1 > kNameBuffer ? (size_t)hint + 1 : kNameBuffer;
  Name out;
  std::string buf;
  for (;;) {
    buf.assign(size, '\0');
    int32_t len = 0;
    read((int32_t)size, &len, &buf[0]);
    size_t n = len > 0 ? (size_t)len : 0;
    if (n == 0) n = strnlen(buf.data(), size);  // a driver that leaves the length unset still writes the name
    if (n > size - 1) n = size - 1;
    if (n < size - 1 || size >= kMaxNameBuffer) {
      out.text.assign(buf.data(), n);
      out.hintShort = n > 0 && (hint <= 0 || (size_t)hint < n + 1);
      return out;
    }
    size *= 4;  // filled to the last byte: the name may be longer
  }
}

}  // namespace glnames
}  // namespace host
