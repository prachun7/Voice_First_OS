#include "voiceos/common.hpp"

#include <fcntl.h>
#include <pwd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>

#include "voiceos/build_config.hpp"
#if VOICEOS_WITH_SYSTEMD
#include <systemd/sd-journal.h>
#endif

namespace voiceos {

LogLevel& log_threshold() noexcept {
  static LogLevel lvl = LogLevel::Info;
  return lvl;
}

void set_log_level(std::string_view name) {
  if (name == "debug") log_threshold() = LogLevel::Debug;
  else if (name == "info") log_threshold() = LogLevel::Info;
  else if (name == "notice") log_threshold() = LogLevel::Notice;
  else if (name == "warning") log_threshold() = LogLevel::Warning;
  else if (name == "error") log_threshold() = LogLevel::Error;
}

static const char* level_name(LogLevel l) {
  switch (l) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Notice: return "NOTICE";
    case LogLevel::Warning: return "WARN";
    case LogLevel::Error: return "ERROR";
  }
  return "?";
}

void log_record(LogLevel lvl, std::string_view component, std::string_view message,
                std::string_view request_id) {
  if (static_cast<int>(lvl) > static_cast<int>(log_threshold())) return;
#if VOICEOS_WITH_SYSTEMD
  static const bool journald = std::getenv("JOURNAL_STREAM") != nullptr;
  if (journald) {
    std::string comp(component), msg(message), rid(request_id);
    sd_journal_send("MESSAGE=%s", msg.c_str(), "PRIORITY=%d", static_cast<int>(lvl),
                    "VOICEOS_COMPONENT=%s", comp.c_str(), "VOICEOS_REQUEST_ID=%s",
                    rid.empty() ? "-" : rid.c_str(), nullptr);
    return;
  }
#endif
  static std::mutex mu;
  std::lock_guard lk(mu);
  std::fprintf(stderr, "[%10.3f] %-6s %-10.*s %.*s%s%.*s\n", ns_to_ms(mono_ns()) / 1000.0,
               level_name(lvl), static_cast<int>(component.size()), component.data(),
               static_cast<int>(message.size()), message.data(), request_id.empty() ? "" : " req=",
               static_cast<int>(request_id.size()), request_id.data());
}

std::string new_request_id() {
  unsigned char b[16];
  size_t got = 0;
  while (got < sizeof b) {
    ssize_t r = getrandom(b + got, sizeof b - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("getrandom failed");
    }
    got += static_cast<size_t>(r);
  }
  static const char* hex = "0123456789abcdef";
  std::string s(32, '0');
  for (size_t i = 0; i < 16; ++i) {
    s[2 * i] = hex[b[i] >> 4];
    s[2 * i + 1] = hex[b[i] & 15];
  }
  return s;
}

bool kernel_cmdline_safe_mode(const std::string& cmdline_path) {
  std::ifstream in(cmdline_path);
  std::string tok;
  bool safe = false;
  // The last occurrence wins, matching the kernel's own convention.
  while (in >> tok) {
    if (tok == "voiceos.safe_mode=1" || tok == "voiceos.safe_mode") safe = true;
    else if (tok == "voiceos.safe_mode=0") safe = false;
  }
  return safe;
}

static std::string ensure_private_dir(const std::string& path) {
  // Create each component; the final one must be 0700 and owned by us.
  std::string cur;
  std::stringstream ss(path);
  std::string part;
  if (!path.empty() && path[0] == '/') cur = "/";
  while (std::getline(ss, part, '/')) {
    if (part.empty()) continue;
    cur += part;
    if (::mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST)
      throw std::runtime_error("mkdir " + cur + ": " + std::to_string(errno));
    cur += "/";
  }
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) throw std::runtime_error("stat " + path);
  if (st.st_uid != ::getuid()) throw std::runtime_error(path + " not owned by current user");
  if ((st.st_mode & 077) != 0) ::chmod(path.c_str(), 0700);
  return path;
}

static std::string home_dir() {
  if (const char* h = std::getenv("HOME"); h && *h) return h;
  if (passwd* pw = getpwuid(getuid())) return pw->pw_dir;
  throw std::runtime_error("cannot determine home directory");
}

std::string runtime_dir() {
  if (const char* o = std::getenv("VOICEOS_RUNTIME_DIR"); o && *o) return ensure_private_dir(o);
  if (const char* x = std::getenv("XDG_RUNTIME_DIR"); x && *x)
    return ensure_private_dir(std::string(x) + "/voiceos");
  return ensure_private_dir("/run/user/" + std::to_string(getuid()) + "/voiceos");
}

std::string state_dir() {
  if (const char* o = std::getenv("VOICEOS_STATE_DIR"); o && *o) return ensure_private_dir(o);
  if (const char* x = std::getenv("XDG_STATE_HOME"); x && *x)
    return ensure_private_dir(std::string(x) + "/voiceos");
  return ensure_private_dir(home_dir() + "/.local/state/voiceos");
}

}  // namespace voiceos
