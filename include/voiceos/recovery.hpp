// Bounded exponential backoff and the recovery coordinator's supervision model.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

namespace voiceos {

// Attempt 1 uses schedule[0] (normally 0 = immediate), then schedule[1], ...
// and finally max_ms forever. Never busy-waits: callers sleep/poll until due().
class Backoff {
 public:
  Backoff(std::vector<int> schedule_ms, int max_ms) : sched_(std::move(schedule_ms)), max_(max_ms) {}
  int delay_ms_for_attempt(int attempt) const;  // attempt >= 1
  // Records a failure at `now`; returns the time the next attempt is due.
  int64_t fail(int64_t now_ns);
  void reset() { attempts_ = 0; due_ns_ = 0; }
  bool due(int64_t now_ns) const { return now_ns >= due_ns_; }
  int64_t due_ns() const { return due_ns_; }
  int attempts() const { return attempts_; }

 private:
  std::vector<int> sched_;
  int max_;
  int attempts_ = 0;
  int64_t due_ns_ = 0;
};

// One supervised component.
struct ComponentSpec {
  std::string name;               // e.g. voiced
  std::string unit;               // systemd user unit, e.g. voiced.service
  std::vector<std::string> argv;  // process backend command line
  std::string health_socket;      // optional: SEQPACKET socket answering {"type":"ping"}
  int health_timeout_ms = 3000;
  int stall_ms = 10000;           // max age of the component's progress counter
};

}  // namespace voiceos
