// Deterministic VoiceOS state machine.
//
// Every (state, event) pair not present in the transition table is rejected.
// Each transition that leaves an authorized state, or that passes through
// RECOVERING, increments the session generation, which invalidates every
// pending command and every in-flight result produced under the old
// generation (docs/architecture.md#state-machine).
#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace voiceos {

enum class State : uint8_t {
  BOOTING, INITIALIZING, WAITING_FOR_AUDIO, CALIBRATING, ENROLLING, VERIFYING, VOICE_READY,
  LISTENING, RECOGNIZING, VALIDATING_COMMAND, EXECUTING, RESPONDING, RECOVERING, DEGRADED,
  MANUAL_MODE, SHUTTING_DOWN,
};
inline constexpr size_t kNumStates = 16;

enum class Event : uint8_t {
  Start, ModelsReady, ModelsFailed, AudioReady, AudioLost, CalibrationFailed,
  NoProfile, ProfileFound, EnrollmentDone, EnrollmentFailed, ChallengePassed, ChallengeFailed,
  WakeWord, PushToTalk, SpeechEnd, Transcript, CommandValid, CommandRejected, ExecutionDone,
  FeedbackDone, Timeout, ComponentFailed, ComponentRecovered, Degrade, ManualRequested,
  Mute, Unmute, SafeMode, Shutdown,
};
inline constexpr size_t kNumEvents = 29;

const char* to_string(State s);
const char* to_string(Event e);

struct StateSpec {
  State state;
  const char* entry;             // entry condition (documentation, also printed by voicectl)
  const char* resources;         // what this state owns
  int timeout_ms;                // 0 = none
  Event on_timeout;              // event injected on timeout
  bool commands_allowed;         // may OS-affecting commands execute here?
};
const StateSpec& spec(State s);

struct Transition { State from; Event ev; State to; };
const std::vector<Transition>& transition_table();

class StateMachine {
 public:
  using Listener = std::function<void(State from, Event ev, State to, uint64_t generation)>;
  StateMachine();
  // Applies an event. Returns the new state, or nullopt if the transition is illegal.
  std::optional<State> apply(Event ev);
  State state() const;
  uint64_t generation() const;
  // Voice is "verified" between passing the challenge and the next generation bump.
  bool voice_authorized() const;
  void on_transition(Listener l);
  int64_t entered_ns() const;
  uint64_t rejected_transitions() const;

 private:
  mutable std::mutex mu_;
  State s_ = State::BOOTING;
  uint64_t gen_ = 1;
  bool verified_ = false;
  int64_t entered_ns_ = 0;
  uint64_t rejected_ = 0;
  std::vector<Listener> listeners_;
  std::array<std::array<int8_t, kNumEvents>, kNumStates> table_{};
};

// Bounded, thread-safe event queue. push() never blocks: when full it returns
// false so producers (audio callbacks, IPC) cannot be stalled by the consumer.
template <class T>
class BoundedQueue {
 public:
  explicit BoundedQueue(size_t cap) : cap_(cap) {}
  bool push(T v) {
    {
      std::lock_guard lk(mu_);
      if (q_.size() >= cap_) { ++dropped_; return false; }
      q_.push_back(std::move(v));
    }
    cv_.notify_one();
    return true;
  }
  // Waits up to timeout_ms. Returns nullopt on timeout.
  std::optional<T> pop(int timeout_ms) {
    std::unique_lock lk(mu_);
    if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !q_.empty(); })) return std::nullopt;
    T v = std::move(q_.front());
    q_.pop_front();
    return v;
  }
  void clear() { std::lock_guard lk(mu_); q_.clear(); }
  size_t size() const { std::lock_guard lk(mu_); return q_.size(); }
  uint64_t dropped() const { std::lock_guard lk(mu_); return dropped_; }

 private:
  size_t cap_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<T> q_;
  uint64_t dropped_ = 0;
};

}  // namespace voiceos
