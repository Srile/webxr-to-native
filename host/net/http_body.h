#pragma once
// Reads an HTTP response body to EOF, failing on any transport/read error or
// short read against Content-Length so a cut-off download is never handed back
// as a complete 200 response.
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include "net/http.h"

namespace host::http_body {

inline bool iequals(const std::string& a, const char* b) {
  size_t i = 0;
  for (; i < a.size() && b[i]; ++i) {
    if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
  }
  return i == a.size() && b[i] == '\0';
}

inline std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
  return s.substr(a, b - a);
}

inline bool parseNonNegativeInt64(const std::string& raw, int64_t& out) {
  std::string s = trim(raw);
  if (s.empty()) return false;
  int64_t v = 0;
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    int d = c - '0';
    if (v > (kMax - d) / 10) return false;
    v = v * 10 + d;
  }
  out = v;
  return true;
}

// Returns the expected body byte count from headers, or -1 when Content-Length
// does not constrain the decoded body (HEAD, 1xx/204/304, chunked, compressed,
// missing or conflicting headers).
inline int64_t expectedContentLength(
    const std::string& method,
    int status,
    const std::vector<std::pair<std::string, std::string>>& headers) {
  if (iequals(method, "HEAD") || status == 204 || status == 304 || (status >= 100 && status < 200)) return -1;
  int64_t len = -1;
  for (const auto& kv : headers) {
    if (iequals(kv.first, "transfer-encoding") && !trim(kv.second).empty()) return -1;
    if (iequals(kv.first, "content-encoding")) {
      std::string enc = trim(kv.second);
      if (!enc.empty() && !iequals(enc, "identity")) return -1;
    }
    if (iequals(kv.first, "content-length")) {
      int64_t parsed = -1;
      if (!parseNonNegativeInt64(kv.second, parsed)) return -1;
      if (len >= 0 && len != parsed) return -1;
      len = parsed;
    }
  }
  return len;
}

// readChunk(std::string& dst, std::string& err) returns:
//   > 0: bytes appended to dst
//     0: zero-byte read (retry)
//    -1: EOF
//  < -1: transport/read error, with err describing the failure
template <typename ReadChunk>
bool readAll(const std::string& method, HttpResponse& out, ReadChunk&& readChunk) {
  for (;;) {
    std::string err;
    int n = readChunk(out.body, err);
    if (n < -1) {
      out.body.clear();
      out.status = 0;
      out.error = err.empty() ? "body read failed" : std::move(err);
      return false;
    }
    if (n == -1) break;
  }
  int64_t expected = expectedContentLength(method, out.status, out.headers);
  if (expected >= 0 && out.body.size() < (size_t)expected) {
    size_t got = out.body.size();
    out.body.clear();
    out.status = 0;
    out.error = "truncated body: got " + std::to_string(got) + " of " + std::to_string(expected) + " bytes";
    return false;
  }
  return true;
}

}  // namespace host::http_body
