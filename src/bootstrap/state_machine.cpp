#include "voiceos/state_machine.hpp"

#include <stdexcept>

#include "voiceos/common.hpp"

namespace voiceos {

const char* to_string(State s) {
  static const char* n[] = {"BOOTING", "INITIALIZING", "WAITING_FOR_AUDIO", "CALIBRATING", "ENROLLING",
                            "VERIFYING", "VOICE_READY", "LISTENING", "RECOGNIZING", "VALIDATING_COMMAND",
                            "EXECUTING", "RESPONDING", "RECOVERING", "DEGRADED", "MANUAL_MODE", "SHUTTING_DOWN"};
  return n[static_cast<size_t>(s)];
}

const char* to_string(Event e) {
  static const char* n[] = {"Start", "ModelsReady", "ModelsFailed", "AudioReady", "AudioLost", "CalibrationFailed",
                            "NoProfile", "ProfileFound", "EnrollmentDone", "EnrollmentFailed", "ChallengePassed",
                            "ChallengeFailed", "WakeWord", "PushToTalk", "SpeechEnd", "Transcript", "CommandValid",
                            "CommandRejected", "ExecutionDone", "FeedbackDone", "Timeout", "ComponentFailed",
                            "ComponentRecovered", "Degrade", "ManualRequested", "Mute", "Unmute", "SafeMode",
                            "Shutdown"};
  return n[static_cast<size_t>(e)];
}

using S = State;
using E = Event;

const StateSpec& spec(State s) {
  static const StateSpec specs[kNumStates] = {
      {S::BOOTING, "process started", "none", 0, E::Timeout, false},
      {S::INITIALIZING, "Start received; verifying and loading models", "model files, ASR/VAD/KWS/speaker engines", 120000, E::ModelsFailed, false},
      {S::WAITING_FOR_AUDIO, "engines loaded or recovered; capture device not delivering frames", "capture backend (opening)", 5000, E::Timeout, false},
      {S::CALIBRATING, "frames arriving; measuring noise floor", "capture ring (consumer)", 10000, E::Timeout, false},
      {S::ENROLLING, "no speaker profile; waiting for authenticated `voicectl enroll`", "capture ring, speaker embedder", 0, E::Timeout, false},
      {S::VERIFYING, "profile present; startup challenge pending (capture window and backoff handled by the bootstrap)", "capture ring, ASR, speaker embedder", 0, E::Timeout, false},
      {S::VOICE_READY, "challenge passed; generation bumped", "all voice engines", 3000, E::FeedbackDone, true},
      {S::LISTENING, "waiting for wake word or push-to-talk", "capture ring, wake-word engine, pre-roll buffer", 0, E::Timeout, true},
      {S::RECOGNIZING, "wake word detected; capturing command", "capture ring, ASR stream", 8000, E::Timeout, true},
      {S::VALIDATING_COMMAND, "final transcript available", "intent registry, policy engine", 2000, E::CommandRejected, true},
      {S::EXECUTING, "command authorized; sent to dispatcher", "dispatcher connection", 15000, E::Timeout, true},
      {S::RESPONDING, "result available; speaking feedback (capture muted, half-duplex)", "TTS output", 10000, E::FeedbackDone, true},
      {S::RECOVERING, "a component failed; recovery hierarchy running", "recovery coordinator", 30000, E::Timeout, false},
      {S::DEGRADED, "voice commands disabled after repeated failures; manual interface active", "none (retries continue)", 30000, E::Timeout, false},
      {S::MANUAL_MODE, "microphone muted, safe mode, or user selected manual operation", "none; capture closed", 0, E::Timeout, false},
      {S::SHUTTING_DOWN, "Shutdown received", "releasing everything", 0, E::Timeout, false},
  };
  return specs[static_cast<size_t>(s)];
}

const std::vector<Transition>& transition_table() {
  static const std::vector<Transition> t = [] {
    std::vector<Transition> v = {
        {S::BOOTING, E::Start, S::INITIALIZING},
        {S::BOOTING, E::SafeMode, S::MANUAL_MODE},
        {S::INITIALIZING, E::ModelsReady, S::WAITING_FOR_AUDIO},
        {S::INITIALIZING, E::ModelsFailed, S::DEGRADED},
        {S::INITIALIZING, E::SafeMode, S::MANUAL_MODE},
        {S::WAITING_FOR_AUDIO, E::AudioReady, S::CALIBRATING},
        {S::WAITING_FOR_AUDIO, E::Timeout, S::WAITING_FOR_AUDIO},
        {S::WAITING_FOR_AUDIO, E::AudioLost, S::WAITING_FOR_AUDIO},
        {S::CALIBRATING, E::ProfileFound, S::VERIFYING},
        {S::CALIBRATING, E::NoProfile, S::ENROLLING},
        {S::CALIBRATING, E::CalibrationFailed, S::CALIBRATING},
        {S::CALIBRATING, E::Timeout, S::CALIBRATING},
        {S::ENROLLING, E::EnrollmentDone, S::VERIFYING},
        {S::ENROLLING, E::EnrollmentFailed, S::ENROLLING},
        {S::VERIFYING, E::ChallengePassed, S::VOICE_READY},
        {S::VERIFYING, E::ChallengeFailed, S::VERIFYING},
        {S::VERIFYING, E::Timeout, S::VERIFYING},
        {S::VERIFYING, E::NoProfile, S::ENROLLING},
        {S::VOICE_READY, E::FeedbackDone, S::LISTENING},
        {S::LISTENING, E::WakeWord, S::RECOGNIZING},
        {S::LISTENING, E::PushToTalk, S::RECOGNIZING},
        {S::RECOGNIZING, E::Transcript, S::VALIDATING_COMMAND},
        {S::RECOGNIZING, E::CommandRejected, S::RESPONDING},
        {S::RECOGNIZING, E::Timeout, S::LISTENING},
        {S::VALIDATING_COMMAND, E::CommandValid, S::EXECUTING},
        {S::VALIDATING_COMMAND, E::CommandRejected, S::RESPONDING},
        {S::EXECUTING, E::ExecutionDone, S::RESPONDING},
        {S::EXECUTING, E::Timeout, S::RESPONDING},
        {S::RESPONDING, E::FeedbackDone, S::LISTENING},
        {S::RECOVERING, E::ComponentRecovered, S::WAITING_FOR_AUDIO},
        {S::RECOVERING, E::ComponentFailed, S::RECOVERING},
        {S::RECOVERING, E::Timeout, S::RECOVERING},
        {S::RECOVERING, E::Degrade, S::DEGRADED},
        {S::DEGRADED, E::ComponentRecovered, S::WAITING_FOR_AUDIO},
        {S::DEGRADED, E::ComponentFailed, S::DEGRADED},
        {S::DEGRADED, E::Timeout, S::DEGRADED},
        {S::MANUAL_MODE, E::Unmute, S::WAITING_FOR_AUDIO},
    };
    // Failure and control events valid from every voice-pipeline state.
    for (S s : {S::INITIALIZING, S::WAITING_FOR_AUDIO, S::CALIBRATING, S::ENROLLING, S::VERIFYING, S::VOICE_READY,
                S::LISTENING, S::RECOGNIZING, S::VALIDATING_COMMAND, S::EXECUTING, S::RESPONDING}) {
      v.push_back({s, E::ComponentFailed, S::RECOVERING});
      if (s != S::WAITING_FOR_AUDIO && s != S::INITIALIZING) v.push_back({s, E::AudioLost, S::RECOVERING});
    }
    for (S s : {S::INITIALIZING, S::WAITING_FOR_AUDIO, S::CALIBRATING, S::ENROLLING, S::VERIFYING, S::VOICE_READY,
                S::LISTENING, S::RECOGNIZING, S::VALIDATING_COMMAND, S::EXECUTING, S::RESPONDING, S::RECOVERING,
                S::DEGRADED}) {
      v.push_back({s, E::Mute, S::MANUAL_MODE});
      v.push_back({s, E::ManualRequested, S::MANUAL_MODE});
    }
    for (size_t i = 0; i < kNumStates; ++i)
      if (static_cast<S>(i) != S::SHUTTING_DOWN) v.push_back({static_cast<S>(i), E::Shutdown, S::SHUTTING_DOWN});
    return v;
  }();
  return t;
}

StateMachine::StateMachine() {
  for (auto& row : table_) row.fill(-1);
  for (const auto& t : transition_table()) {
    auto& cell = table_[static_cast<size_t>(t.from)][static_cast<size_t>(t.ev)];
    if (cell != -1) throw std::logic_error("duplicate transition in table");
    cell = static_cast<int8_t>(t.to);
  }
  entered_ns_ = mono_ns();
}

std::optional<State> StateMachine::apply(Event ev) {
  std::vector<Listener> ls;
  State from, to;
  uint64_t gen;
  {
    std::lock_guard lk(mu_);
    const int8_t next = table_[static_cast<size_t>(s_)][static_cast<size_t>(ev)];
    if (next < 0) {
      ++rejected_;
      logf(LogLevel::Warning, "state", "illegal transition rejected: {} --{}--> ?", to_string(s_), to_string(ev));
      return std::nullopt;
    }
    from = s_;
    to = static_cast<State>(next);
    if (ev == Event::ChallengePassed) {
      ++gen_;  // a fresh authorized session; nothing from before can execute in it
      verified_ = true;
    } else if (verified_ && !spec(to).commands_allowed) {
      ++gen_;  // authorization lost: invalidate pending commands and in-flight results
      verified_ = false;
    }
    s_ = to;
    entered_ns_ = mono_ns();  // also on self-transitions, so a timeout re-arms instead of repeating
    gen = gen_;
    ls = listeners_;
  }
  for (auto& l : ls) l(from, ev, to, gen);
  return to;
}

State StateMachine::state() const { std::lock_guard lk(mu_); return s_; }
uint64_t StateMachine::generation() const { std::lock_guard lk(mu_); return gen_; }
bool StateMachine::voice_authorized() const { std::lock_guard lk(mu_); return verified_ && spec(s_).commands_allowed; }
void StateMachine::on_transition(Listener l) { std::lock_guard lk(mu_); listeners_.push_back(std::move(l)); }
int64_t StateMachine::entered_ns() const { std::lock_guard lk(mu_); return entered_ns_; }
uint64_t StateMachine::rejected_transitions() const { std::lock_guard lk(mu_); return rejected_; }

}  // namespace voiceos
