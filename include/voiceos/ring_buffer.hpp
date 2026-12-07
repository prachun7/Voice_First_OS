// Bounded, wait-free single-producer / single-consumer ring buffer.
//
// - Storage is allocated once in the constructor; push/pop never allocate.
// - Capacity must be a power of two. One slot is NOT wasted: head and tail are
//   free-running 64-bit counters, so size = head - tail.
// - The producer never blocks: when full, try_push() returns false and the
//   caller counts the drop. A stalled consumer therefore cannot stall capture.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>

namespace voiceos {

// Fixed 64 instead of std::hardware_destructive_interference_size, which GCC
// warns is ABI-unstable across -mtune settings.
inline constexpr size_t kCacheLine = 64;

template <class T>
class SpscRing {
  static_assert(std::is_trivially_copyable_v<T>, "ring elements must be trivially copyable");

 public:
  explicit SpscRing(size_t capacity) : cap_(capacity), mask_(capacity - 1), buf_(new T[capacity]) {
    if (capacity < 2 || (capacity & (capacity - 1)) != 0)
      throw std::invalid_argument("SpscRing capacity must be a power of two >= 2");
  }
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  // Producer side.
  bool try_push(const T& v) noexcept {
    const uint64_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_cache_ >= cap_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h - tail_cache_ >= cap_) {
        overruns_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
    }
    buf_[h & mask_] = v;
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  // Consumer side.
  bool try_pop(T& out) noexcept {
    const uint64_t t = tail_.load(std::memory_order_relaxed);
    if (t == head_cache_) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t == head_cache_) return false;
    }
    out = buf_[t & mask_];
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  // Consumer side: discard everything currently queued (stale audio after recovery).
  size_t drain() noexcept {
    const uint64_t h = head_.load(std::memory_order_acquire);
    const uint64_t t = tail_.load(std::memory_order_relaxed);
    tail_.store(h, std::memory_order_release);
    head_cache_ = h;
    return static_cast<size_t>(h - t);
  }

  size_t size() const noexcept {
    return static_cast<size_t>(head_.load(std::memory_order_acquire) -
                               tail_.load(std::memory_order_acquire));
  }
  size_t capacity() const noexcept { return cap_; }
  uint64_t overruns() const noexcept { return overruns_.load(std::memory_order_relaxed); }
  uint64_t pushed() const noexcept { return head_.load(std::memory_order_relaxed); }

 private:
  const size_t cap_;
  const size_t mask_;
  std::unique_ptr<T[]> buf_;
  alignas(kCacheLine) std::atomic<uint64_t> head_{0};
  alignas(kCacheLine) uint64_t tail_cache_ = 0;  // producer-private
  alignas(kCacheLine) std::atomic<uint64_t> tail_{0};
  alignas(kCacheLine) uint64_t head_cache_ = 0;  // consumer-private
  alignas(kCacheLine) std::atomic<uint64_t> overruns_{0};
};

}  // namespace voiceos
