// Tests for host/net/http_body.h: a mid-body read error (timeout or reset) or
// short read against Content-Length fails the response instead of returning 200
// with partial bytes.
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
#include "net/http_body.h"

using host::HttpResponse;
using namespace host::http_body;

static void testCompleteBody() {
  HttpResponse res;
  res.status = 200;
  res.headers = {{"Content-Length", "11"}, {"Content-Type", "application/javascript"}};
  std::vector<std::string> chunks = {"hello ", "world"};
  size_t i = 0;
  bool ok = readAll("GET", res, [&](std::string& dst, std::string&) {
    if (i >= chunks.size()) return -1;
    const std::string& c = chunks[i++];
    dst.append(c);
    return (int)c.size();
  });
  assert(ok);
  assert(res.status == 200);
  assert(res.error.empty());
  assert(res.body == "hello world");
}

static void testMidBodyTimeoutRejects() {
  HttpResponse res;
  res.status = 200;
  res.headers = {{"Content-Length", "1000"}};
  int step = 0;
  bool ok = readAll("GET", res, [&](std::string& dst, std::string& err) {
    if (step++ == 0) {
      dst.append(256, 'A');
      return 256;
    }
    err = "java.net.SocketTimeoutException: Read timed out";
    return -2;
  });
  assert(!ok);
  assert(res.status == 0);
  assert(res.body.empty());
  assert(res.error.find("SocketTimeoutException") != std::string::npos);
}

static void testMidBodyConnectionResetRejects() {
  HttpResponse res;
  res.status = 200;
  res.headers = {{"Transfer-Encoding", "chunked"}};
  int step = 0;
  bool ok = readAll("GET", res, [&](std::string& dst, std::string& err) {
    if (step++ == 0) {
      dst.append("partial-chunk");
      return 13;
    }
    err = "java.net.SocketException: Connection reset";
    return -2;
  });
  assert(!ok);
  assert(res.status == 0);
  assert(res.body.empty());
  assert(res.error.find("Connection reset") != std::string::npos);
}

static void testCleanEofTruncationAgainstContentLength() {
  HttpResponse res;
  res.status = 200;
  res.headers = {{"content-length", "1000"}};
  int step = 0;
  bool ok = readAll("GET", res, [&](std::string& dst, std::string&) {
    if (step++ == 0) {
      dst.append(400, 'B');
      return 400;
    }
    return -1;  // EOF before Content-Length reached
  });
  assert(!ok);
  assert(res.status == 0);
  assert(res.body.empty());
  assert(res.error.find("truncated body: got 400 of 1000 bytes") != std::string::npos);
}

static void testHeadAndNoContentAllowEmptyBody() {
  {
    HttpResponse res;
    res.status = 200;
    res.headers = {{"Content-Length", "1000"}};
    bool ok = readAll("HEAD", res, [](std::string&, std::string&) { return -1; });
    assert(ok);
    assert(res.status == 200);
    assert(res.error.empty());
    assert(res.body.empty());
  }
  for (int code : {204, 304}) {
    HttpResponse res;
    res.status = code;
    res.headers = {{"Content-Length", "1000"}};
    bool ok = readAll("GET", res, [](std::string&, std::string&) { return -1; });
    assert(ok);
    assert(res.status == code);
    assert(res.error.empty());
  }
}

static void testCompressedAndChunkedIgnoreContentLength() {
  {
    HttpResponse res;
    res.status = 200;
    res.headers = {{"Content-Encoding", "gzip"}, {"Content-Length", "1000"}};
    int step = 0;
    bool ok = readAll("GET", res, [&](std::string& dst, std::string&) {
      if (step++ == 0) { dst.append(400, 'G'); return 400; }
      return -1;
    });
    assert(ok);
    assert(res.status == 200);
    assert(res.body.size() == 400);
  }
  {
    HttpResponse res;
    res.status = 200;
    res.headers = {{"Transfer-Encoding", "chunked"}};
    int step = 0;
    bool ok = readAll("GET", res, [&](std::string& dst, std::string&) {
      if (step == 0) { step++; return 0; }  // zero-byte read retries instead of truncating
      if (step == 1) { step++; dst.append("chunk"); return 5; }
      return -1;
    });
    assert(ok);
    assert(res.status == 200);
    assert(res.body == "chunk");
  }
}

int main() {
  testCompleteBody();
  testMidBodyTimeoutRejects();
  testMidBodyConnectionResetRejects();
  testCleanEofTruncationAgainstContentLength();
  testHeadAndNoContentAllowEmptyBody();
  testCompressedAndChunkedIgnoreContentLength();
  std::puts("http_body_test: ok");
  return 0;
}
