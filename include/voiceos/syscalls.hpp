// Controlled Linux system-call layer used by the dispatcher.
//
// Every filesystem operation is resolved relative to a workspace directory fd
// with openat2(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS),
// so "..", absolute paths, symlinks and /proc magic links cannot escape it,
// and the check is made by the kernel at open time (no TOCTOU window).
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace voiceos {

struct OpResult {
  std::string request_id;
  std::string operation;      // e.g. fs.mkdir
  std::string api;            // libc / syscall API actually invoked, e.g. "mkdirat()"
  std::string status = "ERROR";  // SUCCESS | ERROR | DENIED | UNCERTAIN | DRY_RUN
  long return_value = -1;
  int error_number = 0;
  std::string error;          // human readable
  double duration_us = 0;
  nlohmann::json data = nlohmann::json::object();
  nlohmann::json to_json() const;
};

class Workspace {
 public:
  // Creates the directory (0700) if missing and opens it with O_PATH|O_DIRECTORY.
  explicit Workspace(const std::string& root);
  ~Workspace();
  Workspace(const Workspace&) = delete;
  Workspace& operator=(const Workspace&) = delete;
  int fd() const { return dirfd_; }
  const std::string& root() const { return root_; }

  // openat2 beneath the workspace. Returns fd or -errno.
  int open_beneath(const std::string& rel, int flags, mode_t mode = 0) const;
  // Opens the parent directory of `rel` beneath the workspace and returns its fd
  // plus the final component (which must be a plain name). Returns -errno on error.
  int open_parent(const std::string& rel, std::string& leaf) const;

  OpResult list(const std::string& rel, size_t max_entries = 200) const;
  OpResult mkdir(const std::string& rel) const;
  OpResult create(const std::string& rel) const;
  OpResult read(const std::string& rel, size_t max_bytes) const;
  OpResult write(const std::string& rel, const std::string& content, bool append, size_t max_bytes) const;
  OpResult rename(const std::string& from, const std::string& to) const;
  OpResult stat(const std::string& rel) const;
  OpResult unlink(const std::string& rel, bool directory) const;
  OpResult statfs() const;

 private:
  std::string root_;
  int dirfd_ = -1;
};

// System information operations.
OpResult op_uname();
OpResult op_sysinfo();
OpResult op_cpuinfo();
OpResult op_ids();
OpResult op_uptime();
OpResult op_self_pid();
OpResult op_list_processes(size_t max = 50);

// Process control restricted to an allowlist of absolute executable paths.
struct AppEntry { std::string name, path; };
std::vector<AppEntry> parse_allowlist(const std::vector<std::string>& entries);
OpResult op_spawn_app(const AppEntry& app);
// Stops processes owned by the caller whose /proc/<pid>/exe resolves to app.path.
// Uses pidfd_open + pidfd_send_signal so a recycled PID is never signalled.
OpResult op_stop_app(const AppEntry& app);

// Full read/write loops that handle EINTR and short transfers.
ssize_t read_full(int fd, void* buf, size_t n);
ssize_t write_full(int fd, const void* buf, size_t n);

}  // namespace voiceos
