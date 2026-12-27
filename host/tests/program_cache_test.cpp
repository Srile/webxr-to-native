// Unit tests for the GL program binary cache (host/core/program_cache.h) against a fake driver and temporary folder:
// SHA-256 keys, record format, miss/write, hit/load, corrupt/truncated/wrong-format recovery, active uniform and
// attribute reflection validation (including partial-empty / all-empty / negative counts / strnlen fallback), and
// lazy shader compilation state transitions.
#include "core/program_cache.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "program_cache_test: %s failed (line %d)\n", #c, __LINE__); return 1; } } while (0)

using namespace host::pgcache;
namespace {
const uint32_t kFormat = 0x8740;
const std::string kBinary = std::string("adreno-binary\0with-nul", 22) + std::string(300, '\x7f');

struct FakeGl : Gl {
  bool acceptBinaries = true;
  bool shadersLink = true;
  bool zeroUniformLengthFromBinary = false, zeroAttribLengthFromBinary = false;
  int32_t emptyUniformIndexFromBinary = -1, emptyAttribIndexFromBinary = -1;
  bool allEmptyUniformsFromBinary = false;
  bool zeroCountsFromBinary = false;
  bool negativeUniformCountFromBinary = false;
  bool unsetLengthOnRead = false;      // driver writes name into buf but leaves *len == 0
  bool unsoundSourceLink = false;      // source link also has an empty uniform name (must not be written to cache)
  int binaryLoads = 0, links = 0, retrievable = 0, gets = 0;
  std::string loaded;
  int32_t uniforms = 0, uniformMaxLength = 0, attribs = 0, attribMaxLength = 0;
  std::vector<std::string> uniformNames, attribNames;
  void populateNames(int32_t nu, int32_t na) {
    uniformNames.clear(); attribNames.clear();
    for (int32_t i = 0; i < nu; ++i) uniformNames.push_back("u_param_" + std::to_string(i));
    for (int32_t i = 0; i < na; ++i) attribNames.push_back("a_attr_" + std::to_string(i));
  }
  static void writeName(const std::vector<std::string>& names, uint32_t index, int32_t size, int32_t* len, char* buf, bool unsetLen) {
    if (index >= names.size() || size <= 0) { *len = 0; return; }
    const std::string& s = names[index];
    const size_t n = std::min(s.size(), (size_t)size - 1);
    if (n) memcpy(buf, s.data(), n);
    buf[n] = '\0';
    *len = unsetLen ? 0 : (int32_t)n;
  }
  bool programBinary(uint32_t, uint32_t format, const std::string& b) override {
    ++binaryLoads; loaded = b;
    const bool ok = acceptBinaries && format == kFormat && b == kBinary;
    if (ok) {
      if (zeroCountsFromBinary) {
        uniforms = 0; attribs = 0; uniformMaxLength = 0; attribMaxLength = 0;
        uniformNames.clear(); attribNames.clear();
      } else {
        uniforms = negativeUniformCountFromBinary ? -1 : 17;
        attribs = 5;
        uniformMaxLength = zeroUniformLengthFromBinary ? 0 : 31;
        attribMaxLength = zeroAttribLengthFromBinary ? 0 : 11;
        populateNames(uniforms > 0 ? uniforms : 0, attribs);
        if (allEmptyUniformsFromBinary) {
          for (auto& u : uniformNames) u.clear();
        } else if (emptyUniformIndexFromBinary >= 0 && (size_t)emptyUniformIndexFromBinary < uniformNames.size()) {
          uniformNames[(size_t)emptyUniformIndexFromBinary].clear();
        }
        if (emptyAttribIndexFromBinary >= 0 && (size_t)emptyAttribIndexFromBinary < attribNames.size()) {
          attribNames[(size_t)emptyAttribIndexFromBinary].clear();
        }
      }
    }
    return ok;
  }
  bool linkRetrievable(uint32_t) override {
    ++links; ++retrievable;
    uniforms = shadersLink ? 17 : 0; attribs = shadersLink ? 5 : 0;
    uniformMaxLength = shadersLink ? 31 : 0; attribMaxLength = shadersLink ? 11 : 0;
    populateNames(uniforms, attribs);
    if (shadersLink && unsoundSourceLink && !uniformNames.empty()) uniformNames[0].clear();
    return shadersLink;
  }
  bool getBinary(uint32_t, uint32_t& format, std::string& b) override { ++gets; format = kFormat; b = kBinary; return true; }
  bool reflectionSound(uint32_t) override {
    return activeNamesSound(
        uniforms, uniformMaxLength,
        [&](uint32_t i, int32_t size, int32_t* len, char* buf) { writeName(uniformNames, i, size, len, buf, unsetLengthOnRead); },
        attribs, attribMaxLength,
        [&](uint32_t i, int32_t size, int32_t* len, char* buf) { writeName(attribNames, i, size, len, buf, unsetLengthOnRead); });
  }
};

KeyInput base() {
  KeyInput in;
  in.vertexSource = "#version 300 es\nin vec3 position;\nvoid main(){gl_Position=vec4(position,1.0);}\n";
  in.fragmentSource = "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main(){c=vec4(1.0);}\n";
  in.vendor = "Qualcomm"; in.renderer = "Adreno (TM) 740";
  in.version = "OpenGL ES 3.2 V@0676.42 (GIT@1d6e3a3, I2b1f0f1d29, 1717070725) (Date:05/30/24)";
  return in;
}
std::string sha(const std::string& s) { Sha256 h; h.update(s); return hex(h.digest()); }
}  // namespace

int main() {
  // SHA-256 itself (FIPS 180-2 vectors).
  CHECK(sha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha(std::string(1000, 'a')) == "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");

  // The key: the five fields, plus the attribute bindings only when present; another driver -> another key.
  KeyInput in = base();
  const Key key = programKey(in);
  CHECK(hex(key) == "083696394b93c84c005664446d89dd3257e306be4b0952ffb7923e9940ad1aed");
  KeyInput bound = base(); bound.attribs["position"] = 0;
  CHECK(hex(programKey(bound)) == "67825dc79700c88f49d81247b6350ac45d6914cfc5c92810046a9b69edf6cf9c");
  KeyInput updated = base(); updated.version = "OpenGL ES 3.2 V@0744.0";
  CHECK(hex(programKey(updated)) == "21d15016b0b4fa6a75cd96a9a5b70b42c885034e9165380785506f8f8bf7d04b");
  KeyInput swapped = base(); std::swap(swapped.vertexSource, swapped.fragmentSource);
  CHECK(programKey(swapped) != key);

  // The record round-trips and refuses anything else.
  uint32_t fmt = 0; std::string bin;
  const std::string rec = encodeRecord(key, kFormat, kBinary);
  CHECK(rec.size() == kHeaderBytes + kBinary.size() && rec.compare(0, 4, "WXGP") == 0);
  CHECK(decodeRecord(rec, key, fmt, bin) && fmt == kFormat && bin == kBinary);
  CHECK(!decodeRecord(rec.substr(0, rec.size() - 1), key, fmt, bin));              // truncated
  CHECK(!decodeRecord(rec + "x", key, fmt, bin));                                   // trailing bytes
  CHECK(!decodeRecord(rec.substr(0, 20), key, fmt, bin));                           // shorter than the header
  CHECK(!decodeRecord(rec, programKey(updated), fmt, bin));                         // another key's record
  { std::string r = rec; r[0] = 'X'; CHECK(!decodeRecord(r, key, fmt, bin)); }      // not a record
  { std::string r = rec; r[4] = 2; CHECK(!decodeRecord(r, key, fmt, bin)); }       // another version
  CHECK(!decodeRecord(encodeRecord(key, kFormat, ""), key, fmt, bin));              // no binary

  // cacheDirFor: Android's cache folder beside files/, elsewhere inside the files folder.
  CHECK(cacheDirFor("/data/user/0/com.Example.Game/files") == "/data/user/0/com.Example.Game/cache/gl-program-cache");
  CHECK(cacheDirFor("/data/user/0/com.Example.Game/files/") == "/data/user/0/com.Example.Game/cache/gl-program-cache");
  CHECK(cacheDirFor("/home/me/.webxr-host") == "/home/me/.webxr-host/cache/gl-program-cache");

  // A real folder.
  std::error_code tmpEc; std::filesystem::path tmp = std::filesystem::temp_directory_path(tmpEc);
  if (tmpEc || !std::filesystem::is_directory(tmp)) tmp = "/tmp";
  const std::filesystem::path root = tmp / ("program_cache_test_" + std::to_string(rand()));
  std::error_code ec; std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root);
  const std::string dir = root.string(), path = dir + "/" + hex(key) + ".bin";
  const std::vector<uint32_t> formats{0x1234, kFormat};
  DiskFiles files; Stats stats;
  auto counts = [&](uint32_t h, uint32_t m, uint32_t w) { return stats.hits == h && stats.misses == m && stats.writes == w; };

  // 1. Miss: the retrievable link, the binary written whole, no temporary file left.
  { FakeGl gl; CHECK(link(gl, files, stats, dir, 7, key, formats) == Outcome::Miss);
    CHECK(gl.links == 1 && gl.retrievable == 1 && gl.binaryLoads == 0 && counts(0, 1, 1)); }
  { std::string onDisk; CHECK(files.read(path, onDisk) && onDisk == rec); CHECK(!std::filesystem::exists(path + ".tmp")); }

  // 2. Hit: glProgramBinary with the stored bytes, no link, nothing written.
  { FakeGl gl; CHECK(link(gl, files, stats, dir, 8, key, formats) == Outcome::Hit);
    CHECK(gl.binaryLoads == 1 && gl.loaded == kBinary && gl.links == 0 && counts(1, 1, 1)); }

  // 3. A driver update refuses the old binary (LINK_STATUS false): the normal link, and the file is written again.
  { FakeGl gl; gl.acceptBinaries = false;
    CHECK(link(gl, files, stats, dir, 9, key, formats) == Outcome::Miss);
    CHECK(gl.binaryLoads == 1 && gl.links == 1 && counts(1, 2, 2)); }

  // 4. A corrupt file (cut short): never handed to the driver.
  { FILE* f = fopen(path.c_str(), "wb"); fwrite(rec.data(), 1, rec.size() / 2, f); fclose(f);
    FakeGl gl; CHECK(link(gl, files, stats, dir, 10, key, formats) == Outcome::Miss);
    CHECK(gl.binaryLoads == 0 && gl.links == 1 && counts(1, 3, 3));
    std::string onDisk; CHECK(files.read(path, onDisk) && onDisk == rec); }

  // 5. Garbage of the right size under the right name.
  { std::string junk(rec.size(), '\x5a'); CHECK(files.writeAtomic(path, junk));
    FakeGl gl; CHECK(link(gl, files, stats, dir, 11, key, formats) == Outcome::Miss);
    CHECK(gl.binaryLoads == 0 && gl.links == 1 && counts(1, 4, 4)); }

  // 6. A binary in a format the driver no longer lists: not loaded (glProgramBinary would raise INVALID_ENUM).
  { CHECK(files.writeAtomic(path, encodeRecord(key, 0x9999, kBinary)));
    FakeGl gl; CHECK(link(gl, files, stats, dir, 12, key, formats) == Outcome::Miss);
    CHECK(gl.binaryLoads == 0 && gl.links == 1 && counts(1, 5, 5)); }

  // 7. Shaders that do not link: a miss, nothing written, no binary asked for.
  { const Key other = programKey(updated);
    FakeGl gl; gl.shadersLink = false;
    CHECK(link(gl, files, stats, dir, 13, other, formats) == Outcome::Miss);
    CHECK(gl.links == 1 && gl.gets == 0 && counts(1, 6, 5));
    CHECK(!std::filesystem::exists(dir + "/" + hex(other) + ".bin")); }

  // 8. A folder that cannot be written: the link still happens, nothing counted as written.
  { FakeGl gl; CHECK(link(gl, files, stats, dir + "/missing/folder", 14, key, formats) == Outcome::Miss);
    CHECK(gl.links == 1 && counts(1, 7, 5)); }

  // Case 6 wrote the file again, so the next link of the same shaders is a hit.
  { FakeGl gl; CHECK(link(gl, files, stats, dir, 15, key, formats) == Outcome::Hit);
    CHECK(gl.links == 0 && counts(2, 7, 5) && stats.refused == 0); }

  // 9. Driver loads binary but answers GL_ACTIVE_UNIFORM_MAX_LENGTH == 0: refused, deleted, relinked from shaders.
  { FakeGl gl; gl.zeroUniformLengthFromBinary = true;
    CHECK(link(gl, files, stats, dir, 16, key, formats) == Outcome::Refused);
    CHECK(gl.binaryLoads == 1 && gl.links == 1 && gl.gets == 0 && gl.reflectionSound(16));
    CHECK(counts(2, 8, 5) && stats.refused == 1);
    CHECK(!std::filesystem::exists(path)); }

  // 10. Next link writes again; subsequent load is a hit.
  { FakeGl gl; CHECK(link(gl, files, stats, dir, 17, key, formats) == Outcome::Miss);
    CHECK(gl.binaryLoads == 0 && gl.links == 1 && counts(2, 9, 6) && stats.refused == 1); }
  { FakeGl gl; CHECK(link(gl, files, stats, dir, 18, key, formats) == Outcome::Hit && counts(3, 9, 6)); }

  // 11. Same for attributes: GL_ACTIVE_ATTRIBUTE_MAX_LENGTH == 0.
  { FakeGl gl; gl.zeroAttribLengthFromBinary = true;
    CHECK(link(gl, files, stats, dir, 19, key, formats) == Outcome::Refused);
    CHECK(gl.links == 1 && counts(3, 10, 6) && stats.refused == 2 && !std::filesystem::exists(path)); }

  // 12. Refused binary whose shaders fail to link: still refused and deleted.
  { CHECK(files.writeAtomic(path, rec));
    FakeGl gl; gl.zeroUniformLengthFromBinary = true; gl.shadersLink = false;
    CHECK(link(gl, files, stats, dir, 20, key, formats) == Outcome::Refused);
    CHECK(gl.links == 1 && counts(3, 11, 6) && stats.refused == 3 && !std::filesystem::exists(path)); }

  // 13. Lazy shader compilation: deferred on compileShader, skipped on cache hit, compiled on miss/pre-link query.
  {
    LazyShaders lazy;
    std::vector<uint32_t> compiled;
    auto doCompile = [&](uint32_t s) { compiled.push_back(s); };
    lazy.onCompile(101); lazy.onCompile(102);
    CHECK(lazy.canSkipCompile(101) && lazy.canSkipCompile(102));
    CHECK(lazy.onGetShaderiv(101, 0x8B4Fu, doCompile) == QueryAction::PassThrough && compiled.empty());
    CHECK(lazy.onGetShaderiv(101, 0x8B88u, doCompile) == QueryAction::PassThrough && compiled.empty());
    const uint32_t pair[2] = {101, 102};
    CHECK(lazy.markCached(pair, 2) == 2 && compiled.empty());
    CHECK(lazy.onGetShaderInfoLog(101, doCompile) && lazy.onGetShaderInfoLog(102, doCompile));
    CHECK(lazy.onGetShaderiv(101, LazyShaders::kCompileStatus, doCompile) == QueryAction::ReturnTrue);
    CHECK(lazy.onGetShaderiv(101, LazyShaders::kCompletionStatusKhr, doCompile) == QueryAction::ReturnTrue);
    CHECK(lazy.onGetShaderiv(101, LazyShaders::kInfoLogLength, doCompile) == QueryAction::ReturnZero);
    CHECK(lazy.onGetShaderiv(101, 0x8B4Fu, doCompile) == QueryAction::PassThrough);
    CHECK(compiled.empty());
    lazy.ensureCompiled(101, doCompile);
    CHECK(compiled.size() == 1 && compiled[0] == 101 && !lazy.canSkipCompile(101));
    lazy.ensureCompiled(101, doCompile);
    CHECK(compiled.size() == 1);
    lazy.onCompile(103);
    CHECK(lazy.onGetShaderiv(103, LazyShaders::kCompileStatus, doCompile) == QueryAction::PassThrough);
    CHECK(compiled.size() == 2 && compiled[1] == 103 && !lazy.canSkipCompile(103));
    lazy.onCompile(104);
    CHECK(!lazy.onGetShaderInfoLog(104, doCompile));
    CHECK(compiled.size() == 3 && compiled[2] == 104);
    lazy.onCompile(105);
    lazy.onSource(105);
    CHECK(!lazy.canSkipCompile(105));
    lazy.ensureCompiled(105, doCompile);
    CHECK(compiled.size() == 3);
    for (uint32_t s : {101u, 102u, 103u, 104u, 105u}) lazy.onDeleted(s);
    CHECK(lazy.empty());
  }

  // 14. Cached binary with maxLen > 0 where one individual active uniform returns "": refused, deleted, relinked.
  { CHECK(files.writeAtomic(path, rec));
    FakeGl gl; gl.emptyUniformIndexFromBinary = 5;
    CHECK(link(gl, files, stats, dir, 21, key, formats) == Outcome::Refused);
    CHECK(gl.binaryLoads == 1 && gl.links == 1 && gl.gets == 0 && gl.reflectionSound(21));
    CHECK(counts(3, 12, 6) && stats.refused == 4 && !std::filesystem::exists(path)); }

  // 15. Cached binary with maxLen > 0 where ALL active uniforms return "": refused, deleted, relinked.
  { CHECK(files.writeAtomic(path, rec));
    FakeGl gl; gl.allEmptyUniformsFromBinary = true;
    CHECK(link(gl, files, stats, dir, 22, key, formats) == Outcome::Refused);
    CHECK(gl.binaryLoads == 1 && gl.links == 1 && gl.gets == 0 && gl.reflectionSound(22));
    CHECK(counts(3, 13, 6) && stats.refused == 5 && !std::filesystem::exists(path)); }

  // 16. Cached binary with maxLen > 0 where one active attribute returns "": refused, deleted, relinked.
  { CHECK(files.writeAtomic(path, rec));
    FakeGl gl; gl.emptyAttribIndexFromBinary = 2;
    CHECK(link(gl, files, stats, dir, 23, key, formats) == Outcome::Refused);
    CHECK(gl.binaryLoads == 1 && gl.links == 1 && gl.gets == 0 && gl.reflectionSound(23));
    CHECK(counts(3, 14, 6) && stats.refused == 6 && !std::filesystem::exists(path)); }

  // 17. Sound cached binaries are NOT falsely refused: unset *len strnlen fallback and 0-uniform/0-attrib programs.
  { CHECK(files.writeAtomic(path, rec));
    FakeGl gl; gl.unsetLengthOnRead = true;
    CHECK(link(gl, files, stats, dir, 24, key, formats) == Outcome::Hit);
    CHECK(gl.binaryLoads == 1 && gl.links == 0 && counts(4, 14, 6) && stats.refused == 6); }
  { FakeGl gl; gl.zeroCountsFromBinary = true;
    CHECK(link(gl, files, stats, dir, 25, key, formats) == Outcome::Hit);
    CHECK(gl.binaryLoads == 1 && gl.links == 0 && counts(5, 14, 6) && stats.refused == 6); }

  // 18. Negative active uniform count from a corrupt binary is refused.
  { FakeGl gl; gl.negativeUniformCountFromBinary = true;
    CHECK(link(gl, files, stats, dir, 26, key, formats) == Outcome::Refused);
    CHECK(gl.links == 1 && counts(5, 15, 6) && stats.refused == 7 && !std::filesystem::exists(path)); }

  // 19. A source link whose own reflection is unsound must never be written to the binary cache.
  { FakeGl gl; gl.unsoundSourceLink = true;
    CHECK(link(gl, files, stats, dir, 27, key, formats) == Outcome::Miss);
    CHECK(gl.links == 1 && gl.gets == 0 && counts(5, 16, 6) && !std::filesystem::exists(path)); }

  std::filesystem::remove_all(root, ec);
  std::puts("program_cache_test: ok");
  return 0;
}
