// Names read back from GL (host/core/gl_names.h) against synthetic drivers: one whose max-length query answers 0,
// one that answers less than its longest name, one that leaves the length unset, and names longer than the first
// buffer. The previous sizing (max length + 1) is modelled as `legacy` to show what the page got from such a
// driver: "" or a name cut after '.' / '[', which three.js's parseUniform cannot read. Every uniform name below
// must reach the page whole.
#include "core/gl_names.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "gl_names_test: %s failed (line %d)\n", #c, __LINE__); return 1; } } while (0)

using namespace host::glnames;
namespace {
// glGetActive*: writes at most bufSize - 1 characters and a NUL, and the count of characters written (GLES 3.0 6.1.12).
struct FakeDriver {
  std::vector<std::string> names;
  bool setsLength = true;
  int calls = 0;
  void get(size_t index, int32_t bufSize, int32_t* length, char* buf) {
    ++calls;
    const std::string& s = names[index];
    const size_t n = bufSize > 0 ? std::min(s.size(), (size_t)bufSize - 1) : 0;
    if (bufSize > 0) { memcpy(buf, s.data(), n); buf[n] = 0; }
    if (setsLength && length) *length = (int32_t)n;
  }
  int32_t maxLength() const { size_t m = 0; for (auto& s : names) m = std::max(m, s.size() + 1); return (int32_t)m; }
};

std::string legacy(FakeDriver& d, size_t i, int32_t maxLen) {  // previous sizing: maxLen + 1, maxLen trusted
  std::string buf((size_t)(maxLen > 0 ? maxLen : 0) + 1, '\0'); int32_t len = 0;
  d.get(i, (int32_t)buf.size(), &len, &buf[0]);
  return std::string(buf.c_str(), (size_t)(len > 0 ? len : 0));
}
Name now(FakeDriver& d, size_t i, int32_t maxLen) {
  return readName(maxLen, [&](int32_t size, int32_t* len, char* buf) { d.get(i, size, len, buf); });
}

// three.js's parseUniform: /(\w+)(\])?(\[|\.)?/g over the name until a part ends it; false where exec() == null.
bool threeParses(const std::string& name) {
  auto word = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
  size_t at = 0;
  for (;;) {
    size_t start = at; while (start < name.size() && !word(name[start])) ++start;   // exec skips to the next word
    if (start >= name.size()) return false;                                         // no match: exec() is null
    size_t end = start; while (end < name.size() && word(name[end])) ++end;
    if (end < name.size() && name[end] == ']') ++end;
    char sub = end < name.size() && (name[end] == '[' || name[end] == '.') ? name[end] : 0;
    if (sub) ++end;
    if (!sub || (sub == '[' && end + 2 == name.size())) return true;
    at = end;
  }
}

const std::vector<std::string> kThreeUniforms = {
    "modelViewMatrices[0]", "projectionMatrices[0]", "directionalLights[0].direction", "directionalLights[0].color",
    "directionalLightShadows[0].shadowIntensity", "pointLights[10].decay", "boneTexture", "opacity"};
}  // namespace

int main() {
  // The model of three.js is right: whole names parse, an empty one and one cut after '.' or '[' do not.
  for (auto& s : kThreeUniforms) CHECK(threeParses(s));
  CHECK(!threeParses("")); CHECK(!threeParses("directionalLights[0].")); CHECK(!threeParses("directionalLights["));

  // 1. A driver whose GL_ACTIVE_UNIFORM_MAX_LENGTH answers 0 while it has active uniforms.
  { FakeDriver d; d.names = kThreeUniforms;
    CHECK(legacy(d, 0, 0).empty() && !threeParses(legacy(d, 0, 0)));   // what the page got: the crash
    for (size_t i = 0; i < d.names.size(); ++i) { Name n = now(d, i, 0); CHECK(n.text == d.names[i] && n.hintShort); } }

  // 2. A driver that answers the length of one shorter name: names cut, some right after '.'.
  { FakeDriver d; d.names = kThreeUniforms; const int32_t shortLen = (int32_t)strlen("directionalLights[0].") + 1;
    CHECK(legacy(d, 2, shortLen - 1) == "directionalLights[0]." && !threeParses(legacy(d, 2, shortLen - 1)));
    CHECK(legacy(d, 4, shortLen) != d.names[4]);                         // cut elsewhere: the wrong uniform, silently
    for (size_t i = 0; i < d.names.size(); ++i) {
      Name n = now(d, i, shortLen); CHECK(n.text == d.names[i]); CHECK(n.hintShort == (d.names[i].size() + 1 > (size_t)shortLen)); } }

  // 3. A driver that answers correctly: the same names, one call each, nothing flagged.
  { FakeDriver d; d.names = kThreeUniforms;
    for (size_t i = 0; i < d.names.size(); ++i) { d.calls = 0; Name n = now(d, i, d.maxLength()); CHECK(n.text == d.names[i] && !n.hintShort && d.calls == 1); } }

  // 4. A driver that writes the name but leaves the length at 0.
  { FakeDriver d; d.names = kThreeUniforms; d.setsLength = false;
    for (size_t i = 0; i < d.names.size(); ++i) CHECK(now(d, i, d.maxLength()).text == d.names[i]); }

  // 5. Names longer than the first buffer: the buffer grows until the name fits, whatever the hint said.
  { FakeDriver d; d.names = {std::string(1022, 'a'), std::string(1023, 'b'), std::string(5000, 'c'), std::string(70000, 'd')};
    for (size_t i = 0; i < d.names.size(); ++i) {
      CHECK(now(d, i, 0).text == d.names[i]);
      CHECK(now(d, i, d.maxLength()).text == d.names[i]); }
    d.calls = 0; CHECK(now(d, 0, 0).text.size() == 1022 && d.calls == 1);   // 1022 characters and the NUL leave a byte free
    d.calls = 0; CHECK(now(d, 1, 0).text.size() == 1023 && d.calls == 2); }  // 1023 fill it to the last byte: once more

  // 6. An index the driver has nothing for (it writes nothing): an empty name, after one call.
  { int calls = 0; Name n = readName(0, [&](int32_t, int32_t* len, char*) { ++calls; *len = 0; });
    CHECK(n.text.empty() && !n.hintShort && calls == 1); }

  // 7. A name that never fits stops at kMaxNameBuffer instead of growing without end.
  { int calls = 0; Name n = readName(0, [&](int32_t size, int32_t* len, char* buf) { ++calls; memset(buf, 'e', (size_t)size - 1); buf[size - 1] = 0; *len = size - 1; });
    CHECK(n.text.size() == kMaxNameBuffer - 1 && calls < 12); }

  std::puts("gl_names_test: ok");
  return 0;
}
