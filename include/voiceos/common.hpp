// Common utilities: monotonic clock, structured logging, request identifiers.
#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <format>
#include <string>
#include <string_view>

namespace voiceos {

// All pipeline timestamps use CLOCK_MONOTONIC (never wall-clock time).
inline int64_t mono_ns() noexcept {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}
inline double ns_to_ms(int64_t ns) noexcept { return static_cast<double>(ns) / 1e6; }
inline double ns_to_us(int64_t ns) noexcept { return static_cast<double>(ns) / 1e3; }

enum class LogLevel : int { Debug = 7, Info = 6, Notice = 5, Warning = 4, Error = 3 };

// Global minimum level; set from voiceos.toml [logging] level.
LogLevel& log_threshold() noexcept;
void set_log_level(std::string_view name);

// Writes a structured record. When running under journald (JOURNAL_STREAM set)
// and built with systemd support, fields are sent via sd_journal_send so they
// can be filtered (journalctl VOICEOS_COMPONENT=asr). Otherwise a single line
// goes to stderr. Never pass raw speech, passwords or embeddings here.
void log_record(LogLevel lvl, std::string_view component, std::string_view message,
                std::string_view request_id = {});

template <class... Args>
void logf(LogLevel lvl, std::string_view component, std::format_string<Args...> fmt,
          Args&&... args) {
  if (static_cast<int>(lvl) > static_cast<int>(log_threshold())) return;
  log_record(lvl, component, std::format(fmt, std::forward<Args>(args)...));
}

// Request identifier: 128 random bits from getrandom(), hex encoded.
std::string new_request_id();

// Reads /proc/cmdline and returns true when `voiceos.safe_mode=1` is present.
bool kernel_cmdline_safe_mode(const std::string& cmdline_path = "/proc/cmdline");

// $XDG_RUNTIME_DIR/voiceos (created 0700), falling back to /run/user/<uid>/voiceos.
std::string runtime_dir();
// $XDG_STATE_HOME/voiceos (created 0700), falling back to ~/.local/state/voiceos.
std::string state_dir();

}  // namespace voiceos
