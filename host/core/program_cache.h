#pragma once
// The GL program binary cache's logic (host/gl/program_cache.cpp binds it to GLES and to __native; host.json
// gl.programCache, off unless a game asks): the key, the file record, the folder with its limits and its crash
// sentinel, the deferred shader compiles, and what a link does with them. Pure C++17 with the driver behind one
// interface, so host/tests/program_cache_test.cpp runs all of it against a made-up driver and a real temporary folder.
//
// A linked program's binary (glGetProgramBinary, taken right after the link) is kept in
// <appCacheDir>/gl-program-cache/<key>.bin and handed back to the driver (glProgramBinary) when the same program is
// linked again, on this run or a later one.
//
// The key is the SHA-256 of what the link's result depends on:
//   digest(vertex text) digest(fragment text) env  u32(derivative hint)  count  (field(name) u32(location))*
// - the two texts are the ones the shaders were COMPILED from: GL links the last compiled text, which is not the
//   shader's current source when the page set a new one without compiling it;
// - env = SHA-256 of field(GL_VENDOR) field(GL_RENDERER) field(GL_VERSION) field(app build) u32(format version): a
//   driver update or an app update changes every key, and the folder is emptied when it sees another env;
// - GL_FRAGMENT_SHADER_DERIVATIVE_HINT at the link, the one piece of context state a driver may build into a program;
// - the page's bindAttribLocation calls for the program, sorted by name; count and every name carry their length, so
//   no two sets of bindings give the same bytes.
// field(s) is s's byte length as 4 bytes big-endian, then its bytes; u32 is 4 bytes big-endian.
//
// The record (little-endian): "WXGP", version 2, kind, strikes, binary format, binary length, the key's 32 bytes, the
// SHA-256 of the binary, then the binary. Anything that does not check out to the last byte is a miss: the program is
// linked from its shaders and the file written again. kind 2 has no binary: the driver refused this program's binary
// twice, and the program is linked from its shaders without another try (until the folder is emptied).
//
// What keeps a bad binary from costing more than one launch:
// - the checksum: a torn or altered file never reaches the driver;
// - the sentinel: the file "loading" is made before a binary goes to the driver and removed once the app has drawn for
//   a few seconds after the last one. A launch that finds it knows the one before died in that window: the folder is
//   emptied, and the second time the cache stays off until the app or the driver is updated (the file "state").
//   A binary the driver accepts and then draws wrongly without crashing is beyond any check here, which is why the
//   cache is opt-in.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "core/fs.h"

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
      if (fill_ == 0 && n >= 64) { block(p); p += 64; n -= 64; continue; }  // whole blocks straight from the input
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

using Digest = std::array<uint8_t, 32>;
using Key = Digest;

inline Digest sha256(const void* data, size_t n) { Sha256 h; h.update(data, n); return h.digest(); }

inline std::string hex(const Digest& k) {
  static const char* d = "0123456789abcdef"; std::string s(64, '0');
  for (size_t i = 0; i < k.size(); ++i) { s[i * 2] = d[k[i] >> 4]; s[i * 2 + 1] = d[k[i] & 15]; }
  return s;
}

inline constexpr char kMagic[4] = {'W', 'X', 'G', 'P'};
inline constexpr uint32_t kVersion = 2;
inline constexpr uint32_t kKindBinary = 1, kKindRefused = 2;
inline constexpr size_t kHeaderBytes = 88;             // magic, version, kind, strikes, format, length, key, checksum
inline constexpr size_t kMaxBinaryBytes = 16u << 20;   // a program binary larger than this is not kept

inline void u32(Sha256& h, uint32_t n) {
  const uint8_t b[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
  h.update(b, 4);
}
inline void field(Sha256& h, const std::string& s) { u32(h, (uint32_t)s.size()); h.update(s); }

// The driver and the app build a binary was made by and for.
inline Digest envDigest(const std::string& vendor, const std::string& renderer, const std::string& version, const std::string& appBuild) {
  Sha256 h; field(h, vendor); field(h, renderer); field(h, version); field(h, appBuild); u32(h, kVersion);
  return h.digest();
}

// What a program's binary depends on. vertex / fragment: the digests of the texts the two shaders were compiled from.
// attribs: the page's bindAttribLocation calls for the program (name -> location).
struct KeyInput {
  Digest vertex{}, fragment{}, env{};
  uint32_t derivativeHint = 0;  // GL_FRAGMENT_SHADER_DERIVATIVE_HINT when the program is linked
  std::map<std::string, uint32_t> attribs;
};

inline Key programKey(const KeyInput& in) {
  Sha256 h;
  h.update(in.vertex.data(), in.vertex.size()); h.update(in.fragment.data(), in.fragment.size()); h.update(in.env.data(), in.env.size());
  u32(h, in.derivativeHint); u32(h, (uint32_t)in.attribs.size());
  for (auto& [name, loc] : in.attribs) { field(h, name); u32(h, loc); }
  return h.digest();
}

// ---- the file record ------------------------------------------------------------------------------------------------
inline void putU32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s.push_back((char)(uint8_t)(v >> (8 * i))); }
inline uint32_t getU32(const std::string& s, size_t at) {
  uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)(uint8_t)s[at + i] << (8 * i);
  return v;
}

// strikes: how many binaries of this key the driver has refused before this one was made.
inline std::string encodeRecord(const Key& key, uint32_t format, const std::string& binary, uint32_t strikes = 0) {
  std::string s; s.reserve(kHeaderBytes + binary.size());
  s.append(kMagic, 4); putU32(s, kVersion); putU32(s, kKindBinary); putU32(s, strikes); putU32(s, format); putU32(s, (uint32_t)binary.size());
  s.append((const char*)key.data(), key.size());
  const Digest sum = sha256(binary.data(), binary.size()); s.append((const char*)sum.data(), sum.size());
  s += binary;
  return s;
}
inline std::string encodeRefused(const Key& key) {
  std::string s; s.reserve(kHeaderBytes);
  s.append(kMagic, 4); putU32(s, kVersion); putU32(s, kKindRefused); putU32(s, 0); putU32(s, 0); putU32(s, 0);
  s.append((const char*)key.data(), key.size());
  const Digest sum = sha256("", 0); s.append((const char*)sum.data(), sum.size());
  return s;
}

enum class Decoded { Invalid, Binary, Refused };
struct Payload { uint32_t format = 0, strikes = 0; const char* data = nullptr; size_t size = 0; };  // data points into the record

// What a record made for `key` holds; Invalid for anything else (short, long, another key or version, a binary that
// is not the one that was written).
inline Decoded decodeRecord(const std::string& rec, const Key& key, Payload& out) {
  if (rec.size() < kHeaderBytes || memcmp(rec.data(), kMagic, 4) != 0 || getU32(rec, 4) != kVersion) return Decoded::Invalid;
  const uint32_t kind = getU32(rec, 8), len = getU32(rec, 20);
  if (len > kMaxBinaryBytes || rec.size() != kHeaderBytes + len) return Decoded::Invalid;
  if (memcmp(rec.data() + 24, key.data(), key.size()) != 0) return Decoded::Invalid;
  const Digest sum = sha256(rec.data() + kHeaderBytes, len);
  if (memcmp(rec.data() + 56, sum.data(), sum.size()) != 0) return Decoded::Invalid;
  if (kind == kKindRefused) return len == 0 ? Decoded::Refused : Decoded::Invalid;
  if (kind != kKindBinary || len == 0) return Decoded::Invalid;
  out.strikes = getU32(rec, 12); out.format = getU32(rec, 16); out.data = rec.data() + kHeaderBytes; out.size = len;
  return Decoded::Binary;
}

// ---- the folder -----------------------------------------------------------------------------------------------------
struct Store {
  virtual ~Store() = default;
  virtual bool read(const Key& key, std::string& rec) = 0;
  // Replaces the key's record, all of it or nothing (a reader never sees half). May return before it is on the disk.
  virtual void write(const Key& key, std::string rec) = 0;
  // The key's record was just loaded: it is the last one a full folder gives up.
  virtual void used(const Key& key) = 0;
  // A binary is about to go to the driver (the sentinel).
  virtual void loading() = 0;
};

// <dir>/<64 hex>.bin per program, "state" (the env the files belong to and how many launches died while loading), and
// "loading" (the sentinel). open, read and loading are the GL thread's; the files are written, touched and trimmed
// by the store's own thread (core/fs.h: no disk write waits in the frame loop).
class DiskStore : public Store {
 public:
  struct Limits {
    uint64_t maxBytes = 32u << 20;  // of records; the least recently used go first, but none this launch has used
    uint32_t maxFiles = 1024;
    uint32_t settleMs = 5000;       // the sentinel stays this long after the last binary went to the driver
    uint32_t maxCrashes = 2;        // launches in a row that died with the sentinel up before the cache stays off for this env
  };
  enum class Open { Ok, Emptied, Recovered, Disabled, Failed };
  // Emptied: the folder held another env's files (or none). Recovered: the last launch died while a binary was
  // loading; its files are gone. Disabled: that happened maxCrashes times with this env and no launch between them
  // loaded binaries and went on drawing (the count starts over when the sentinel comes down by itself); nothing is
  // read or written.
  // progress: a count that grows while the app draws (null: time alone lifts the sentinel).
  Open open(const std::string& dir, const Digest& env, const Limits& limits, std::function<uint64_t()> progress = nullptr) {
    dir_ = dir; limits_ = limits; progress_ = std::move(progress);
    std::error_code ec; std::filesystem::create_directories(fsPath(dir_), ec);
    if (ec) { error_ = ec.message(); dir_.clear(); return Open::Failed; }
    const std::string envHex = envHex_ = hex(env);
    std::string state; uint32_t crashes = 0; bool sameEnv = false;
    if (slurp(dir_ + "/state", 256, state) && state.size() >= 65 && state.compare(0, 64, envHex) == 0 && state[64] == ' ') {
      sameEnv = true; crashes = (uint32_t)strtoul(state.c_str() + 65, nullptr, 10);
    }
    const bool died = sameEnv && std::filesystem::exists(fsPath(dir_ + "/loading"), ec);
    Open result = Open::Ok;
    if (!sameEnv || died) {
      if (died) ++crashes;
      // The count first: a launch that dies while emptying the folder is still counted.
      if (!writeFileAtomic(dir_ + "/state", envHex + " " + std::to_string(crashes) + "\n", &error_)) { dir_.clear(); return Open::Failed; }
      empty();
      result = died ? Open::Recovered : Open::Emptied;
    }
    crashes_ = crashes;
    if (crashes >= limits_.maxCrashes) { dir_.clear(); return Open::Disabled; }
    { std::lock_guard<std::mutex> g(mu_); jobs_.push_back({Job::Trim, {}, {}}); start(); }
    cv_.notify_one();
    return result;
  }
  ~DiskStore() override {
    { std::lock_guard<std::mutex> g(mu_); stop_ = true; }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    // Leaving in good order is not dying while loading.
    if (armed_) { std::error_code ec; std::filesystem::remove(fsPath(dir_ + "/loading"), ec); }
  }
  bool enabled() const { return !dir_.empty(); }
  const std::string& error() const { return error_; }
  uint32_t crashes() const { return crashes_.load(); }

  bool read(const Key& key, std::string& rec) override {
    return enabled() && slurp(path(key), kHeaderBytes + kMaxBinaryBytes, rec);
  }
  void write(const Key& key, std::string rec) override { post({Job::Write, key, std::move(rec)}); }
  void used(const Key& key) override { post({Job::Touch, key, {}}); }
  void loading() override {
    if (!enabled()) return;
    std::lock_guard<std::mutex> g(mu_);
    lastLoad_ = std::chrono::steady_clock::now(); progressAtLoad_ = progress_ ? progress_() : 0;
    if (armed_) return;  // the store's thread reads the new time when the old one is due
    writeFileAtomic(dir_ + "/loading", std::string());
    armed_ = true; start(); cv_.notify_one();
  }

  // Waits up to timeoutMs for the queued writes to reach the folder. False: some still pending.
  bool drain(int timeoutMs) {
    std::unique_lock<std::mutex> g(mu_);
    return idle_.wait_for(g, std::chrono::milliseconds(timeoutMs), [&] { return jobs_.empty() && !busy_; });
  }
  bool armed() { std::lock_guard<std::mutex> g(mu_); return armed_; }
  // dropped: records not kept because the folder was full of ones this launch uses.
  struct Counts { std::atomic<uint32_t> written{0}, failed{0}, dropped{0}, evicted{0}, files{0}; std::atomic<uint64_t> bytes{0}, bytesWritten{0}; };
  const Counts& counts() const { return counts_; }

 private:
  struct Job { enum Kind { Write, Touch, Trim } kind; Key key; std::string rec; };
  std::string path(const Key& key) const { return dir_ + "/" + hex(key) + ".bin"; }
  static bool slurp(const std::string& path, size_t max, std::string& out) {
    std::ifstream f(fsPath(path), std::ios::binary | std::ios::ate);
    if (!f) return false;
    const std::streamoff n = f.tellg();
    if (n < 0 || (uint64_t)n > max) return false;
    f.seekg(0); out.resize((size_t)n);
    return n == 0 || (bool)f.read(&out[0], n);
  }
  static bool ends(const std::string& s, const char* tail) { const size_t n = strlen(tail); return s.size() >= n && s.compare(s.size() - n, n, tail) == 0; }
  // Every record, every writer's leftover and the sentinel; "state" stays.
  void empty() {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(fsPath(dir_), ec), end; !ec && it != end; it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (ends(name, ".bin") || ends(name, ".tmp")) { std::error_code e2; std::filesystem::remove(it->path(), e2); }
    }
    std::filesystem::remove(fsPath(dir_ + "/loading"), ec);
  }
  void post(Job j) {
    if (!enabled()) return;
    { std::lock_guard<std::mutex> g(mu_); jobs_.push_back(std::move(j)); start(); }
    cv_.notify_one();
  }
  void start() { if (!thread_.joinable()) thread_ = std::thread([this] { run(); }); }  // mu_ held
  void run() {
    for (;;) {
      Job j;
      {
        std::unique_lock<std::mutex> g(mu_);
        busy_ = false; idle_.notify_all();
        for (;;) {
          if (!jobs_.empty()) break;
          if (stop_) return;
          if (!armed_) { cv_.wait(g); continue; }
          const auto due = lastLoad_ + std::chrono::milliseconds(limits_.settleMs);
          if (std::chrono::steady_clock::now() < due) { cv_.wait_until(g, due); continue; }
          // Nothing drawn since the last binary went in (the app is paused, or still loading): another period.
          if (progress_ && progress_() == progressAtLoad_) { lastLoad_ = std::chrono::steady_clock::now(); continue; }
          std::error_code ec; std::filesystem::remove(fsPath(dir_ + "/loading"), ec); armed_ = false;
          // The app drew with what it loaded: whatever killed an earlier launch, it was not this cache every time.
          if (crashes_.load() > 0 && writeFileAtomic(dir_ + "/state", envHex_ + " 0\n")) crashes_ = 0;
        }
        j = std::move(jobs_.front()); jobs_.pop_front(); busy_ = true;
      }
      std::error_code ec;
      if (j.kind == Job::Write) {
        const uint64_t size = j.rec.size();
        const uint64_t old = std::filesystem::file_size(fsPath(path(j.key)), ec); const bool had = !ec;
        // Room first. What this launch has loaded or stored stays: a folder smaller than what the app links would
        // otherwise lose each record just before the next launch asks for it. When all of it is in use, the new
        // record is the one that is not kept.
        auto over = [&] { return counts_.bytes + size - (had ? old : 0) > limits_.maxBytes || counts_.files + (had ? 0 : 1) > limits_.maxFiles; };
        if (over() && !full_) { trim(had ? 0 : size, had ? 0 : 1); full_ = over(); }
        if (over()) { counts_.dropped++; continue; }
        if (writeFileAtomic(path(j.key), j.rec)) {
          counts_.written++; counts_.bytesWritten += size; counts_.bytes += size - (had ? old : 0); if (!had) counts_.files++;
          usedNow_.insert(hex(j.key) + ".bin");
        } else {
          counts_.failed++;
        }
      } else if (j.kind == Job::Touch) {
        std::filesystem::last_write_time(fsPath(path(j.key)), std::filesystem::file_time_type::clock::now(), ec);
        usedNow_.insert(hex(j.key) + ".bin");
      } else {
        trim();
      }
    }
  }
  // Counts the folder and, when it (with a record about to be added) is over a limit, deletes its least recently
  // used records down to 3/4 of both, leaving the ones this launch has used. Leftovers of writers that died (another
  // launch's "*.tmp") go too.
  void trim(uint64_t addBytes = 0, size_t addFiles = 0) {
    struct Entry { std::filesystem::path path; uint64_t size; std::filesystem::file_time_type time; };
    std::vector<Entry> all; uint64_t bytes = 0; std::error_code ec;
    const std::string mine = "." + std::to_string(pid()) + ".";
    for (std::filesystem::directory_iterator it(fsPath(dir_), ec), end; !ec && it != end; it.increment(ec)) {
      const std::string name = it->path().filename().string(); std::error_code e2;
      if (ends(name, ".tmp")) { if (name.find(mine) == std::string::npos) std::filesystem::remove(it->path(), e2); continue; }
      if (!ends(name, ".bin")) continue;
      const uint64_t size = (uint64_t)it->file_size(e2); if (e2) continue;
      const auto time = it->last_write_time(e2); if (e2) continue;
      all.push_back({it->path(), size, time}); bytes += size;
    }
    size_t files = all.size();
    if (bytes + addBytes > limits_.maxBytes || files + addFiles > limits_.maxFiles) {
      std::sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
      const uint64_t wantBytes = limits_.maxBytes / 4 * 3; const size_t wantFiles = limits_.maxFiles / 4 * 3;
      for (const Entry& e : all) {
        if (bytes <= wantBytes && files <= wantFiles) break;
        if (usedNow_.count(e.path.filename().string())) continue;
        std::error_code e2; if (!std::filesystem::remove(e.path, e2) || e2) continue;
        bytes -= e.size; --files; counts_.evicted++;
      }
    }
    counts_.bytes = bytes; counts_.files = (uint32_t)files;
  }
  static unsigned long pid();

  std::string dir_, envHex_, error_; Limits limits_; std::function<uint64_t()> progress_; std::atomic<uint32_t> crashes_{0}; Counts counts_;
  std::mutex mu_; std::condition_variable cv_, idle_; std::deque<Job> jobs_; bool stop_ = false, busy_ = false; std::thread thread_;
  bool armed_ = false; std::chrono::steady_clock::time_point lastLoad_{}; uint64_t progressAtLoad_ = 0;  // mu_
  std::unordered_set<std::string> usedNow_; bool full_ = false;  // the store's thread: file names read or written by this launch
};

// <appCacheDir>/gl-program-cache from the app's files folder: Android's cache folder is the files folder's sibling
// (/data/user/0/<package>/files -> /data/user/0/<package>/cache); other hosts keep one inside their files folder.
inline std::string cacheDirFor(const std::string& filesDir) {
  std::string d = filesDir; while (d.size() > 1 && d.back() == '/') d.pop_back();
  const size_t slash = d.rfind('/');
  if (slash != std::string::npos && d.compare(slash + 1, std::string::npos, "files") == 0) return d.substr(0, slash) + "/cache/gl-program-cache";
  return d + "/cache/gl-program-cache";
}

// ---- the driver -----------------------------------------------------------------------------------------------------
// The GL calls the cache makes, one for one (host/gl/program_cache.cpp), so the test's driver can stand in.
struct Driver {
  virtual ~Driver() = default;
  virtual bool isShader(uint32_t shader) = 0;
  virtual bool isProgram(uint32_t program) = 0;
  virtual void shaderSource(uint32_t shader, const char* src, int32_t len) = 0;
  virtual void compileShader(uint32_t shader) = 0;
  virtual void getShaderiv(uint32_t shader, uint32_t pname, int32_t* out) = 0;
  virtual std::string getShaderInfoLog(uint32_t shader) = 0;
  virtual void detachShader(uint32_t program, uint32_t shader) = 0;
  virtual void deleteShader(uint32_t shader) = 0;
  virtual int attachedShaders(uint32_t program, uint32_t* out, int max) = 0;
  virtual void bindAttribLocation(uint32_t program, uint32_t index, const char* name) = 0;
  virtual void transformFeedbackVaryings(uint32_t program, int32_t count, const char* const* names, uint32_t mode) = 0;
  virtual void deleteProgram(uint32_t program) = 0;
  virtual bool programDeleteStatus(uint32_t program) = 0;  // GL_DELETE_STATUS
  virtual uint32_t derivativeHint() = 0;                   // GL_FRAGMENT_SHADER_DERIVATIVE_HINT
  // glLinkProgram; retrievable: with GL_PROGRAM_BINARY_RETRIEVABLE_HINT set first.
  virtual void linkProgram(uint32_t program, bool retrievable) = 0;
  virtual bool linkStatus(uint32_t program) = 0;
  // glProgramBinary, then GL_LINK_STATUS == GL_TRUE.
  virtual bool programBinary(uint32_t program, uint32_t format, const void* data, size_t size) = 0;
  // glGetProgramBinary of a linked program; false when the driver gives none.
  virtual bool getProgramBinary(uint32_t program, uint32_t& format, std::string& binary) = 0;
  // Whether the linked program names every active uniform, attribute and uniform block it reports.
  virtual bool namesSound(uint32_t program) = 0;
};

// The counters behind __native.shaderCacheStats(): written on the GL thread, read on the page's.
// hits: programs loaded from a binary. misses: programs linked from their shaders that could have been cached.
// bypassed: links the cache does not handle (transform feedback, not one vertex and one fragment shader, a shader
// that did not compile). refused: binaries the driver did not take back or whose program could not name its
// variables. corrupt: files that did not check out. compiles / compilesSkipped: glCompileShader calls made / never
// needed. stored: binaries handed to the writer.
struct Stats { std::atomic<uint32_t> hits{0}, misses{0}, bypassed{0}, refused{0}, corrupt{0}, stored{0}, compiles{0}, compilesSkipped{0}; };

enum class Outcome { Hit, Miss, Refused, Bypassed };

// ---- the cache ------------------------------------------------------------------------------------------------------
// The page's shader and program calls, with the cache between them and the driver. What the page can observe is what
// the driver alone would show, with two exceptions it cannot tell from a fast driver: a shader whose program came
// from a binary reports COMPILE_STATUS true and an empty log without having been compiled in this run (its text
// compiled and linked on this driver when the binary was made), and a program's link may be a load.
//
// compileShader is deferred: the text's digest is noted and glCompileShader waits until something needs its result:
// a link that misses, a status or log query before the link, or a new shaderSource (GL keeps the compiled text, so the
// pending compile runs before the text is replaced). A link that hits never compiles.
class ProgramCache {
 public:
  static constexpr uint32_t kShaderType = 0x8B4Fu, kDeleteStatus = 0x8B80u, kCompileStatus = 0x8B81u, kInfoLogLength = 0x8B84u;
  static constexpr uint32_t kCompletionStatusKhr = 0x91B1u, kFragmentShader = 0x8B30u, kVertexShader = 0x8B31u;

  // formats: the driver's GL_PROGRAM_BINARY_FORMATS. env: envDigest of its strings and the app's build.
  ProgramCache(Driver& gl, Store& store, Stats& stats, const Digest& env, std::vector<uint32_t> formats)
      : gl_(gl), store_(store), stats_(stats), env_(env), formats_(std::move(formats)) {}

  void shaderSource(uint32_t shader, const char* src, int32_t len) {
    Shader* s = gl_.isShader(shader) ? &shaderOf(shader) : nullptr;
    if (s) compileNow(shader, *s);  // the compile the page asked for, of the text it asked it for
    gl_.shaderSource(shader, src, len);
    if (s) { s->source = sha256(src, len > 0 ? (size_t)len : 0); s->hasSource = true; }
  }
  void compileShader(uint32_t shader) {
    if (!gl_.isShader(shader)) { gl_.compileShader(shader); return; }  // GL's error to give
    Shader& s = shaderOf(shader);
    if (!s.hasSource) { gl_.compileShader(shader); s.state = Shader::Unknown; return; }
    s.compiled = s.source; s.state = Shader::Deferred;
  }
  void getShaderiv(uint32_t shader, uint32_t pname, int32_t* out) {
    if (pname == kCompileStatus || pname == kInfoLogLength || pname == kCompletionStatusKhr) {
      if (Shader* s = known(shader)) {
        if (s->state == Shader::Skipped) { *out = pname == kInfoLogLength ? 0 : 1; return; }
        compileNow(shader, *s);
      }
    }
    gl_.getShaderiv(shader, pname, out);
  }
  std::string getShaderInfoLog(uint32_t shader) {
    if (Shader* s = known(shader)) {
      if (s->state == Shader::Skipped) return {};
      compileNow(shader, *s);
    }
    return gl_.getShaderInfoLog(shader);
  }
  void detachShader(uint32_t program, uint32_t shader) {
    gl_.detachShader(program, shader);
    if (!gl_.isShader(shader)) shaders_.erase(shader);  // it was only waiting for this
  }
  void deleteShader(uint32_t shader) {
    gl_.deleteShader(shader);
    auto it = shaders_.find(shader);
    if (it == shaders_.end()) return;
    if (gl_.isShader(shader)) it->second.flagged = true; else shaders_.erase(it);  // still attached somewhere: GL keeps it
  }
  void bindAttribLocation(uint32_t program, uint32_t index, const char* name) {
    gl_.bindAttribLocation(program, index, name);
    if (name && gl_.isProgram(program)) programOf(program).attribs[name] = index;
  }
  void transformFeedbackVaryings(uint32_t program, int32_t count, const char* const* names, uint32_t mode) {
    gl_.transformFeedbackVaryings(program, count, names, mode);
    if (gl_.isProgram(program)) programOf(program).varyings = true;  // linked by the driver from here on
  }
  void deleteProgram(uint32_t program) {
    if (!gl_.isProgram(program)) { gl_.deleteProgram(program); return; }
    uint32_t sh[4] = {}; const int n = gl_.attachedShaders(program, sh, 4);
    gl_.deleteProgram(program);
    if (gl_.isProgram(program)) { programOf(program).flagged = true; return; }  // in use: GL deletes it later, unseen from here
    programs_.erase(program);
    for (int i = 0; i < n && i < 4; ++i) if (!gl_.isShader(sh[i])) shaders_.erase(sh[i]);
  }

  Outcome linkProgram(uint32_t program) {
    uint32_t sh[4] = {}; int n = 0; KeyInput in;
    if (!gl_.isProgram(program) || (n = gl_.attachedShaders(program, sh, 4)) < 0 || !cacheable(program, sh, n, in)) {
      for (int i = 0; i < n && i < 4; ++i) if (Shader* s = known(sh[i])) compileNow(sh[i], *s);
      gl_.linkProgram(program, false);
      stats_.bypassed.fetch_add(1, std::memory_order_relaxed);
      return Outcome::Bypassed;
    }
    const Key key = programKey(in);
    auto compileBoth = [&] { for (int i = 0; i < 2; ++i) compileNow(sh[i], shaderOf(sh[i])); };
    uint32_t strikes = 0; bool refused = false, store = true;
    std::string rec; Payload pl;
    if (store_.read(key, rec)) {
      switch (decodeRecord(rec, key, pl)) {
        case Decoded::Binary:
          if (!listed(pl.format)) break;  // the driver no longer reads this format: a fresh binary replaces it
          store_.loading();
          if (gl_.programBinary(program, pl.format, pl.data, pl.size) && gl_.namesSound(program)) {
            uint32_t skipped = 0;
            for (int i = 0; i < 2; ++i) { Shader& s = shaderOf(sh[i]); if (s.state == Shader::Deferred) { s.state = Shader::Skipped; ++skipped; } }
            stats_.compilesSkipped.fetch_add(skipped, std::memory_order_relaxed);
            stats_.hits.fetch_add(1, std::memory_order_relaxed);
            store_.used(key);
            return Outcome::Hit;
          }
          // The driver does not take its own binary back, or gives a program that cannot name its variables. Once, a
          // fresh binary replaces it (a driver changed under the same version string); twice, the key is left alone.
          stats_.refused.fetch_add(1, std::memory_order_relaxed);
          refused = true; strikes = pl.strikes + 1;
          if (strikes >= 2) { store_.write(key, encodeRefused(key)); store = false; }
          break;
        case Decoded::Refused: store = false; break;
        case Decoded::Invalid: stats_.corrupt.fetch_add(1, std::memory_order_relaxed); break;
      }
    }
    stats_.misses.fetch_add(1, std::memory_order_relaxed);
    compileBoth();
    gl_.linkProgram(program, store);
    // A program that does not link is the page's to read about, as on any link; nothing is kept.
    uint32_t format = 0; std::string binary;
    if (store && gl_.linkStatus(program) && gl_.namesSound(program) && gl_.getProgramBinary(program, format, binary) &&
        !binary.empty() && binary.size() <= kMaxBinaryBytes) {
      store_.write(key, encodeRecord(key, format, binary, strikes));
      stats_.stored.fetch_add(1, std::memory_order_relaxed);
    } else if (refused && store) {
      store_.write(key, encodeRefused(key));  // nothing better to put in the refused binary's place
    }
    return refused ? Outcome::Refused : Outcome::Miss;
  }

  size_t trackedShaders() const { return shaders_.size(); }
  size_t trackedPrograms() const { return programs_.size(); }

 private:
  struct Shader {
    Digest source{};    // of the text the last shaderSource set
    Digest compiled{};  // of the text the last compileShader was asked to compile: what a link uses
    bool hasSource = false, flagged = false;
    // Unknown: never compiled, or compiled without a text of ours (never cached). Deferred: compileShader asked, not
    // yet done. Skipped: never done, and a program made from it came from a binary. Compiled: glCompileShader ran.
    enum State : uint8_t { Unknown, Deferred, Skipped, Compiled } state = Unknown;
  };
  struct Program { std::map<std::string, uint32_t> attribs; bool varyings = false, flagged = false; };

  // A name whose object GL was still keeping when the page deleted it (a shader attached to a program, a program in
  // use) may by now belong to a new object: GL_DELETE_STATUS tells, and what was noted for the old one is dropped.
  Shader* known(uint32_t shader) {
    auto it = shaders_.find(shader);
    if (it == shaders_.end()) return nullptr;
    if (it->second.flagged) {
      int32_t deleted = 0; gl_.getShaderiv(shader, kDeleteStatus, &deleted);
      if (!deleted) { shaders_.erase(it); return nullptr; }
    }
    return &it->second;
  }
  Shader& shaderOf(uint32_t shader) { if (Shader* s = known(shader)) return *s; return shaders_[shader]; }
  Program& programOf(uint32_t program) {
    auto it = programs_.find(program);
    if (it != programs_.end() && it->second.flagged && !gl_.programDeleteStatus(program)) { programs_.erase(it); it = programs_.end(); }
    return it != programs_.end() ? it->second : programs_[program];
  }
  void compileNow(uint32_t shader, Shader& s) {
    if (s.state != Shader::Deferred && s.state != Shader::Skipped) return;
    s.state = Shader::Compiled;
    gl_.compileShader(shader);
    stats_.compiles.fetch_add(1, std::memory_order_relaxed);
  }
  bool listed(uint32_t format) const { for (uint32_t f : formats_) if (f == format) return true; return false; }
  // One vertex and one fragment shader, each compiled (or waiting to be) from a text of ours, no transform feedback.
  bool cacheable(uint32_t program, const uint32_t* sh, int n, KeyInput& in) {
    if (n != 2) return false;
    Program& p = programOf(program);
    if (p.varyings) return false;
    bool vs = false, fs = false;
    for (int i = 0; i < 2; ++i) {
      Shader* s = known(sh[i]);
      if (!s || s->state == Shader::Unknown) return false;
      if (s->state == Shader::Compiled) { int32_t ok = 0; gl_.getShaderiv(sh[i], kCompileStatus, &ok); if (!ok) return false; }
      int32_t type = 0; gl_.getShaderiv(sh[i], kShaderType, &type);
      if ((uint32_t)type == kVertexShader && !vs) { in.vertex = s->compiled; vs = true; }
      else if ((uint32_t)type == kFragmentShader && !fs) { in.fragment = s->compiled; fs = true; }
      else return false;
    }
    in.env = env_; in.attribs = p.attribs; in.derivativeHint = gl_.derivativeHint();
    return vs && fs;
  }

  Driver& gl_; Store& store_; Stats& stats_; Digest env_; std::vector<uint32_t> formats_;
  std::unordered_map<uint32_t, Shader> shaders_;
  std::unordered_map<uint32_t, Program> programs_;
};

}  // namespace pgcache
}  // namespace host

#ifdef _WIN32
#include <process.h>
inline unsigned long host::pgcache::DiskStore::pid() { return (unsigned long)_getpid(); }
#else
#include <unistd.h>
inline unsigned long host::pgcache::DiskStore::pid() { return (unsigned long)getpid(); }
#endif
