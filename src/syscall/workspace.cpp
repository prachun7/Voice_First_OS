#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "voiceos/common.hpp"
#include "voiceos/syscalls.hpp"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace voiceos {

using nlohmann::json;

json OpResult::to_json() const {
  json j = {{"request_id", request_id}, {"operation", operation}, {"api", api}, {"status", status},
            {"return_value", return_value}, {"duration_us", duration_us}, {"data", data}};
  if (error_number) j["errno"] = error_number;
  if (!error.empty()) j["error"] = error;
  return j;
}

ssize_t read_full(int fd, void* buf, size_t n) {
  size_t got = 0;
  auto* p = static_cast<char*>(buf);
  while (got < n) {
    ssize_t r = ::read(fd, p + got, n - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      return got ? static_cast<ssize_t>(got) : -1;
    }
    if (r == 0) break;  // EOF: a short read is not an error
    got += static_cast<size_t>(r);
  }
  return static_cast<ssize_t>(got);
}

ssize_t write_full(int fd, const void* buf, size_t n) {
  size_t put = 0;
  const auto* p = static_cast<const char*>(buf);
  while (put < n) {
    ssize_t w = ::write(fd, p + put, n - put);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -1;  // caller reports partial progress via errno and bytes before failure
    }
    put += static_cast<size_t>(w);
  }
  return static_cast<ssize_t>(put);
}

namespace {

constexpr uint64_t kResolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS;

bool plain_name(const std::string& s) {
  return !s.empty() && s != "." && s != ".." && s.find('/') == std::string::npos && s.size() < 256;
}

OpResult start(const std::string& op, const std::string& api) {
  OpResult r;
  r.operation = op;
  r.api = api;
  return r;
}

OpResult& fail(OpResult& r, int err, const std::string& what) {
  r.status = "ERROR";
  r.error_number = err;
  r.error = what + ": " + std::strerror(err);
  return r;
}

class Timer {
 public:
  explicit Timer(OpResult& r) : r_(r), t0_(mono_ns()) {}
  ~Timer() { r_.duration_us = ns_to_us(mono_ns() - t0_); }
 private:
  OpResult& r_;
  int64_t t0_;
};

struct Fd {
  int fd = -1;
  explicit Fd(int f) : fd(f) {}
  ~Fd() { if (fd >= 0) ::close(fd); }
  Fd(const Fd&) = delete;
};

const char* type_name(unsigned char t) {
  switch (t) {
    case DT_REG: return "file";
    case DT_DIR: return "directory";
    case DT_LNK: return "symlink";
    default: return "other";
  }
}

}  // namespace

Workspace::Workspace(const std::string& root) : root_(root) {
  if (::mkdir(root.c_str(), 0700) != 0 && errno != EEXIST)
    throw std::runtime_error("cannot create workspace " + root + ": " + std::strerror(errno));
  dirfd_ = ::open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dirfd_ < 0) throw std::runtime_error("cannot open workspace " + root + ": " + std::strerror(errno));
  struct stat st{};
  if (::fstat(dirfd_, &st) != 0 || st.st_uid != ::geteuid())
    throw std::runtime_error("workspace " + root + " is not owned by the current user");
}

Workspace::~Workspace() {
  if (dirfd_ >= 0) ::close(dirfd_);
}

int Workspace::open_beneath(const std::string& rel, int flags, mode_t mode) const {
  open_how how{};
  how.flags = static_cast<uint64_t>(flags | O_CLOEXEC);
  how.mode = (flags & (O_CREAT | O_TMPFILE)) ? mode : 0;
  how.resolve = kResolve;
  long fd = ::syscall(SYS_openat2, dirfd_, rel.c_str(), &how, sizeof how);
  if (fd < 0 && errno == ENOSYS) {
    // Kernel < 5.6: only single-component names are allowed, with O_NOFOLLOW.
    if (!plain_name(rel)) return -EXDEV;
    fd = ::openat(dirfd_, rel.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, mode);
  }
  return fd < 0 ? -errno : static_cast<int>(fd);
}

int Workspace::open_parent(const std::string& rel, std::string& leaf) const {
  const auto slash = rel.rfind('/');
  leaf = slash == std::string::npos ? rel : rel.substr(slash + 1);
  if (!plain_name(leaf)) return -EINVAL;
  if (slash == std::string::npos) {
    int d = ::fcntl(dirfd_, F_DUPFD_CLOEXEC, 0);
    return d < 0 ? -errno : d;
  }
  return open_beneath(rel.substr(0, slash), O_PATH | O_DIRECTORY);
}

OpResult Workspace::list(const std::string& rel, size_t max_entries) const {
  OpResult r = start("fs.list", "openat2() + getdents64()");
  Timer t(r);
  Fd d(open_beneath(rel.empty() ? "." : rel, O_RDONLY | O_DIRECTORY));
  if (d.fd < 0) { fail(r, -d.fd, "openat2"); return r; }
  alignas(8) char buf[16384];
  std::vector<std::pair<std::string, std::string>> entries;
  size_t total = 0;
  for (;;) {
    long n = ::syscall(SYS_getdents64, d.fd, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR) continue;
      { fail(r, errno, "getdents64"); return r; }
    }
    if (n == 0) break;
    for (long off = 0; off < n;) {
      auto* e = reinterpret_cast<struct dirent64*>(buf + off);
      off += e->d_reclen;
      if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
      ++total;
      if (entries.size() < max_entries) entries.emplace_back(e->d_name, type_name(e->d_type));
    }
  }
  std::sort(entries.begin(), entries.end());
  json arr = json::array();
  for (auto& [n, ty] : entries) arr.push_back({{"name", n}, {"type", ty}});
  r.data = {{"path", rel.empty() ? "." : rel}, {"entries", arr}, {"total", total},
            {"truncated", total > entries.size()}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult Workspace::mkdir(const std::string& rel) const {
  OpResult r = start("fs.mkdir", "mkdirat()");
  Timer t(r);
  std::string leaf;
  Fd p(open_parent(rel, leaf));
  if (p.fd < 0) { fail(r, -p.fd, "resolve parent"); return r; }
  if (::mkdirat(p.fd, leaf.c_str(), 0755) != 0) { fail(r, errno, "mkdirat"); return r; }
  r.status = "SUCCESS";
  r.return_value = 0;
  r.data = {{"path", rel}};
  return r;
}

OpResult Workspace::create(const std::string& rel) const {
  OpResult r = start("fs.create", "openat2(O_CREAT|O_EXCL)");
  Timer t(r);
  Fd f(open_beneath(rel, O_WRONLY | O_CREAT | O_EXCL, 0600));
  if (f.fd < 0) { fail(r, -f.fd, "openat2"); return r; }
  r.status = "SUCCESS";
  r.return_value = 0;
  r.data = {{"path", rel}};
  return r;
}

OpResult Workspace::read(const std::string& rel, size_t max_bytes) const {
  OpResult r = start("fs.read", "openat2() + read()");
  Timer t(r);
  Fd f(open_beneath(rel, O_RDONLY | O_NOFOLLOW));
  if (f.fd < 0) { fail(r, -f.fd, "openat2"); return r; }
  struct stat st{};
  if (::fstat(f.fd, &st) != 0) { fail(r, errno, "fstat"); return r; }
  if (!S_ISREG(st.st_mode)) { fail(r, EINVAL, "not a regular file"); return r; }
  std::string buf(max_bytes, '\0');
  ssize_t n = read_full(f.fd, buf.data(), max_bytes);
  if (n < 0) { fail(r, errno, "read"); return r; }
  buf.resize(static_cast<size_t>(n));
  // Only valid UTF-8 text is returned for speech; binary content is summarized.
  bool printable = std::all_of(buf.begin(), buf.end(), [](char c) {
    auto u = static_cast<unsigned char>(c);
    return u >= 0x20 || u == '\n' || u == '\t' || u == '\r';
  });
  r.data = {{"path", rel}, {"bytes", n}, {"size", static_cast<long long>(st.st_size)},
            {"truncated", static_cast<long long>(st.st_size) > n}, {"text", printable ? buf : std::string()},
            {"binary", !printable}};
  r.status = "SUCCESS";
  r.return_value = n;
  return r;
}

OpResult Workspace::write(const std::string& rel, const std::string& content, bool append, size_t max_bytes) const {
  OpResult r = start(append ? "fs.append" : "fs.write", append ? "openat2(O_APPEND) + write()" : "openat2(O_TRUNC) + write()");
  Timer t(r);
  if (content.size() > max_bytes) { fail(r, EFBIG, "content too large"); return r; }
  Fd f(open_beneath(rel, O_WRONLY | O_CREAT | O_NOFOLLOW | (append ? O_APPEND : O_TRUNC), 0600));
  if (f.fd < 0) { fail(r, -f.fd, "openat2"); return r; }
  struct stat st{};
  if (::fstat(f.fd, &st) != 0) { fail(r, errno, "fstat"); return r; }
  if (!S_ISREG(st.st_mode)) { fail(r, EINVAL, "not a regular file"); return r; }
  std::string payload = content;
  if (append) payload.push_back('\n');
  ssize_t n = write_full(f.fd, payload.data(), payload.size());
  if (n < 0) { fail(r, errno, "write"); return r; }
  if (::fdatasync(f.fd) != 0) { fail(r, errno, "fdatasync"); return r; }
  r.status = "SUCCESS";
  r.return_value = n;
  r.data = {{"path", rel}, {"bytes", n}};
  return r;
}

OpResult Workspace::rename(const std::string& from, const std::string& to) const {
  OpResult r = start("fs.rename", "renameat2(RENAME_NOREPLACE)");
  Timer t(r);
  std::string lf, lt;
  Fd pf(open_parent(from, lf));
  if (pf.fd < 0) { fail(r, -pf.fd, "resolve source"); return r; }
  Fd pt(open_parent(to, lt));
  if (pt.fd < 0) { fail(r, -pt.fd, "resolve destination"); return r; }
  if (::renameat2(pf.fd, lf.c_str(), pt.fd, lt.c_str(), RENAME_NOREPLACE) != 0) { fail(r, errno, "renameat2"); return r; }
  r.status = "SUCCESS";
  r.return_value = 0;
  r.data = {{"from", from}, {"to", to}};
  return r;
}

OpResult Workspace::stat(const std::string& rel) const {
  OpResult r = start("fs.stat", "newfstatat(AT_SYMLINK_NOFOLLOW)");
  Timer t(r);
  std::string leaf;
  Fd p(open_parent(rel, leaf));
  if (p.fd < 0) { fail(r, -p.fd, "resolve parent"); return r; }
  struct stat st{};
  if (::fstatat(p.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) { fail(r, errno, "fstatat"); return r; }
  const char* type = S_ISREG(st.st_mode) ? "file" : S_ISDIR(st.st_mode) ? "directory" : S_ISLNK(st.st_mode) ? "symlink" : "other";
  r.data = {{"path", rel}, {"type", type}, {"size", static_cast<long long>(st.st_size)},
            {"mode", std::format("{:04o}", st.st_mode & 07777)}, {"uid", st.st_uid},
            {"mtime", static_cast<long long>(st.st_mtim.tv_sec)}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult Workspace::unlink(const std::string& rel, bool directory) const {
  OpResult r = start(directory ? "fs.rmdir" : "fs.unlink", directory ? "unlinkat(AT_REMOVEDIR)" : "unlinkat()");
  Timer t(r);
  std::string leaf;
  Fd p(open_parent(rel, leaf));
  if (p.fd < 0) { fail(r, -p.fd, "resolve parent"); return r; }
  if (::unlinkat(p.fd, leaf.c_str(), directory ? AT_REMOVEDIR : 0) != 0) { fail(r, errno, "unlinkat"); return r; }
  r.status = "SUCCESS";
  r.return_value = 0;
  r.data = {{"path", rel}};
  return r;
}

OpResult Workspace::statfs() const {
  OpResult r = start("fs.statfs", "fstatfs()");
  Timer t(r);
  struct statfs s{};
  if (::fstatfs(dirfd_, &s) != 0) { fail(r, errno, "fstatfs"); return r; }
  const double bs = static_cast<double>(s.f_bsize);
  r.data = {{"total_bytes", static_cast<double>(s.f_blocks) * bs},
            {"free_bytes", static_cast<double>(s.f_bfree) * bs},
            {"available_bytes", static_cast<double>(s.f_bavail) * bs},
            {"used_percent", s.f_blocks ? 100.0 * static_cast<double>(s.f_blocks - s.f_bfree) / static_cast<double>(s.f_blocks) : 0.0}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

}  // namespace voiceos
