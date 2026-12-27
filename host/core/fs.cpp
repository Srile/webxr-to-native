// writeFileDurable (core/fs.h): a file replaced so that a crash or a power cut leaves the old contents or the new,
// never a torn or empty file. The data goes to "<path>.tmp", which is synced to the disk, renamed over the path, and
// then the directory that holds both is synced too, so the rename itself survives (POSIX; Windows has no directory
// handle to sync and its MoveFileEx replace is journaled by NTFS).
// writeFileAtomic: the same replace without the two syncs, for a file whose reader checks what it reads (a cache).
#include "core/fs.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace host {
namespace {
#ifndef _WIN32
// Apple's fsync stops at the drive's cache; F_FULLFSYNC is what reaches the medium (the call SQLite makes too).
int syncFd(int fd) {
#ifdef F_FULLFSYNC
  if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
#endif
  return fsync(fd);
}
#endif
}  // namespace

namespace {
// `data` into `tmp` (mode 0600), synced when `durable`, then renamed over `path` (and the directory synced).
bool replaceFile(const std::string& path, const std::string& tmp, const std::string& data, bool durable, std::string* error) {
  auto fail = [&](const char* what) { if (error) *error = std::string(what) + ": " + strerror(errno); return false; };
#ifdef _WIN32
  int fd = _wopen(fsPath(tmp).c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
  if (fd < 0) return fail("open");
  for (size_t at = 0; at < data.size();) {
    unsigned chunk = (unsigned)std::min<size_t>(data.size() - at, 1u << 30);
    int w = _write(fd, data.data() + at, chunk); if (w <= 0) { _close(fd); return fail("write"); }
    at += (size_t)w;
  }
  if (durable && _commit(fd) != 0) { _close(fd); return fail("sync"); }
  if (_close(fd) != 0) return fail("close");
  std::error_code ec; std::filesystem::rename(fsPath(tmp), fsPath(path), ec);  // replaces the old file (unlike std::rename)
  if (ec) { if (error) *error = "rename: " + ec.message(); return false; }
  return true;
#else
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return fail("open");
  for (size_t at = 0; at < data.size();) {
    ssize_t w = ::write(fd, data.data() + at, data.size() - at);
    if (w < 0) { if (errno == EINTR) continue; int e = errno; ::close(fd); errno = e; return fail("write"); }
    at += (size_t)w;
  }
  if (durable && syncFd(fd) != 0) { int e = errno; ::close(fd); errno = e; return fail("sync"); }
  if (::close(fd) != 0) return fail("close");
  if (::rename(tmp.c_str(), path.c_str()) != 0) return fail("rename");
  if (!durable) return true;
  size_t slash = path.rfind('/'); std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
  int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) return fail("open dir");  // the new contents are in place; only the rename's durability is unconfirmed
  int rc = fsync(dfd); int e = errno; ::close(dfd); errno = e;
  if (rc != 0) return fail("sync dir");
  return true;
#endif
}
}  // namespace

bool writeFileDurable(const std::string& path, const std::string& data, std::string* error) {
  return replaceFile(path, path + ".tmp", data, true, error);
}

bool writeFileAtomic(const std::string& path, const std::string& data, std::string* error) {
  static std::atomic<uint32_t> serial{0};
#ifdef _WIN32
  const unsigned long pid = (unsigned long)_getpid();
#else
  const unsigned long pid = (unsigned long)getpid();
#endif
  const std::string tmp = path + "." + std::to_string(pid) + "." + std::to_string(serial.fetch_add(1) + 1) + ".tmp";
  if (replaceFile(path, tmp, data, false, error)) return true;
  std::error_code ec; std::filesystem::remove(fsPath(tmp), ec);  // nobody else knows this name
  return false;
}

}  // namespace host
