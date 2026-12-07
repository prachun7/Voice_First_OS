#include <algorithm>

#include "voiceos/recovery.hpp"

namespace voiceos {

int Backoff::delay_ms_for_attempt(int attempt) const {
  if (attempt < 1) attempt = 1;
  const size_t i = static_cast<size_t>(attempt - 1);
  const int d = i < sched_.size() ? sched_[i] : max_;
  return std::min(d, max_);
}

int64_t Backoff::fail(int64_t now_ns) {
  ++attempts_;
  // The attempt after `attempts_` failures is attempt number attempts_ + 1.
  due_ns_ = now_ns + static_cast<int64_t>(delay_ms_for_attempt(attempts_ + 1)) * 1'000'000;
  return due_ns_;
}

}  // namespace voiceos
