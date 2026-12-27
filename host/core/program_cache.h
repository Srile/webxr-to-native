#pragma once
// The GL program binary cache's logic (host/gl/program_cache.cpp binds it to GLES and to __native): the cache key,
// the file record, reflection validation, lazy shader compilation state, and what a link does with them. Pure C++17
// with the GL calls and the files behind two small interfaces, so host/tests/program_cache_test.cpp runs it against
// a made-up driver and a real temporary folder.
//
// A linked program's binary (glGetProgramBinary) is kept in <appCacheDir>/gl-program-cache/<key>.bin. The key is the
// SHA-256 of the program's inputs and of the driver that compiled it:
//   field(vertexSource) field(fragmentSource) field(GL_VENDOR) field(GL_RENDERER) field(GL_VERSION) [field(attribs)]
// where field(s) is s's byte length as 4 bytes big-endian, then s's bytes. `attribs` is there only when the page bound
// attribute locations before the link (bindAttribLocation): "<name>=<location>\n" per binding, sorted by name. A new
// driver (an OS update) changes GL_VERSION and so every key; a changed shader changes its own key only.
//
// The record: "WXGP", version 1, binary format, binary length (each 4 bytes little-endian), the key's 32 bytes, then
// the binary. Anything else (short, long, another key or version, a format the driver does not list) is not loaded.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>
#include "core/fs.h"
#ifndef _WIN32
#include <unistd.h>
#endif

namespace host {
namespace pgcache {

// ---- SHA-256 (FIPS 180-4) -------------------------------------------------------------------------------------------
class Sha256 {
 public:
  Sha256() { reset(); }
  void reset() {
    static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(h_, init, sizeof h_); len_ = 0; fill_ = 0;
  }
  void update(const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data; len_ += n;
    while (n) {
      const size_t take = 64 - fill_ < n ? 64 - fill_ : n;
      memcpy(buf_ + fill_, p, take); fill_ += take; p += take; n -= take;
      if (fill_ == 64) { block(buf_); fill_ = 0; }
    }
  }
  void update(const std::string& s) { update(s.data(), s.size()); }
  std::array<uint8_t, 32> digest() {
    const uint64_t bits = len_ * 8; const uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (fill_ != 56) update(&zero, 1);
    uint8_t lenBytes[8]; for (int i = 0; i < 8; ++i) lenBytes[i] = (uint8_t)(bits >> (56 - 8 * i));
    update(lenBytes, 8);
    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) out[i * 4 + j] = (uint8_t)(h_[i] >> (24 - 8 * j));
    reset(); return out;
  }

 private:
  static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const uint8_t* b) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 | (uint32_t)b[i * 4 + 2] << 8 | b[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b1 = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b1) ^ (a & c) ^ (b1 & c));
      h = g; g = f; f = e; e = d + t1; d = c; c = b1; b1 = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b1; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
  uint32_t h_[8]; uint64_t len_; uint8_t buf_[64]; size_t fill_;
};

using Key = std::array<uint8_t, 32>;

inline std::string hex(const Key& k) {
  static const char* d = "0123456789abcdef"; std::string s(64, '0');
  for (size_t i = 0; i < k.size(); ++i) { s[i * 2] = d[k[i] >> 4]; s[i * 2 + 1] = d[k[i] & 15]; }
  return s;
}

// What a program's binary depends on. attribs: the page's bindAttribLocation calls for it (name -> location).
struct KeyInput {
  std::string vertexSource, fragmentSource, vendor, renderer, version;
  std::map<std::string, uint32_t> attribs;
};

inline void field(Sha256& h, const std::string& s) {
  const uint32_t n = (uint32_t)s.size();
  const uint8_t len[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
  h.update(len, 4); h.update(s);
}

inline Key programKey(const KeyInput& in) {
  Sha256 h;
  field(h, in.vertexSource); field(h, in.fragmentSource); field(h, in.vendor); field(h, in.renderer); field(h, in.version);
  if (!in.attribs.empty()) {
    std::string a; for (auto& [name, loc] : in.attribs) a += name + "=" + std::to_string(loc) + "\n";
    field(h, a);
  }
  return h.digest();
}

// ---- the file record ------------------------------------------------------------------------------------------------
inline constexpr char kMagic[4] = {'W', 'X', 'G', 'P'};
inline constexpr uint32_t kVersion = 1;
inline constexpr size_t kHeaderBytes = 48;             // magic, version, format, length, key
inline constexpr size_t kMaxBinaryBytes = 16u << 20;   // a program binary larger than this is not kept

inline void putU32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s.push_back((char)(uint8_t)(v >> (8 * i))); }
inline uint32_t getU32(const std::string& s, size_t at) {
  uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)(uint8_t)s[at + i] << (8 * i);
  return v;
}

inline std::string encodeRecord(const Key& key, uint32_t format, const std::string& binary) {
  std::string s; s.reserve(kHeaderBytes + binary.size());
  s.append(kMagic, 4); putU32(s, kVersion); putU32(s, format); putU32(s, (uint32_t)binary.size());
  s.append((const char*)key.data(), key.size()); s += binary;
  return s;
}

// The binary and its format from a record made for `key`; false for anything else.
inline bool decodeRecord(const std::string& rec, const Key& key, uint32_t& format, std::string& binary) {
  if (rec.size() < kHeaderBytes || memcmp(rec.data(), kMagic, 4) != 0 || getU32(rec, 4) != kVersion) return false;
  const uint32_t len = getU32(rec, 12);
  if (len == 0 || len > kMaxBinaryBytes || rec.size() != kHeaderBytes + len) return false;
  if (memcmp(rec.data() + 16, key.data(), key.size()) != 0) return false;
  format = getU32(rec, 8); binary.assign(rec, kHeaderBytes, len);
  return true;
}

// ---- files ----------------------------------------------------------------------------------------------------------
struct Files {
  virtual ~Files() = default;
  virtual bool read(const std::string& path, std::string& out) = 0;
  // All of `bytes` at `path` or nothing: a reader never sees half a record (written aside, then renamed over it).
  virtual bool writeAtomic(const std::string& path, const std::string& bytes) = 0;
  // Deletes `path` (nothing when it is not there).
  virtual void remove(const std::string& path) = 0;
};

struct DiskFiles : Files {
  void remove(const std::string& path) override { std::error_code ec; std::filesystem::remove(fsPath(path), ec); }
  bool read(const std::string& path, std::string& out) override {
    std::ifstream f(fsPath(path), std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end); const std::streamoff n = f.tellg();
    if (n < 0 || (uint64_t)n > kHeaderBytes + kMaxBinaryBytes) return false;
    f.seekg(0); out.resize((size_t)n);
    return n == 0 || (bool)f.read(out.data(), n);
  }
  bool writeAtomic(const std::string& path, const std::string& bytes) override {
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && fflush(f) == 0;
#ifndef _WIN32
    ok = ok && fsync(fileno(f)) == 0;
#endif
    ok = fclose(f) == 0 && ok;
    std::error_code ec;
    if (ok) std::filesystem::rename(fsPath(tmp), fsPath(path), ec);
    if (!ok || ec) { std::filesystem::remove(fsPath(tmp), ec); return false; }
    return true;
  }
};

// ---- GL -------------------------------------------------------------------------------------------------------------
struct Gl {
  virtual ~Gl() = default;
  // glProgramBinary, then GL_LINK_STATUS == GL_TRUE.
  virtual bool programBinary(uint32_t program, uint32_t format, const std::string& binary) = 0;
  // GL_PROGRAM_BINARY_RETRIEVABLE_HINT, glLinkProgram, then GL_LINK_STATUS == GL_TRUE.
  virtual bool linkRetrievable(uint32_t program) = 0;
  // glGetProgramBinary of a linked program; false when the driver gives none.
  virtual bool getBinary(uint32_t program, uint32_t& format, std::string& binary) = 0;
  // Whether a linked program can name every active uniform and active attribute it reports: false when a count is
  // negative, a max-length query is <= 0 for a non-zero count, or any active uniform / attribute entry returns an empty
  // name (some mobile drivers load cached binaries via glProgramBinary with GL_LINK_STATUS == GL_TRUE and
  // GL_ACTIVE_UNIFORM_MAX_LENGTH > 0 while individual uniforms still return "").
  virtual bool reflectionSound(uint32_t program) = 0;
};

// Safe active-name reader: provides a floor buffer (256 bytes) when maxLen is misreported small, clamps reported length
// to the buffer capacity, and falls back to strnlen when a driver writes the name into buf but leaves *len == 0.
template <class QueryFn>
inline std::string readActiveName(int32_t maxLen, QueryFn&& query) {
  constexpr int32_t kFloor = 256;
  constexpr int32_t kCap = 1 << 20;
  const int32_t clamped = maxLen < 0 ? 0 : (maxLen > kCap ? kCap : maxLen);
  const int32_t bufSize = std::max(clamped + 1, kFloor);
  std::string buf((size_t)bufSize, '\0');
  int32_t len = 0;
  query(bufSize, &len, buf.data());
  buf.back() = '\0';
  size_t n = 0;
  if (len > 0) {
    n = std::min((size_t)len, (size_t)(bufSize - 1));
    const char* nul = (const char*)memchr(buf.data(), '\0', n);
    if (nul) n = (size_t)(nul - buf.data());
  } else {
    n = strnlen(buf.data(), (size_t)(bufSize - 1));
  }
  buf.resize(n);
  return buf;
}

// Pure C++ reflection-name check shared by DriverGl::reflectionSound (host/gl/program_cache.cpp) and
// host/tests/program_cache_test.cpp. Verifies both max-length queries and that every active uniform (0..uniforms-1) and
// active attribute (0..attribs-1) returns a non-empty name.
template <class ReadUniform, class ReadAttrib>
inline bool activeNamesSound(int32_t uniforms, int32_t uniformMaxLen, ReadUniform&& readUniform,
                             int32_t attribs, int32_t attribMaxLen, ReadAttrib&& readAttrib) {
  if (uniforms < 0 || attribs < 0) return false;
  if (uniforms > 0 && uniformMaxLen <= 0) return false;
  if (attribs > 0 && attribMaxLen <= 0) return false;
  for (int32_t i = 0; i < uniforms; ++i) {
    const std::string name = readActiveName(uniformMaxLen, [&](int32_t size, int32_t* len, char* buf) {
      readUniform((uint32_t)i, size, len, buf);
    });
    if (name.empty()) return false;
  }
  for (int32_t i = 0; i < attribs; ++i) {
    const std::string name = readActiveName(attribMaxLen, [&](int32_t size, int32_t* len, char* buf) {
      readAttrib((uint32_t)i, size, len, buf);
    });
    if (name.empty()) return false;
  }
  return true;
}

// The counters behind __native.shaderCacheStats(): written on the GL thread, read on the page's.
// refused: binaries the driver loaded but whose program could not name its uniforms or attributes (reflectionSound).
struct Stats { std::atomic<uint32_t> hits{0}, misses{0}, writes{0}, refused{0}, compilesSkipped{0}; };

enum class Outcome { Hit, Miss, Refused };

// Links `program` from <dir>/<hex key>.bin when that holds a binary this driver accepts; otherwise links it from its
// shaders and (re)writes the file. Every failure on the cached path (missing, short, corrupt, another key, a format
// the driver no longer lists, glProgramBinary refused after a driver update) ends in the normal link, so the page
// always gets the program its shaders make. `formats`: the driver's GL_PROGRAM_BINARY_FORMATS.
// A binary the driver loads into a program that cannot name its uniforms or attributes is refused: its file is
// deleted and the program linked from its shaders, a miss that is not written again in this link (Outcome::Refused).
inline Outcome link(Gl& gl, Files& files, Stats& stats, const std::string& dir, uint32_t program, const Key& key,
                    const std::vector<uint32_t>& formats) {
  const std::string path = dir + "/" + hex(key) + ".bin";
  auto listed = [&](uint32_t f) { for (uint32_t x : formats) if (x == f) return true; return false; };
  std::string rec, binary; uint32_t format = 0;
  if (files.read(path, rec) && decodeRecord(rec, key, format, binary) && listed(format) && gl.programBinary(program, format, binary)) {
    if (gl.reflectionSound(program)) {
      stats.hits.fetch_add(1, std::memory_order_relaxed);
      return Outcome::Hit;
    }
    stats.refused.fetch_add(1, std::memory_order_relaxed);
    stats.misses.fetch_add(1, std::memory_order_relaxed);
    files.remove(path);
    gl.linkRetrievable(program);  // from its shaders; a failure is the page's to read, as on any link
    return Outcome::Refused;
  }
  stats.misses.fetch_add(1, std::memory_order_relaxed);
  if (!gl.linkRetrievable(program)) return Outcome::Miss;  // the shaders do not link: the page reads why; nothing kept
  binary.clear();
  if (gl.reflectionSound(program) && gl.getBinary(program, format, binary) && !binary.empty() &&
      binary.size() <= kMaxBinaryBytes && files.writeAtomic(path, encodeRecord(key, format, binary)))
    stats.writes.fetch_add(1, std::memory_order_relaxed);
  return Outcome::Miss;
}

// <appCacheDir>/gl-program-cache from the app's files folder: Android's cache folder is the files folder's sibling
// (/data/user/0/<package>/files -> /data/user/0/<package>/cache); other hosts keep one inside their files folder.
inline std::string cacheDirFor(const std::string& filesDir) {
  std::string d = filesDir; while (d.size() > 1 && d.back() == '/') d.pop_back();
  const size_t slash = d.rfind('/');
  if (slash != std::string::npos && d.compare(slash + 1, std::string::npos, "files") == 0) return d.substr(0, slash) + "/cache/gl-program-cache";
  return d + "/cache/gl-program-cache";
}

// ---- lazy shader compilation ----------------------------------------------------------------------------------------
// Shaders whose compileShader is deferred until either linkProgram misses the program binary cache (or bypasses it) or
// the page inspects compile results before linking. On a binary cache hit, attached Deferred shaders become Cached and
// glCompileShader is never sent to the driver; post-link checks (getShaderInfoLog, getShaderParameter(COMPILE_STATUS /
// INFO_LOG_LENGTH / COMPLETION_STATUS_KHR), and reflection collection) answer success/empty without compiling.
enum class ShaderState : uint8_t { Deferred, Cached, Compiled };
enum class QueryAction : uint8_t { PassThrough, ReturnTrue, ReturnZero };

class LazyShaders {
 public:
  static constexpr uint32_t kCompileStatus = 0x8B81u;        // GL_COMPILE_STATUS
  static constexpr uint32_t kInfoLogLength = 0x8B84u;        // GL_INFO_LOG_LENGTH
  static constexpr uint32_t kCompletionStatusKhr = 0x91B1u;  // GL_COMPLETION_STATUS_KHR

  void onSource(uint32_t shader) { states_.erase(shader); }
  void onCompile(uint32_t shader) { states_[shader] = ShaderState::Deferred; }
  void onDeleted(uint32_t shader) { states_.erase(shader); }
  bool empty() const { return states_.empty(); }

  bool canSkipCompile(uint32_t shader) const {
    auto it = states_.find(shader);
    return it != states_.end() && (it->second == ShaderState::Deferred || it->second == ShaderState::Cached);
  }

  template <class Compile>
  void ensureCompiled(uint32_t shader, Compile&& compile) {
    auto it = states_.find(shader);
    if (it != states_.end() && (it->second == ShaderState::Deferred || it->second == ShaderState::Cached)) {
      it->second = ShaderState::Compiled;
      compile(shader);
    }
  }

  // Called after a binary cache hit for the program's attached shaders. Returns how many deferred compiles were skipped.
  uint32_t markCached(const uint32_t* shaders, size_t n) {
    uint32_t skipped = 0;
    for (size_t i = 0; i < n; ++i) {
      auto it = states_.find(shaders[i]);
      if (it != states_.end() && it->second == ShaderState::Deferred) {
        it->second = ShaderState::Cached;
        ++skipped;
      }
    }
    return skipped;
  }

  template <class Compile>
  QueryAction onGetShaderiv(uint32_t shader, uint32_t pname, Compile&& compile) {
    if (pname != kCompileStatus && pname != kInfoLogLength && pname != kCompletionStatusKhr)
      return QueryAction::PassThrough;
    auto it = states_.find(shader);
    if (it == states_.end() || it->second == ShaderState::Compiled) return QueryAction::PassThrough;
    if (it->second == ShaderState::Cached)
      return pname == kInfoLogLength ? QueryAction::ReturnZero : QueryAction::ReturnTrue;
    it->second = ShaderState::Compiled;
    compile(shader);
    return QueryAction::PassThrough;
  }

  // Returns true when the caller should answer "" without querying GL.
  template <class Compile>
  bool onGetShaderInfoLog(uint32_t shader, Compile&& compile) {
    auto it = states_.find(shader);
    if (it == states_.end() || it->second == ShaderState::Compiled) return false;
    if (it->second == ShaderState::Cached) return true;
    it->second = ShaderState::Compiled;
    compile(shader);
    return false;
  }

 private:
  std::unordered_map<uint32_t, ShaderState> states_;
};

}  // namespace pgcache
}  // namespace host
