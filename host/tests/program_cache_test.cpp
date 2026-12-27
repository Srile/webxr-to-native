// The GL program binary cache (host/core/program_cache.h) against a made-up driver and a real temporary folder.
//
// The driver below keeps GL's rules for shaders and programs (a link uses each shader's last COMPILED text; an object
// deleted while attached or in use lives on until released; freed names are handed out again) and can say what a
// linked program was made from. The main check runs the same random calls twice, once straight into a driver (what
// main does) and once through the cache over another, launch after launch on one folder, and wants every answer the
// page can read, and every linked program, to be the same. The rest are the cases one by one: keys, records, damaged
// files through the real reader, refusals, the crash sentinel, limits, and writers that share a path.
#include "core/program_cache.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "program_cache_test: %s failed (line %d)\n", #c, __LINE__); return false; } } while (0)

using namespace host::pgcache;
namespace fs = std::filesystem;
namespace {
const uint32_t kFormat = 0x8740, kVS = ProgramCache::kVertexShader, kFS = ProgramCache::kFragmentShader;

// ---- a driver with GL's object rules ---------------------------------------------------------------------------------
struct FakeGl : Driver {
  struct Shader { uint32_t type = 0; std::string source, compiledText, log; bool compiled = false, ok = false, deleted = false; int attached = 0; };
  struct Program {
    std::vector<uint32_t> shaders; std::map<std::string, uint32_t> bindings; bool varyings = false, linked = false, deleted = false, hint = false;
    std::string image, log;  // image: what the linked program was made from
    bool fromBinary = false;
  };
  std::map<uint32_t, Shader> shaders; std::map<uint32_t, Program> programs; uint32_t current = 0;
  std::string version = "driver 1";
  uint32_t hint = 0x1100;  // GL_DONT_CARE; this driver builds the hint into what it links
  bool rejectBinaries = false, emptyNamesFromBinary = false;
  int compiles = 0, links = 0, binaryLoads = 0, binaryGets = 0;

  uint32_t freeName() { for (uint32_t n = 1;; ++n) if (!shaders.count(n) && !programs.count(n)) return n; }
  uint32_t createShader(uint32_t type) { const uint32_t n = freeName(); shaders[n].type = type; return n; }
  uint32_t createProgram() { const uint32_t n = freeName(); programs[n]; return n; }
  void attachShader(uint32_t p, uint32_t s) {
    auto pi = programs.find(p); auto si = shaders.find(s); if (pi == programs.end() || si == shaders.end()) return;
    for (uint32_t a : pi->second.shaders) if (a == s || shaders[a].type == si->second.type) return;  // GLES: one per stage
    pi->second.shaders.push_back(s); si->second.attached++;
  }
  void release(uint32_t s) { auto it = shaders.find(s); if (it != shaders.end() && --it->second.attached == 0 && it->second.deleted) shaders.erase(it); }
  void useProgram(uint32_t p) {
    if (p && !programs.count(p)) return;
    const uint32_t old = current; current = p;
    if (old && old != p) { auto it = programs.find(old); if (it != programs.end() && it->second.deleted) destroy(old); }
  }
  void destroy(uint32_t p) { const std::vector<uint32_t> sh = programs[p].shaders; programs.erase(p); for (uint32_t s : sh) release(s); }
  static bool good(const std::string& text) { return text.find("BAD") == std::string::npos; }

  bool isShader(uint32_t s) override { return shaders.count(s) != 0; }
  bool isProgram(uint32_t p) override { return programs.count(p) != 0; }
  void shaderSource(uint32_t s, const char* src, int32_t len) override { auto it = shaders.find(s); if (it != shaders.end()) it->second.source.assign(src, (size_t)len); }
  void compileShader(uint32_t s) override {
    auto it = shaders.find(s); if (it == shaders.end()) return;
    ++compiles; Shader& sh = it->second; sh.compiled = true; sh.compiledText = sh.source; sh.ok = !sh.source.empty() && good(sh.source);
    sh.log = sh.ok ? "" : "ERROR: " + sh.source;
  }
  void getShaderiv(uint32_t s, uint32_t pname, int32_t* out) override {
    auto it = shaders.find(s); if (it == shaders.end()) return;
    if (pname == ProgramCache::kCompileStatus) *out = it->second.ok;
    else if (pname == ProgramCache::kShaderType) *out = (int32_t)it->second.type;
    else if (pname == ProgramCache::kDeleteStatus) *out = it->second.deleted;
    else if (pname == ProgramCache::kInfoLogLength) *out = it->second.log.empty() ? 0 : (int32_t)it->second.log.size() + 1;
    else if (pname == ProgramCache::kCompletionStatusKhr) *out = 1;
  }
  std::string getShaderInfoLog(uint32_t s) override { auto it = shaders.find(s); return it == shaders.end() ? std::string() : it->second.log; }
  void detachShader(uint32_t p, uint32_t s) override {
    auto pi = programs.find(p); if (pi == programs.end()) return;
    auto& v = pi->second.shaders; auto at = std::find(v.begin(), v.end(), s); if (at == v.end()) return;
    v.erase(at); release(s);
  }
  void deleteShader(uint32_t s) override { auto it = shaders.find(s); if (it == shaders.end()) return; if (it->second.attached) it->second.deleted = true; else shaders.erase(it); }
  int attachedShaders(uint32_t p, uint32_t* out, int max) override {
    auto pi = programs.find(p); if (pi == programs.end()) return 0;
    int n = 0; for (uint32_t s : pi->second.shaders) if (n < max) out[n++] = s;
    return n;
  }
  void bindAttribLocation(uint32_t p, uint32_t index, const char* name) override { auto pi = programs.find(p); if (pi != programs.end()) pi->second.bindings[name] = index; }
  void transformFeedbackVaryings(uint32_t p, int32_t, const char* const*, uint32_t) override { auto pi = programs.find(p); if (pi != programs.end()) pi->second.varyings = true; }
  void deleteProgram(uint32_t p) override { auto pi = programs.find(p); if (pi == programs.end()) return; if (current == p) pi->second.deleted = true; else destroy(p); }
  bool programDeleteStatus(uint32_t p) override { auto pi = programs.find(p); return pi != programs.end() && pi->second.deleted; }
  uint32_t derivativeHint() override { return hint; }
  void linkProgram(uint32_t p, bool retrievable) override {
    auto pi = programs.find(p); if (pi == programs.end()) return;
    ++links; Program& pr = pi->second; pr.hint = pr.hint || retrievable; pr.linked = false; pr.image.clear(); pr.fromBinary = false;
    const Shader* vs = nullptr; const Shader* fs = nullptr;
    for (uint32_t s : pr.shaders) (shaders[s].type == kVS ? vs : fs) = &shaders[s];
    if (!vs || !fs || !vs->ok || !fs->ok) { pr.log = "link failed"; return; }
    pr.image = "vs{" + vs->compiledText + "}fs{" + fs->compiledText + "}";
    for (auto& [name, loc] : pr.bindings) pr.image += "[" + std::to_string(name.size()) + ":" + name + "@" + std::to_string(loc) + "]";
    if (pr.varyings) pr.image += "+tf";
    if (hint != 0x1100) pr.image += "+hint" + std::to_string(hint);
    pr.linked = true; pr.log.clear();
  }
  bool linkStatus(uint32_t p) override { auto pi = programs.find(p); return pi != programs.end() && pi->second.linked; }
  bool programBinary(uint32_t p, uint32_t format, const void* data, size_t size) override {
    auto pi = programs.find(p); if (pi == programs.end()) return false;
    ++binaryLoads; Program& pr = pi->second; pr.linked = false; pr.image.clear();
    const std::string b((const char*)data, size), head = "BIN|" + version + "|";
    if (rejectBinaries || format != kFormat || b.compare(0, head.size(), head) != 0) { pr.log = "binary refused"; return false; }
    pr.image = b.substr(head.size()); pr.linked = true; pr.fromBinary = true; pr.log.clear();
    return true;
  }
  bool getProgramBinary(uint32_t p, uint32_t& format, std::string& binary) override {
    auto pi = programs.find(p); if (pi == programs.end() || !pi->second.linked) return false;
    ++binaryGets; format = kFormat; binary = "BIN|" + version + "|" + pi->second.image;
    return true;
  }
  bool namesSound(uint32_t p) override { auto pi = programs.find(p); return pi != programs.end() && !(pi->second.fromBinary && emptyNamesFromBinary); }
};

struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() / ("wxgp-test-" + std::to_string((unsigned long long)std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string((unsigned long)getpid()));
    fs::remove_all(path); fs::create_directories(path);
  }
  ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
  std::string dir(const char* sub = "c") const { return (path / sub).string(); }
};
int filesEnding(const std::string& dir, const char* tail) {
  int n = 0; std::error_code ec; const size_t len = strlen(tail);
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) { const std::string f = it->path().filename().string(); if (f.size() >= len && f.compare(f.size() - len, len, tail) == 0) ++n; }
  return n;
}
std::string readAll(const std::string& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }
void writeAll(const std::string& p, const std::string& s) { std::ofstream f(p, std::ios::binary | std::ios::trunc); f.write(s.data(), (std::streamsize)s.size()); }
std::string onlyRecord(const std::string& dir) {
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) if (it->path().extension() == ".bin") return it->path().string();
  return {};
}
const Digest kEnv = envDigest("Qualcomm", "Adreno (TM) 740", "OpenGL ES 3.2 V@0762.10", "7:1700000000000");

// One launch: a driver, the folder, the cache between them.
struct Launch {
  FakeGl gl; Stats stats; DiskStore store; DiskStore::Open opened; std::unique_ptr<ProgramCache> cache;
  explicit Launch(const std::string& dir, const Digest& env = kEnv, DiskStore::Limits limits = DiskStore::Limits()) {
    opened = store.open(dir, env, limits);
    cache = std::make_unique<ProgramCache>(gl, store, stats, env, std::vector<uint32_t>{kFormat});
  }
  uint32_t shader(uint32_t type, const std::string& text) { const uint32_t s = gl.createShader(type); cache->shaderSource(s, text.data(), (int32_t)text.size()); cache->compileShader(s); return s; }
  // three.js's order: two shaders compiled, attached, linked, the status read from the program.
  uint32_t program(const std::string& vs, const std::string& fs, const std::map<std::string, uint32_t>& bind = {}) {
    const uint32_t p = gl.createProgram(); gl.attachShader(p, shader(kVS, vs)); gl.attachShader(p, shader(kFS, fs));
    for (auto& [name, loc] : bind) cache->bindAttribLocation(p, loc, name.c_str());
    cache->linkProgram(p); return p;
  }
  const std::string& image(uint32_t p) { return gl.programs[p].image; }
};

// ---- digests, keys, records ------------------------------------------------------------------------------------------
bool testSha256() {
  CHECK(hex(sha256("", 0)) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(hex(sha256("abc", 3)) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  const std::string two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  CHECK(hex(sha256(two.data(), two.size())) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  const std::string million(1000000, 'a');
  CHECK(hex(sha256(million.data(), million.size())) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // The same bytes in pieces of every size around a block.
  for (size_t piece : {1u, 3u, 55u, 56u, 63u, 64u, 65u, 127u, 128u, 1000u}) {
    Sha256 h; for (size_t at = 0; at < million.size(); at += piece) h.update(million.data() + at, std::min(piece, million.size() - at));
    CHECK(hex(h.digest()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  }
  return true;
}

bool testKeys() {
  KeyInput a; a.vertex = sha256("v", 1); a.fragment = sha256("f", 1); a.env = kEnv;
  const Key base = programKey(a);
  KeyInput b = a; std::swap(b.vertex, b.fragment); CHECK(programKey(b) != base);
  b = a; b.env = envDigest("Qualcomm", "Adreno (TM) 740", "OpenGL ES 3.2 V@0800.0", "7:1700000000000"); CHECK(programKey(b) != base);  // a driver update
  b = a; b.env = envDigest("Qualcomm", "Adreno (TM) 740", "OpenGL ES 3.2 V@0762.10", "8:1700000000001"); CHECK(programKey(b) != base);  // an app update
  CHECK(envDigest("ab", "c", "", "") != envDigest("a", "bc", "", ""));
  b = a; b.attribs["position"] = 0; CHECK(programKey(b) != base);
  KeyInput c = a; c.attribs["position"] = 1; CHECK(programKey(c) != programKey(b));
  // Bindings that a separator-joined text would make equal: {a:1, b:2} and {"a=1\nb":2}.
  KeyInput d = a; d.attribs["a"] = 1; d.attribs["b"] = 2;
  KeyInput e = a; e.attribs["a=1\nb"] = 2;
  CHECK(programKey(d) != programKey(e));
  KeyInput f = a; f.attribs[std::string("a\0\0\0\1\0\0\0\1b", 10)] = 2; CHECK(programKey(d) != programKey(f));
  KeyInput g = a; g.attribs["b"] = 2; g.attribs["a"] = 1; CHECK(programKey(d) == programKey(g));  // the order of the calls does not matter
  b = a; b.derivativeHint = 0x1102; CHECK(programKey(b) != base);
  return true;
}

bool testRecords() {
  const Key key = sha256("k", 1), other = sha256("o", 1);
  const std::string binary = std::string("adreno\0binary", 13) + std::string(5000, '\x7f');
  const std::string rec = encodeRecord(key, kFormat, binary, 1);
  Payload p;
  CHECK(rec.size() == kHeaderBytes + binary.size());
  CHECK(decodeRecord(rec, key, p) == Decoded::Binary && p.format == kFormat && p.strikes == 1 && std::string(p.data, p.size) == binary);
  CHECK(decodeRecord(rec, other, p) == Decoded::Invalid);
  CHECK(decodeRecord(std::string(), key, p) == Decoded::Invalid);
  CHECK(decodeRecord(rec.substr(0, kHeaderBytes - 1), key, p) == Decoded::Invalid);
  CHECK(decodeRecord(rec.substr(0, kHeaderBytes), key, p) == Decoded::Invalid);      // the header alone
  CHECK(decodeRecord(rec.substr(0, rec.size() - 1), key, p) == Decoded::Invalid);    // cut short
  CHECK(decodeRecord(rec + "x", key, p) == Decoded::Invalid);                        // longer than it says
  // The payload altered under an intact header: every byte position that matters, first, middle, last.
  for (size_t at : {kHeaderBytes, kHeaderBytes + binary.size() / 2, rec.size() - 1}) { std::string bad = rec; bad[at] ^= 1; CHECK(decodeRecord(bad, key, p) == Decoded::Invalid); }
  for (size_t at = 0; at < kHeaderBytes; ++at) {
    if (at >= 12 && at < 20) continue;  // strikes and format: not covered by a check of their own (the driver is asked about the format)
    std::string bad = rec; bad[at] ^= 0x40; CHECK(decodeRecord(bad, key, p) == Decoded::Invalid);
  }
  { std::string huge = rec; huge[20] = huge[21] = huge[22] = huge[23] = (char)0xff; CHECK(decodeRecord(huge, key, p) == Decoded::Invalid); }
  CHECK(decodeRecord(encodeRecord(key, kFormat, std::string()), key, p) == Decoded::Invalid);  // a binary of no bytes
  const std::string refused = encodeRefused(key);
  CHECK(refused.size() == kHeaderBytes && decodeRecord(refused, key, p) == Decoded::Refused && decodeRecord(refused, other, p) == Decoded::Invalid);
  CHECK(cacheDirFor("/data/user/0/gg.example/files") == "/data/user/0/gg.example/cache/gl-program-cache");
  CHECK(cacheDirFor("/data/user/0/gg.example/files/") == "/data/user/0/gg.example/cache/gl-program-cache");
  CHECK(cacheDirFor("/Users/x/Library/App") == "/Users/x/Library/App/cache/gl-program-cache");
  return true;
}

// ---- the cases the review held the pull request for -------------------------------------------------------------------
// shaderSource(A), compileShader, shaderSource(B) without compiling, linkProgram: GL links A.
bool testLinkUsesCompiledText() {
  TempDir tmp;
  {
    Launch l(tmp.dir());
    const uint32_t vs = l.shader(kVS, "vsA"), fs = l.shader(kFS, "fsA");
    l.cache->shaderSource(vs, "vsB", 3);  // not compiled again
    const uint32_t p = l.gl.createProgram(); l.gl.attachShader(p, vs); l.gl.attachShader(p, fs);
    CHECK(l.cache->linkProgram(p) == Outcome::Miss);
    CHECK(l.gl.linkStatus(p) && l.image(p) == "vs{vsA}fs{fsA}");
    CHECK(l.gl.shaders[vs].source == "vsB");  // the page's getShaderSource is the new text, as in GL
    int32_t ok = 0; l.cache->getShaderiv(vs, ProgramCache::kCompileStatus, &ok); CHECK(ok == 1);
    CHECK(l.store.drain(5000) && filesEnding(tmp.dir(), ".bin") == 1);
  }
  {
    // The next launch really links vsB: it must not be handed the vsA program that was linked while vsB was the source.
    Launch l(tmp.dir());
    const uint32_t p = l.program("vsB", "fsA");
    CHECK(l.stats.hits == 0 && l.stats.misses == 1 && l.image(p) == "vs{vsB}fs{fsA}");
    // And the vsA + fsA program, whichever text the shader object carried when it was linked, is a hit.
    const uint32_t q = l.program("vsA", "fsA");
    CHECK(l.stats.hits == 1 && l.image(q) == "vs{vsA}fs{fsA}" && l.gl.programs[q].fromBinary);
    CHECK(l.store.drain(5000));
  }
  {
    // The same when the first text was compiled for real (the page read its status) before the second was set.
    Launch l(tmp.dir("d"));
    const uint32_t vs = l.shader(kVS, "vs1"), fs = l.shader(kFS, "fs1");
    int32_t ok = 0; l.cache->getShaderiv(vs, ProgramCache::kCompileStatus, &ok); CHECK(ok == 1 && l.gl.compiles == 1);
    l.cache->shaderSource(vs, "vs2", 3);
    const uint32_t p = l.gl.createProgram(); l.gl.attachShader(p, vs); l.gl.attachShader(p, fs); l.cache->linkProgram(p);
    CHECK(l.image(p) == "vs{vs1}fs{fs1}" && l.store.drain(5000));
  }
  {
    Launch l(tmp.dir("d"));
    const uint32_t p = l.program("vs2", "fs1"); CHECK(l.stats.hits == 0 && l.image(p) == "vs{vs2}fs{fs1}");
    const uint32_t q = l.program("vs1", "fs1"); CHECK(l.stats.hits == 1 && l.image(q) == "vs{vs1}fs{fs1}");
  }
  return true;
}

bool testMissThenHit() {
  TempDir tmp;
  {
    Launch l(tmp.dir());
    CHECK(l.opened == DiskStore::Open::Emptied);
    const uint32_t p = l.program("vs", "fs", {{"position", 0}});
    CHECK(l.gl.linkStatus(p) && l.gl.compiles == 2 && l.gl.links == 1 && l.gl.binaryLoads == 0 && l.gl.programs[p].hint);
    CHECK(l.stats.misses == 1 && l.stats.hits == 0 && l.stats.stored == 1 && l.stats.compiles == 2 && l.stats.compilesSkipped == 0);
    CHECK(l.store.drain(5000) && l.store.counts().written == 1 && filesEnding(tmp.dir(), ".bin") == 1 && filesEnding(tmp.dir(), ".tmp") == 0);
    CHECK(!fs::exists(tmp.dir() + "/loading"));  // nothing went to the driver
#ifndef _WIN32
    struct stat st{}; CHECK(stat(onlyRecord(tmp.dir()).c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
    // The same program again in this launch, once its record is in the folder: a hit already.
    const uint32_t q = l.program("vs", "fs", {{"position", 0}});
    CHECK(l.stats.hits == 1 && l.image(q) == l.image(p));
  }
  {
    Launch l(tmp.dir());
    CHECK(l.opened == DiskStore::Open::Ok);
    const uint32_t p = l.program("vs", "fs", {{"position", 0}});
    CHECK(l.gl.linkStatus(p) && l.image(p) == "vs{vs}fs{fs}[8:position@0]" && l.gl.programs[p].fromBinary);
    CHECK(l.gl.compiles == 0 && l.gl.links == 0 && l.gl.binaryLoads == 1 && l.gl.binaryGets == 0);
    CHECK(l.stats.hits == 1 && l.stats.misses == 0 && l.stats.stored == 0 && l.stats.compilesSkipped == 2);
    // What the page reads about the shaders afterwards, without a compile.
    for (uint32_t s : l.gl.programs[p].shaders) {
      int32_t v = 0; l.cache->getShaderiv(s, ProgramCache::kCompileStatus, &v); CHECK(v == 1);
      v = 7; l.cache->getShaderiv(s, ProgramCache::kInfoLogLength, &v); CHECK(v == 0);
      v = 0; l.cache->getShaderiv(s, ProgramCache::kCompletionStatusKhr, &v); CHECK(v == 1);
      v = 0; l.cache->getShaderiv(s, ProgramCache::kShaderType, &v); CHECK((uint32_t)v == kVS || (uint32_t)v == kFS);
      CHECK(l.cache->getShaderInfoLog(s).empty());
    }
    CHECK(l.gl.compiles == 0);
    // Other bindings are another program.
    const uint32_t q = l.program("vs", "fs", {{"position", 1}});
    CHECK(l.stats.hits == 1 && l.stats.misses == 1 && l.image(q) == "vs{vs}fs{fs}[8:position@1]");
    // Relinking the first after a binding changed: linked from its shaders, which are compiled now.
    l.cache->bindAttribLocation(p, 3, "normal"); l.cache->linkProgram(p);
    CHECK(l.image(p) == "vs{vs}fs{fs}[6:normal@3][8:position@0]" && !l.gl.programs[p].fromBinary && l.gl.compiles == 4);
    CHECK(l.store.drain(5000) && filesEnding(tmp.dir(), ".bin") == 3);
  }
  {
    // A driver update or an app update: the folder starts over.
    const Digest env2 = envDigest("Qualcomm", "Adreno (TM) 740", "OpenGL ES 3.2 V@0800.0", "7:1700000000000");
    Launch l(tmp.dir(), env2);
    CHECK(l.opened == DiskStore::Open::Emptied && filesEnding(tmp.dir(), ".bin") == 0);
    l.program("vs", "fs"); CHECK(l.stats.misses == 1 && l.stats.hits == 0);
  }
  return true;
}

bool testWhatIsNotCached() {
  TempDir tmp; Launch l(tmp.dir());
  // A shader that does not compile: the page reads GL's own status and log, the link fails as GL's does, nothing is kept.
  const uint32_t bad = l.shader(kVS, "BAD vs"), fs = l.shader(kFS, "fs");
  int32_t ok = 1; l.cache->getShaderiv(bad, ProgramCache::kCompileStatus, &ok); CHECK(ok == 0);
  CHECK(l.cache->getShaderInfoLog(bad) == "ERROR: BAD vs");
  uint32_t p = l.gl.createProgram(); l.gl.attachShader(p, bad); l.gl.attachShader(p, fs);
  CHECK(l.cache->linkProgram(p) == Outcome::Bypassed && !l.gl.linkStatus(p) && l.gl.programs[p].log == "link failed");
  // The same without asking first: the link is where it shows.
  p = l.program("BAD again", "fs"); CHECK(!l.gl.linkStatus(p) && l.stats.stored == 0);
  ok = 1; l.cache->getShaderiv(l.gl.programs[p].shaders[0], ProgramCache::kCompileStatus, &ok); CHECK(ok == 0);
  // Transform feedback, one shader only, a shader never compiled, a shader compiled with no text.
  p = l.gl.createProgram(); l.gl.attachShader(p, l.shader(kVS, "vs")); l.gl.attachShader(p, l.shader(kFS, "fs"));
  const char* names[] = {"q"}; l.cache->transformFeedbackVaryings(p, 1, names, 0x8C8D);
  CHECK(l.cache->linkProgram(p) == Outcome::Bypassed && l.image(p) == "vs{vs}fs{fs}+tf");
  p = l.gl.createProgram(); l.gl.attachShader(p, l.shader(kVS, "vs"));
  CHECK(l.cache->linkProgram(p) == Outcome::Bypassed && !l.gl.linkStatus(p));
  p = l.gl.createProgram(); l.gl.attachShader(p, l.shader(kVS, "vs")); { const uint32_t s = l.gl.createShader(kFS); l.cache->shaderSource(s, "fs", 2); l.gl.attachShader(p, s); }
  CHECK(l.cache->linkProgram(p) == Outcome::Bypassed && !l.gl.linkStatus(p));
  p = l.gl.createProgram(); l.gl.attachShader(p, l.shader(kVS, "vs")); { const uint32_t s = l.gl.createShader(kFS); l.cache->compileShader(s); l.gl.attachShader(p, s); }
  CHECK(l.cache->linkProgram(p) == Outcome::Bypassed && !l.gl.linkStatus(p));
  CHECK(l.cache->linkProgram(9999) == Outcome::Bypassed);  // not a program: GL's error
  l.cache->compileShader(9999); l.cache->shaderSource(9999, "x", 1); l.cache->deleteShader(9999); l.cache->deleteProgram(9999);
  CHECK(l.store.drain(5000) && l.stats.stored == 0 && filesEnding(tmp.dir(), ".bin") == 0 && l.stats.bypassed == 6 && l.stats.misses == 1);
  return true;
}

bool testSharedAndDeletedShaders() {
  TempDir tmp;
  for (int launch = 0; launch < 2; ++launch) {
    Launch l(tmp.dir());
    // One vertex shader object in two programs.
    const uint32_t vs = l.shader(kVS, "shared"), f1 = l.shader(kFS, "one"), f2 = l.shader(kFS, "two");
    const uint32_t p1 = l.gl.createProgram(), p2 = l.gl.createProgram();
    l.gl.attachShader(p1, vs); l.gl.attachShader(p1, f1); l.gl.attachShader(p2, vs); l.gl.attachShader(p2, f2);
    l.cache->linkProgram(p1);
    // deleteShader before the link (the shaders stay attached), then the link.
    l.cache->deleteShader(vs); l.cache->deleteShader(f2);
    l.cache->linkProgram(p2);
    CHECK(l.image(p1) == "vs{shared}fs{one}" && l.image(p2) == "vs{shared}fs{two}");
    CHECK(launch == 0 ? (l.stats.misses == 2 && l.gl.compiles == 3) : (l.stats.hits == 2 && l.gl.compiles == 0));
    // A third program that is not in the folder, sharing the shader the binaries let us skip: it is compiled now.
    const uint32_t f3 = l.shader(kFS, launch == 0 ? "three" : "four"), p3 = l.gl.createProgram();
    l.gl.attachShader(p3, vs); l.gl.attachShader(p3, f3); l.cache->linkProgram(p3);
    CHECK(l.gl.linkStatus(p3) && l.image(p3) == (launch == 0 ? "vs{shared}fs{three}" : "vs{shared}fs{four}"));
    // detachShader before the link: nothing to link, as in GL.
    const uint32_t f4 = l.shader(kFS, "one"), p4 = l.gl.createProgram();
    l.gl.attachShader(p4, vs); l.gl.attachShader(p4, f4); l.cache->detachShader(p4, f4); l.cache->linkProgram(p4);
    CHECK(!l.gl.linkStatus(p4));
    // Everything deleted: nothing stays noted.
    for (uint32_t p : {p1, p2, p3, p4}) l.cache->deleteProgram(p);
    for (uint32_t s : {f1, f3, f4}) l.cache->deleteShader(s);
    CHECK(l.gl.shaders.empty() && l.gl.programs.empty() && l.cache->trackedShaders() == 0 && l.cache->trackedPrograms() == 0);
    CHECK(l.store.drain(5000));
  }
  return true;
}

// A program deleted while in use keeps its name until GL lets go; the next object under that name is a new one.
bool testReusedNames() {
  TempDir tmp; Launch l(tmp.dir());
  const uint32_t p = l.program("vs", "fs", {{"a", 5}});
  const std::vector<uint32_t> sh = l.gl.programs[p].shaders;
  l.gl.useProgram(p); l.cache->deleteShader(sh[0]); l.cache->deleteShader(sh[1]); l.cache->deleteProgram(p);
  CHECK(l.gl.isProgram(p) && l.gl.isShader(sh[0]));
  l.gl.useProgram(0);  // GL deletes it, and its shaders, now
  CHECK(!l.gl.isProgram(p) && !l.gl.isShader(sh[0]));
  // New objects take the freed names. A shader compiled with no text of its own must not inherit the old one's.
  const uint32_t filler = l.gl.createProgram(); CHECK(filler == p);
  const uint32_t s2 = l.gl.createShader(kVS); CHECK(s2 == sh[0]);
  l.cache->compileShader(s2);
  int32_t ok = 1; l.cache->getShaderiv(s2, ProgramCache::kCompileStatus, &ok); CHECK(ok == 0 && l.gl.compiles == 3);
  l.cache->deleteShader(s2); l.gl.deleteProgram(filler);
  const uint32_t q = l.program("vs", "fs");  // no bindings: must not be keyed as {a:5}
  CHECK(q == p && l.image(q) == "vs{vs}fs{fs}" && !l.gl.programs[q].fromBinary);
  CHECK(l.store.drain(5000));
  const uint32_t r = l.program("vs", "fs", {{"a", 5}});
  CHECK(l.image(r) == "vs{vs}fs{fs}[1:a@5]" && l.gl.programs[r].fromBinary);
  return l.store.drain(5000);
}

// ---- damaged files, through the real reader ----------------------------------------------------------------------------
bool testDamagedFiles() {
  TempDir tmp;
  { Launch l(tmp.dir()); l.program("vs", "fs"); CHECK(l.store.drain(5000)); }
  const std::string file = onlyRecord(tmp.dir()); CHECK(!file.empty());
  const std::string good = readAll(file);
  struct Case { const char* what; std::string bytes; };
  std::string flipped = good; flipped[good.size() - 3] ^= 0x10;        // the payload, header intact
  std::string flippedFirst = good; flippedFirst[kHeaderBytes] ^= 0x01;
  std::string otherVersion = good; otherVersion[4] = 1;
  const std::vector<Case> cases = {
      {"payload altered", flipped}, {"payload's first byte altered", flippedFirst}, {"empty file", std::string()}, {"header only", good.substr(0, kHeaderBytes)},
      {"cut short", good.substr(0, good.size() - 5)}, {"too long", good + std::string(64, 'x')}, {"an older version", otherVersion},
      {"not a record", std::string(4096, 'z')}, {"larger than any record", std::string(kHeaderBytes + kMaxBinaryBytes + 1, 'y')}};
  for (const Case& c : cases) {
    writeAll(file, c.bytes);
    {
      Launch l(tmp.dir());
      const uint32_t p = l.program("vs", "fs");
      if (!(l.gl.linkStatus(p) && l.image(p) == "vs{vs}fs{fs}" && l.gl.binaryLoads == 0 && l.gl.links == 1 && l.stats.misses == 1 && l.stats.hits == 0)) {
        fprintf(stderr, "program_cache_test: %s: not linked from the shaders\n", c.what); return false;
      }
      CHECK(l.stats.corrupt == (c.bytes.size() > kHeaderBytes + kMaxBinaryBytes ? 0u : 1u));  // the reader does not even take the oversize one in
      CHECK(l.store.drain(5000));
    }
    if (readAll(file) != good) { fprintf(stderr, "program_cache_test: %s: the file was not written again\n", c.what); return false; }
    { Launch l(tmp.dir()); l.program("vs", "fs"); CHECK(l.stats.hits == 1); }
  }
  // A record of another key under this key's name (a file copied over another).
  { Launch l(tmp.dir()); l.program("vs2", "fs2"); CHECK(l.store.drain(5000) && filesEnding(tmp.dir(), ".bin") == 2); }
  std::string otherFile; std::error_code ec;
  for (fs::directory_iterator it(tmp.dir(), ec), end; it != end; it.increment(ec)) if (it->path().extension() == ".bin" && it->path().string() != file) otherFile = it->path().string();
  writeAll(file, readAll(otherFile));
  { Launch l(tmp.dir()); const uint32_t p = l.program("vs", "fs"); CHECK(l.image(p) == "vs{vs}fs{fs}" && l.stats.hits == 0 && l.stats.corrupt == 1 && l.gl.binaryLoads == 0); }
  return true;
}

// ---- binaries the driver refuses --------------------------------------------------------------------------------------
bool testRefused(bool emptyNames) {
  TempDir tmp;
  { Launch l(tmp.dir()); l.program("vs", "fs"); CHECK(l.store.drain(5000)); }
  {
    // Once: linked from the shaders, and a fresh binary takes the old one's place.
    Launch l(tmp.dir()); (emptyNames ? l.gl.emptyNamesFromBinary : l.gl.rejectBinaries) = true;
    const uint32_t p = l.gl.createProgram(); l.gl.attachShader(p, l.shader(kVS, "vs")); l.gl.attachShader(p, l.shader(kFS, "fs"));
    CHECK(l.cache->linkProgram(p) == Outcome::Refused);
    CHECK(l.gl.linkStatus(p) && !l.gl.programs[p].fromBinary && l.image(p) == "vs{vs}fs{fs}" && l.gl.binaryLoads == 1 && l.gl.compiles == 2);
    CHECK(l.stats.refused == 1 && l.stats.misses == 1 && l.stats.hits == 0 && l.stats.stored == 1 && l.store.drain(5000));
    Payload pl; const std::string rec = readAll(onlyRecord(tmp.dir())); KeyInput in; in.vertex = sha256("vs", 2); in.fragment = sha256("fs", 2); in.env = kEnv; in.derivativeHint = 0x1100;
    CHECK(decodeRecord(rec, programKey(in), pl) == Decoded::Binary && pl.strikes == 1);
  }
  {
    // Twice: the key is marked, and no binary is written for it any more.
    Launch l(tmp.dir()); (emptyNames ? l.gl.emptyNamesFromBinary : l.gl.rejectBinaries) = true;
    const uint32_t p = l.program("vs", "fs");
    CHECK(l.gl.linkStatus(p) && l.image(p) == "vs{vs}fs{fs}" && l.stats.refused == 1 && l.stats.stored == 0 && l.gl.binaryGets == 0 && l.store.drain(5000));
    CHECK(readAll(onlyRecord(tmp.dir())).size() == kHeaderBytes);
  }
  for (int i = 0; i < 2; ++i) {
    // From then on: not offered to the driver, linked from the shaders, nothing written, whatever the driver would do now.
    Launch l(tmp.dir()); if (i == 0) (emptyNames ? l.gl.emptyNamesFromBinary : l.gl.rejectBinaries) = true;
    const uint32_t p = l.program("vs", "fs");
    CHECK(l.gl.linkStatus(p) && l.gl.binaryLoads == 0 && l.gl.binaryGets == 0 && !l.gl.programs[p].hint);
    CHECK(l.stats.refused == 0 && l.stats.misses == 1 && l.stats.stored == 0 && l.store.drain(5000) && l.store.counts().written == 0);
    CHECK(!fs::exists(tmp.dir() + "/loading"));
    // Another program is cached as ever.
    l.program("vs", "other"); CHECK(l.stats.stored == (i == 0 ? 1u : 0u) && l.stats.hits == (i == 0 ? 0u : 1u));
    CHECK(l.store.drain(5000));
  }
  return true;
}

// A format the driver stopped listing: not offered to it, replaced.
bool testUnlistedFormat() {
  TempDir tmp;
  { Launch l(tmp.dir()); l.program("vs", "fs"); CHECK(l.store.drain(5000)); }
  {
    FakeGl gl; Stats stats; DiskStore store; store.open(tmp.dir(), kEnv, DiskStore::Limits());
    ProgramCache cache(gl, store, stats, kEnv, {0x9999});
    const uint32_t p = gl.createProgram(), vs = gl.createShader(kVS), fs = gl.createShader(kFS);
    cache.shaderSource(vs, "vs", 2); cache.compileShader(vs); cache.shaderSource(fs, "fs", 2); cache.compileShader(fs);
    gl.attachShader(p, vs); gl.attachShader(p, fs);
    CHECK(cache.linkProgram(p) == Outcome::Miss && gl.binaryLoads == 0 && gl.linkStatus(p) && stats.stored == 1 && stats.refused == 0);
  }
  return true;
}

// ---- the sentinel ------------------------------------------------------------------------------------------------------
bool waitFor(const std::function<bool()>& done, int ms) {
  for (int i = 0; i < ms / 5; ++i) { if (done()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
  return done();
}
bool testSentinel() {
  TempDir tmp; const std::string marker = tmp.dir() + "/loading";
  DiskStore::Limits quick; quick.settleMs = 40;
  { Launch l(tmp.dir(), kEnv, quick); l.program("vs", "fs"); CHECK(l.store.drain(5000) && !fs::exists(marker)); }
  {
    // Up while a binary goes to the driver, down once the app has drawn for a while after it.
    std::atomic<uint64_t> draws{0};
    FakeGl gl; Stats stats; DiskStore store;
    CHECK(store.open(tmp.dir(), kEnv, quick, [&] { return draws.load(); }) == DiskStore::Open::Ok);
    ProgramCache cache(gl, store, stats, kEnv, {kFormat});
    auto link = [&] {
      const uint32_t p = gl.createProgram(), vs = gl.createShader(kVS), fs = gl.createShader(kFS);
      cache.shaderSource(vs, "vs", 2); cache.compileShader(vs); cache.shaderSource(fs, "fs", 2); cache.compileShader(fs);
      gl.attachShader(p, vs); gl.attachShader(p, fs); return cache.linkProgram(p);
    };
    CHECK(link() == Outcome::Hit && fs::exists(marker) && store.armed());
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(fs::exists(marker) && store.armed());  // nothing drawn yet: it stays, however long
    draws = 10;
    CHECK(waitFor([&] { return !store.armed(); }, 3000) && !fs::exists(marker));
    CHECK(link() == Outcome::Hit && fs::exists(marker));  // and up again for the next one
    draws = 20;
    CHECK(waitFor([&] { return !store.armed(); }, 3000) && !fs::exists(marker));
    CHECK(link() == Outcome::Hit && fs::exists(marker));
  }
  CHECK(!fs::exists(marker));  // leaving in good order takes it down
  // A launch that died while it was up: the next one starts empty, and says so.
  writeAll(marker, "");
  {
    Launch l(tmp.dir(), kEnv, quick);
    CHECK(l.opened == DiskStore::Open::Recovered && l.store.crashes() == 1 && !fs::exists(marker) && filesEnding(tmp.dir(), ".bin") == 0);
    const uint32_t p = l.program("vs", "fs"); CHECK(l.gl.linkStatus(p) && l.gl.binaryLoads == 0 && l.stats.misses == 1 && l.store.drain(5000));
  }
  // A launch that loaded binaries and lived on: the count starts over, and the next death is a first one again.
  {
    Launch l(tmp.dir(), kEnv, quick); CHECK(l.opened == DiskStore::Open::Ok && l.store.crashes() == 1); l.program("vs", "fs");
    CHECK(l.stats.hits == 1 && waitFor([&] { return !l.store.armed(); }, 3000) && l.store.crashes() == 0);
  }
  writeAll(marker, "");
  {
    Launch l(tmp.dir(), kEnv, quick); CHECK(l.opened == DiskStore::Open::Recovered && l.store.crashes() == 1);
    l.program("vs", "fs"); CHECK(l.stats.misses == 1 && l.store.drain(5000));
  }
  // A launch that loaded nothing proves nothing: the count stays.
  { Launch l(tmp.dir(), kEnv, quick); CHECK(l.opened == DiskStore::Open::Ok && l.store.crashes() == 1); }
  // The second time in a row: off for this build and driver. Nothing is read, written or deferred to a binary.
  writeAll(marker, "");
  for (int i = 0; i < 2; ++i) {
    Launch l(tmp.dir(), kEnv, quick);
    CHECK(l.opened == DiskStore::Open::Disabled && !l.store.enabled() && filesEnding(tmp.dir(), ".bin") == 0);
    const uint32_t p = l.program("vs", "fs");
    CHECK(l.gl.linkStatus(p) && l.gl.binaryLoads == 0 && l.store.drain(1000) && filesEnding(tmp.dir(), ".bin") == 0 && !fs::exists(marker));
  }
  // An app or driver update gives it another go.
  const Digest env2 = envDigest("Qualcomm", "Adreno (TM) 740", "OpenGL ES 3.2 V@0762.10", "8:1700000000001");
  { Launch l(tmp.dir(), env2, quick); CHECK(l.opened == DiskStore::Open::Emptied && l.store.crashes() == 0); l.program("vs", "fs"); CHECK(l.store.drain(5000)); }
  { Launch l(tmp.dir(), env2, quick); l.program("vs", "fs"); CHECK(l.stats.hits == 1); }
  // A folder that cannot be made: off, the program linked as ever.
  writeAll(tmp.dir("blocked"), "a file where the folder should be");
  { Launch l(tmp.dir("blocked") + "/gl-program-cache"); CHECK(l.opened == DiskStore::Open::Failed && !l.store.enabled()); const uint32_t p = l.program("vs", "fs"); CHECK(l.gl.linkStatus(p)); }
  return true;
}

// ---- limits ------------------------------------------------------------------------------------------------------------
bool testLimits() {
  TempDir tmp;
  const std::string pad(3000, 'p');
  DiskStore::Limits small; small.maxBytes = 16 * 1024; small.maxFiles = 1000;
  // Leftovers of writers that died, and a file that is not ours.
  fs::create_directories(tmp.dir());
  writeAll(tmp.dir() + "/0123.bin.0.7.tmp", "half a record"); writeAll(tmp.dir() + "/notes.txt", "kept");
  auto onDisk = [&] { uint64_t n = 0; std::error_code ec; for (fs::directory_iterator it(tmp.dir(), ec), end; it != end; it.increment(ec)) if (it->path().extension() == ".bin") n += fs::file_size(it->path()); return n; };
  auto name = [&](int i) { return "vs" + std::to_string(i) + pad; };
  uint32_t kept = 0;
  {
    // More than fits, all of it this launch's: the first ones stay, the rest are not kept (a launch that evicted
    // its own would leave the next one the wrong half).
    Launch l(tmp.dir(), kEnv, small);
    for (int i = 0; i < 12; ++i) { l.program(name(i), "fs"); CHECK(l.store.drain(5000)); std::this_thread::sleep_for(std::chrono::milliseconds(15)); }  // file times apart
    const auto& c = l.store.counts(); kept = c.written;
    CHECK(kept >= 3 && kept < 12 && c.dropped == 12 - kept && c.evicted == 0 && c.files == kept && c.files == (uint32_t)filesEnding(tmp.dir(), ".bin"));
    CHECK(onDisk() <= small.maxBytes && onDisk() == c.bytes);
    CHECK(filesEnding(tmp.dir(), ".tmp") == 0 && fs::exists(tmp.dir() + "/notes.txt"));
  }
  {
    // The next launch loads those, and what it links beyond them is still not kept: the same programs every launch.
    Launch l(tmp.dir(), kEnv, small);
    for (int i = 0; i < 12; ++i) l.program(name(i), "fs");
    CHECK(l.store.drain(5000) && l.stats.hits == kept && l.stats.misses == 12 - kept && l.store.counts().written == 0 && l.store.counts().evicted == 0);
  }
  {
    // A launch that uses two of them and links others: the others replace the least recently used of the rest.
    Launch l(tmp.dir(), kEnv, small);
    l.program(name(0), "fs"); l.program(name(1), "fs"); CHECK(l.stats.hits == 2 && l.store.drain(5000));
    for (int i = 20; i < 22; ++i) { l.program(name(i), "fs"); CHECK(l.store.drain(5000)); }
    const auto& c = l.store.counts();
    CHECK(c.evicted > 0 && c.written == 2 && c.dropped == 0 && onDisk() <= small.maxBytes && onDisk() == c.bytes);
  }
  {
    Launch l(tmp.dir(), kEnv, small);
    l.program(name(0), "fs"); l.program(name(1), "fs"); l.program(name(20), "fs"); l.program(name(21), "fs"); CHECK(l.stats.hits == 4);
    l.program(name(2), "fs"); CHECK(l.stats.hits == 4 && l.stats.misses == 1);  // the oldest unused one went
    CHECK(l.store.drain(5000));
  }
  {
    // The number of files is limited too, and a record that is used outlives the ones that are not.
    TempDir t2; DiskStore::Limits few; few.maxFiles = 8;
    { Launch l(t2.dir(), kEnv, few); for (int i = 0; i < 8; ++i) { l.program("v" + std::to_string(i), "f"); CHECK(l.store.drain(5000)); std::this_thread::sleep_for(std::chrono::milliseconds(15)); } }
    CHECK(filesEnding(t2.dir(), ".bin") == 8);
    {
      Launch l(t2.dir(), kEnv, few);
      l.program("v0", "f"); CHECK(l.stats.hits == 1 && l.store.drain(5000));  // the oldest, used now
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      l.program("v8", "f"); CHECK(l.store.drain(5000) && l.store.counts().evicted == 2 && filesEnding(t2.dir(), ".bin") == 7);  // v1 and v2 went: down to 6, and v8
    }
    { Launch l(t2.dir(), kEnv, few); l.program("v0", "f"); l.program("v8", "f"); CHECK(l.stats.hits == 2); l.program("v1", "f"); CHECK(l.stats.hits == 2); CHECK(l.store.drain(5000)); }
    // A record written again over itself is not counted twice.
    { Launch l(t2.dir(), kEnv, few); const uint32_t before = (uint32_t)filesEnding(t2.dir(), ".bin"); Key k{}; std::string rec; CHECK(l.store.drain(5000));
      for (const auto& e : fs::directory_iterator(t2.dir())) if (e.path().extension() == ".bin") { std::ifstream f(e.path(), std::ios::binary); rec.assign(std::istreambuf_iterator<char>(f), {}); const std::string h = e.path().stem().string(); for (int i = 0; i < 32; ++i) k[i] = (uint8_t)strtoul(h.substr(i * 2, 2).c_str(), nullptr, 16); break; }
      l.store.write(k, rec); l.store.write(k, rec); CHECK(l.store.drain(5000) && l.store.counts().files == before && (uint32_t)filesEnding(t2.dir(), ".bin") == before); }
  }
  return true;
}

// Two writers of one key (two launches of one app at once, or two threads): whole records only, no leftovers.
bool testTwoWriters() {
  TempDir tmp;
  const Key key = sha256("shared", 6);
  const std::string a = encodeRecord(key, kFormat, std::string(200000, 'a')), b = encodeRecord(key, kFormat, std::string(300000, 'b'));
  {
    DiskStore s1, s2; CHECK(s1.open(tmp.dir(), kEnv, DiskStore::Limits()) != DiskStore::Open::Failed && s2.open(tmp.dir(), kEnv, DiskStore::Limits()) != DiskStore::Open::Failed);
    std::thread t1([&] { for (int i = 0; i < 40; ++i) s1.write(key, a); }), t2([&] { for (int i = 0; i < 40; ++i) s2.write(key, b); });
    bool whole = true; std::string rec; Payload p;
    for (int i = 0; i < 200; ++i) if (s1.read(key, rec) && decodeRecord(rec, key, p) != Decoded::Binary) whole = false;
    t1.join(); t2.join(); CHECK(s1.drain(20000) && s2.drain(20000) && whole);
    CHECK(s1.counts().failed == 0 && s2.counts().failed == 0 && s1.read(key, rec) && (rec == a || rec == b));
  }
  CHECK(filesEnding(tmp.dir(), ".tmp") == 0 && filesEnding(tmp.dir(), ".bin") == 1);
  return true;
}

// ---- the same calls with and without the cache -------------------------------------------------------------------------
struct Rng { uint64_t s; uint32_t next() { s = s * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(s >> 33); } uint32_t upTo(uint32_t n) { return next() % n; } };

// One launch of `steps` random calls on both sides. The page's view after every call: each program's link status and
// what it was linked from, and whatever a query returned.
bool sameAsDriver(const std::string& dir, uint64_t seed, int steps, uint32_t* hits) {
  static const char* kTexts[] = {"alpha", "beta", "gamma", "delta", "BAD one", "epsilon", ""};
  static const char* kNames[] = {"position", "a", "b", "a=1\nb"};
  FakeGl ref; Launch l(dir); Rng r{seed};
  std::vector<uint32_t> shaders, programs;  // the same names on both sides: both drivers hand out the lowest free one
  auto pick = [&](std::vector<uint32_t>& v) { return v.empty() ? 0u : v[r.upTo((uint32_t)v.size())]; };
  for (int step = 0; step < steps; ++step) {
    const uint32_t op = r.upTo(112); const uint32_t s = pick(shaders), p = pick(programs);
    if (op >= 100) {
      // A program made the usual way, with the odd call in between: a text replaced after its compile, a status read
      // before the link, a binding.
      const uint32_t pa = ref.createProgram(), pb = l.gl.createProgram(); CHECK(pa == pb); programs.push_back(pa);
      for (uint32_t type : {kVS, kFS}) {
        const uint32_t a = ref.createShader(type), b = l.gl.createShader(type); CHECK(a == b); shaders.push_back(a);
        std::string t = kTexts[r.upTo(4)]; ref.shaderSource(a, t.data(), (int32_t)t.size()); l.cache->shaderSource(a, t.data(), (int32_t)t.size());
        ref.compileShader(a); l.cache->compileShader(a);
        if (r.upTo(5) == 0) { int32_t x = -1, y = -1; ref.getShaderiv(a, ProgramCache::kCompileStatus, &x); l.cache->getShaderiv(a, ProgramCache::kCompileStatus, &y); CHECK(x == y); }
        if (r.upTo(4) == 0) { t = kTexts[r.upTo(4)]; ref.shaderSource(a, t.data(), (int32_t)t.size()); l.cache->shaderSource(a, t.data(), (int32_t)t.size()); if (r.upTo(2)) { ref.compileShader(a); l.cache->compileShader(a); } }
        ref.attachShader(pa, a); l.gl.attachShader(pa, a);
      }
      if (r.upTo(3) == 0) { const char* n = kNames[r.upTo(4)]; const uint32_t loc = r.upTo(3); ref.bindAttribLocation(pa, loc, n); l.cache->bindAttribLocation(pa, loc, n); }
      ref.linkProgram(pa, false); l.cache->linkProgram(pa);
      if (r.upTo(2)) CHECK(l.store.drain(10000));  // sometimes the record is in the folder before the next link, sometimes not yet
    }
    else if (op < 12) { const uint32_t type = r.upTo(2) ? kVS : kFS; const uint32_t a = ref.createShader(type), b = l.gl.createShader(type); CHECK(a == b); shaders.push_back(a); }
    else if (op < 30) { const std::string t = kTexts[r.upTo(7)]; ref.shaderSource(s, t.data(), (int32_t)t.size()); l.cache->shaderSource(s, t.data(), (int32_t)t.size()); }
    else if (op < 46) { ref.compileShader(s); l.cache->compileShader(s); }
    else if (op < 52) { const uint32_t a = ref.createProgram(), b = l.gl.createProgram(); CHECK(a == b); programs.push_back(a); }
    else if (op < 66) { ref.attachShader(p, s); l.gl.attachShader(p, s); }
    else if (op < 69) { ref.detachShader(p, s); l.cache->detachShader(p, s); }
    else if (op < 73) { const char* n = kNames[r.upTo(4)]; const uint32_t loc = r.upTo(3); ref.bindAttribLocation(p, loc, n); l.cache->bindAttribLocation(p, loc, n); }
    else if (op < 86) { ref.linkProgram(p, false); l.cache->linkProgram(p); }
    else if (op < 90) {
      int32_t a = -1, b = -1; ref.getShaderiv(s, ProgramCache::kCompileStatus, &a); l.cache->getShaderiv(s, ProgramCache::kCompileStatus, &b); CHECK(a == b);
      CHECK(ref.getShaderInfoLog(s) == l.cache->getShaderInfoLog(s));
    }
    else if (op < 93) { ref.deleteShader(s); l.cache->deleteShader(s); shaders.erase(std::remove(shaders.begin(), shaders.end(), s), shaders.end()); }
    else if (op < 96) { ref.deleteProgram(p); l.cache->deleteProgram(p); programs.erase(std::remove(programs.begin(), programs.end(), p), programs.end()); }
    else if (op < 99 || r.upTo(2)) { ref.useProgram(p); l.gl.useProgram(p); }
    else if (r.upTo(2)) { ref.hint = l.gl.hint = 0x1100 + r.upTo(3); }  // gl.hint(FRAGMENT_SHADER_DERIVATIVE_HINT, ...)
    else { const char* names[] = {"q"}; ref.transformFeedbackVaryings(p, 1, names, 0); l.cache->transformFeedbackVaryings(p, 1, names, 0); }
    // The same objects exist, and every program is the one the driver alone made.
    if (ref.programs.size() != l.gl.programs.size() || ref.shaders.size() != l.gl.shaders.size()) { fprintf(stderr, "program_cache_test: seed %llu step %d: the objects differ\n", (unsigned long long)seed, step); return false; }
    for (auto& [name, pr] : ref.programs) {
      auto it = l.gl.programs.find(name);
      if (it == l.gl.programs.end() || it->second.linked != pr.linked || it->second.image != pr.image) {
        fprintf(stderr, "program_cache_test: seed %llu step %d: program %u is \"%s\" through the cache, \"%s\" without\n", (unsigned long long)seed, step, name,
                it == l.gl.programs.end() ? "(gone)" : it->second.image.c_str(), pr.image.c_str());
        return false;
      }
    }
    for (auto& [name, sh] : ref.shaders) CHECK(l.gl.shaders.count(name) && l.gl.shaders[name].source == sh.source && l.gl.shaders[name].deleted == sh.deleted);
  }
  // At the end, what the page reads of every shader.
  for (auto& [name, sh] : ref.shaders) {
    int32_t a = -1, b = -1; ref.getShaderiv(name, ProgramCache::kCompileStatus, &a); l.cache->getShaderiv(name, ProgramCache::kCompileStatus, &b);
    if (a != b) { fprintf(stderr, "program_cache_test: seed %llu: shader %u compile status %d through the cache, %d without\n", (unsigned long long)seed, name, b, a); return false; }
    CHECK(ref.getShaderInfoLog(name) == l.cache->getShaderInfoLog(name));
  }
  CHECK(l.store.drain(10000));
  *hits += l.stats.hits;
  return true;
}
bool testSameAsDriver() {
  TempDir tmp; uint32_t hits = 0;
  // Launch after launch on one folder: later ones find the earlier ones' binaries (the texts and names are few).
  for (uint64_t seed = 1; seed <= 200; ++seed) if (!sameAsDriver(tmp.dir(), seed * 7919, 300, &hits)) return false;
  CHECK(hits > 5000);  // most of them programs an earlier launch stored
  return true;
}

}  // namespace

int main() {
  struct { const char* name; bool (*run)(); } tests[] = {
      {"sha256", testSha256}, {"keys", testKeys}, {"records", testRecords}, {"link uses the compiled text", testLinkUsesCompiledText},
      {"miss then hit", testMissThenHit}, {"what is not cached", testWhatIsNotCached}, {"shared and deleted shaders", testSharedAndDeletedShaders},
      {"reused names", testReusedNames}, {"damaged files", testDamagedFiles}, {"refused (no link)", [] { return testRefused(false); }},
      {"refused (empty names)", [] { return testRefused(true); }}, {"unlisted format", testUnlistedFormat}, {"sentinel", testSentinel}, {"limits", testLimits},
      {"two writers", testTwoWriters}, {"same as the driver", testSameAsDriver}};
  for (auto& t : tests) if (!t.run()) { fprintf(stderr, "program_cache_test: FAILED in \"%s\"\n", t.name); return 1; }
  std::puts("program_cache_test: ok");
  return 0;
}
