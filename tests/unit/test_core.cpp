// Unit tests: ring buffer, audio conversion, configuration, intent grammar,
// argument validation, policy, speaker math, state machine, backoff, hashing.
#include <gtest/gtest.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <thread>

#include "voiceos/asr.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/integrity.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/policy.hpp"
#include "voiceos/recovery.hpp"
#include "voiceos/ring_buffer.hpp"
#include "voiceos/speaker.hpp"
#include "voiceos/state_machine.hpp"

using namespace voiceos;
namespace fs = std::filesystem;
static const std::string kCfg = std::string(VOICEOS_SOURCE_DIR) + "/config";

// ------------------------------------------------------------ ring buffer
TEST(RingBuffer, RejectsNonPowerOfTwo) { EXPECT_THROW(SpscRing<int>(100), std::invalid_argument); }

TEST(RingBuffer, FifoAndOverrunCounting) {
  SpscRing<int> r(4);
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(r.try_push(i));
  EXPECT_FALSE(r.try_push(99));  // full: producer never blocks
  EXPECT_EQ(r.overruns(), 1u);
  int v;
  for (int i = 0; i < 4; ++i) { ASSERT_TRUE(r.try_pop(v)); EXPECT_EQ(v, i); }
  EXPECT_FALSE(r.try_pop(v));
}

TEST(RingBuffer, DrainDiscardsStaleData) {
  SpscRing<int> r(8);
  for (int i = 0; i < 5; ++i) r.try_push(i);
  EXPECT_EQ(r.drain(), 5u);
  int v;
  EXPECT_FALSE(r.try_pop(v));
  r.try_push(7);
  ASSERT_TRUE(r.try_pop(v));
  EXPECT_EQ(v, 7);
}

TEST(RingBuffer, ConcurrentProducerConsumerPreservesOrder) {
  SpscRing<uint64_t> r(256);
  constexpr uint64_t N = 200000;
  std::thread prod([&] { for (uint64_t i = 0; i < N;) if (r.try_push(i)) ++i; });
  uint64_t expect = 0, v;
  while (expect < N) if (r.try_pop(v)) { ASSERT_EQ(v, expect); ++expect; }
  prod.join();
}

// ------------------------------------------------------------ audio
static std::vector<float> sine(int rate, double hz, double seconds) {
  std::vector<float> x(static_cast<size_t>(rate * seconds));
  for (size_t i = 0; i < x.size(); ++i) x[i] = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * hz * i / rate));
  return x;
}
static double rms(const float* x, size_t n) {
  double e = 0;
  for (size_t i = 0; i < n; ++i) e += x[i] * x[i];
  return std::sqrt(e / n);
}

TEST(Resampler, PreservesInBandToneAndRateRatio) {
  for (int in : {8000, 22050, 44100, 48000}) {
    Resampler rs(in, 16000);
    auto x = sine(in, 440, 1.0);
    std::vector<float> y(20000);
    size_t n = rs.process(x.data(), x.size(), y.data(), y.size());
    EXPECT_NEAR(static_cast<double>(n), 16000.0, 40.0) << in;
    EXPECT_NEAR(rms(y.data() + 1000, n - 2000), 0.5 / std::sqrt(2.0), 0.02) << in;
  }
}

TEST(Resampler, AttenuatesAboveNyquist) {
  Resampler rs(48000, 16000);
  auto x = sine(48000, 12000, 1.0);  // above the 8 kHz output Nyquist: must not alias in
  std::vector<float> y(20000);
  size_t n = rs.process(x.data(), x.size(), y.data(), y.size());
  EXPECT_LT(rms(y.data() + 1000, n - 2000), 0.05);
}

TEST(FrameAssembler, StereoInt16To16kMonoFrames) {
  AudioConfig c;
  c.dc_removal = false;
  FrameRing ring(1024);
  AudioStats st;
  FrameAssembler fa(c, 48000, 2, ring, st);
  std::vector<int16_t> buf(48000 * 2);
  for (size_t i = 0; i < 48000; ++i) buf[2 * i] = buf[2 * i + 1] = static_cast<int16_t>(10000 * std::sin(2 * std::numbers::pi * 300 * i / 48000.0));
  fa.push_s16(buf.data(), 48000, 1000);
  EXPECT_NEAR(static_cast<double>(st.frames_captured.load()), 50.0, 1.0);  // 1 s / 20 ms
  AudioFrame f;
  ASSERT_TRUE(ring.try_pop(f));
  EXPECT_EQ(f.n, 320u);
  EXPECT_EQ(f.seq, 0u);
  EXPECT_EQ(f.t_ns, 1000);
}

TEST(FrameAssembler, CountsDropsAndFlagsDiscontinuity) {
  AudioConfig c;
  FrameRing ring(4);
  AudioStats st;
  FrameAssembler fa(c, 16000, 1, ring, st);
  std::vector<float> x(16000, 0.1f);
  fa.push_f32(x.data(), x.size(), 0);  // 50 frames into a 4-slot ring nobody drains
  EXPECT_EQ(st.frames_captured.load(), 4u);
  EXPECT_EQ(st.frames_dropped.load(), 46u);
  AudioFrame f;
  while (ring.try_pop(f)) {}
  fa.push_f32(x.data(), 320, 0);
  ASSERT_TRUE(ring.try_pop(f));
  EXPECT_TRUE(f.flags & kFlagDiscontinuity);
}

TEST(Wav, RoundTrip) {
  const std::string p = (fs::temp_directory_path() / "voiceos-ut.wav").string();
  auto x = sine(16000, 1000, 0.5);
  write_wav_16k_mono(p, x);
  auto y = read_wav_16k_mono(p);
  ASSERT_EQ(x.size(), y.size());
  for (size_t i = 0; i < x.size(); ++i) ASSERT_NEAR(x[i], y[i], 1.0 / 16000);
  fs::remove(p);
}

TEST(Wav, RejectsGarbage) {
  const std::string p = (fs::temp_directory_path() / "voiceos-bad.wav").string();
  std::ofstream(p) << "not a wav file at all";
  EXPECT_THROW(read_wav(p), std::runtime_error);
  fs::remove(p);
}

// ------------------------------------------------------------ config
static std::string copy_config() {
  const auto d = fs::temp_directory_path() / ("voiceos-cfg-" + std::to_string(getpid()) + "-" + std::to_string(mono_ns()));
  fs::copy(kCfg, d, fs::copy_options::recursive);
  return d.string();
}

TEST(Config, LoadsShippedConfiguration) {
  VoiceOSConfig c = load_config(kCfg);
  EXPECT_EQ(c.audio.frame_ms, 20);
  EXPECT_FALSE(c.dev_mode);
  EXPECT_FALSE(c.policy.allow_voice_level3);
  EXPECT_GT(c.speaker.threshold, 0.0f);
  EXPECT_EQ(c.bootstrap.challenge_phrases.size(), 6u);
}

TEST(Config, RejectsUnknownKeysAndBadValues) {
  const std::string d = copy_config();
  std::ofstream(d + "/audio.toml", std::ios::app) << "\n[extra]\nfoo = 1\n";
  EXPECT_THROW(load_config(d), std::runtime_error);
  fs::copy_file(kCfg + "/audio.toml", d + "/audio.toml", fs::copy_options::overwrite_existing);
  std::string s;
  { std::ifstream in(d + "/audio.toml"); s.assign(std::istreambuf_iterator<char>(in), {}); }
  s.replace(s.find("frame_ms = 20"), 13, "frame_ms = 15");
  std::ofstream(d + "/audio.toml") << s;
  EXPECT_THROW(load_config(d), std::runtime_error);
  fs::remove_all(d);
}

TEST(Config, MissingFileIsAnError) {
  const std::string d = copy_config();
  fs::remove(d + "/recovery.toml");
  EXPECT_THROW(load_config(d), std::runtime_error);
  fs::remove_all(d);
}

TEST(Config, SafeModeKernelParameter) {
  const std::string p = (fs::temp_directory_path() / "cmdline").string();
  std::ofstream(p) << "BOOT_IMAGE=/vmlinuz root=/dev/sda1 quiet voiceos.safe_mode=1\n";
  EXPECT_TRUE(kernel_cmdline_safe_mode(p));
  std::ofstream(p) << "BOOT_IMAGE=/vmlinuz voiceos.safe_mode=1 voiceos.safe_mode=0\n";
  EXPECT_FALSE(kernel_cmdline_safe_mode(p));
  std::ofstream(p) << "BOOT_IMAGE=/vmlinuz quiet\n";
  EXPECT_FALSE(kernel_cmdline_safe_mode(p));
  fs::remove(p);
}

// ------------------------------------------------------------ text
TEST(Text, WerFormula) {
  auto e = word_errors("create a directory called projects", "create directory called the projects");
  EXPECT_EQ(e.ref_words, 5u);
  EXPECT_EQ(e.sub + e.del + e.ins, 2u);  // one deletion ("a"), one insertion ("the")
  EXPECT_DOUBLE_EQ(wer(e), 0.4);
  EXPECT_DOUBLE_EQ(wer(word_errors("a b c", "a b c")), 0.0);
  EXPECT_EQ(normalize_transcript("  Show MEMORY, usage! "), "show memory usage");
}

// ------------------------------------------------------------ intent
class IntentTest : public ::testing::Test {
 protected:
  IntentRegistry reg = IntentRegistry::load(kCfg + "/commands.json", load_config(kCfg).policy.launch_allowlist);
};

TEST_F(IntentTest, ExampleFromSpecification) {
  auto r = reg.parse("Create a directory called projects.");
  ASSERT_EQ(r.status, ParseStatus::Ok) << r.detail;
  EXPECT_EQ(r.command->intent, "CREATE_DIRECTORY");
  EXPECT_EQ(r.command->arguments["name"], "projects");
  auto j = r.command->to_json();
  EXPECT_EQ(j["protocol_version"], 1);
  EXPECT_EQ(j["request_id"].get<std::string>().size(), 32u);
  EXPECT_EQ(reg.validate(j), "");
}

TEST_F(IntentTest, CorpusCommandsAllParse) {
  std::ifstream in(std::string(VOICEOS_SOURCE_DIR) + "/datasets/commands/commands.txt");
  int n = 0;
  for (std::string line; std::getline(in, line);) {
    if (line.empty() || line[0] == '#') continue;
    auto r = reg.parse(line);
    EXPECT_EQ(r.status, ParseStatus::Ok) << line << ": " << r.detail;
    ++n;
  }
  EXPECT_GE(n, 25);
}

TEST_F(IntentTest, SynonymsAndFillers) {
  auto r = reg.parse("please make a folder named reports");
  ASSERT_EQ(r.status, ParseStatus::Ok);
  EXPECT_EQ(r.command->intent, "CREATE_DIRECTORY");
  EXPECT_EQ(r.command->arguments["name"], "reports");
  EXPECT_EQ(reg.parse("display ram usage").command->intent, "GET_MEMORY_USAGE");
}

TEST_F(IntentTest, SpokenFilenames) {
  auto r = reg.parse("create a file called my notes dot txt");
  ASSERT_EQ(r.status, ParseStatus::Ok);
  EXPECT_EQ(r.command->arguments["name"], "my-notes.txt");
}

TEST_F(IntentTest, TypedArgumentsAndAllowlist) {
  EXPECT_EQ(reg.parse("open terminal").command->arguments["app"], "terminal");
  EXPECT_EQ(reg.parse("open the browser").status, ParseStatus::InvalidArgument);  // not allowlisted
  // "stop listening" must not become STOP_APP("listening").
  EXPECT_EQ(reg.parse("stop listening").command->intent, "STOP_LISTENING");
}

TEST_F(IntentTest, Rejections) {
  EXPECT_EQ(reg.parse("format the hard drive").status, ParseStatus::Unknown);
  EXPECT_EQ(reg.parse("").status, ParseStatus::Empty);
  EXPECT_EQ(reg.parse("create a directory called x; rm -rf ~").status, ParseStatus::Rejected);
  EXPECT_EQ(reg.parse("create a directory called $(reboot)").status, ParseStatus::Rejected);
  EXPECT_EQ(reg.parse("read the file `id`").status, ParseStatus::Rejected);
  EXPECT_EQ(reg.parse(std::string(400, 'a')).status, ParseStatus::Rejected);
  // Five words exceed the slot's max_words (4): the pattern cannot complete.
  EXPECT_NE(reg.parse("create a directory called one two three four five").status, ParseStatus::Ok);
  // Punctuation is normalized away, so a hidden name cannot be produced.
  EXPECT_EQ(reg.parse("create a directory called .hidden").command->arguments["name"], "hidden");
}

TEST_F(IntentTest, AmbiguityIsDetected) {
  // "to" is both a word inside names and the separator: several splits are valid.
  auto r = reg.parse("rename the file a to b to c");
  EXPECT_EQ(r.status, ParseStatus::Ambiguous);
  EXPECT_GE(r.candidates.size(), 2u);
}

TEST_F(IntentTest, LowConfidenceRejected) {
  EXPECT_EQ(reg.parse("show memory usage", 0.2f, 0.5f).status, ParseStatus::LowConfidence);
  EXPECT_EQ(reg.parse("show memory usage", 0.9f, 0.5f).status, ParseStatus::Ok);
}

TEST(ArgValidation, Filenames) {
  EXPECT_TRUE(valid_filename("projects"));
  EXPECT_TRUE(valid_filename("notes.txt"));
  for (const char* bad : {"", ".", "..", "../etc", "a/b", ".hidden", "-rf", "a..b", "UPPER", "with space", "nul\x01"})
    EXPECT_FALSE(valid_filename(bad)) << bad;
  EXPECT_FALSE(valid_filename(std::string(65, 'a')));
  EXPECT_EQ(spoken_to_integer({"twenty", "three"}), 23);
  EXPECT_EQ(spoken_to_integer({"42"}), 42);
  EXPECT_FALSE(spoken_to_integer({"lots"}).has_value());
}

TEST_F(IntentTest, ValidatorRejectsMalformedWireMessages) {
  auto good = reg.parse("create a directory called projects").command->to_json();
  auto m = good;
  m["arguments"]["name"] = "../../etc";
  EXPECT_NE(reg.validate(m), "");
  m = good; m["arguments"]["extra"] = 1;
  EXPECT_NE(reg.validate(m), "");
  m = good; m["intent"] = "RUN_SHELL";
  EXPECT_NE(reg.validate(m), "");
  m = good; m["protocol_version"] = 2;
  EXPECT_NE(reg.validate(m), "");
  m = good; m["request_id"] = "short";
  EXPECT_NE(reg.validate(m), "");
  m = good; m["uid"] = 0;  // claimed identities are not part of the schema
  EXPECT_NE(reg.validate(m), "");
  m = good; m["source"] = "root";
  EXPECT_NE(reg.validate(m), "");
}

// ------------------------------------------------------------ policy
TEST(Policy, LevelsAndSessionRules) {
  PolicyConfig pc;
  pc.rate_limit_per_minute = 1000;
  PolicyEngine p(pc);
  auto reg = IntentRegistry::load(kCfg + "/commands.json");
  auto cmd = [&](const char* text) { auto c = *reg.parse(text).command; c.session_generation = 5; return c; };
  SessionContext ok{true, true, true, true, 5, false};
  const int64_t now = mono_ns();
  EXPECT_EQ(p.evaluate(cmd("show memory usage"), ok, now).decision, Decision::Allow);
  EXPECT_EQ(p.evaluate(cmd("create a directory called a"), ok, now).decision, Decision::Allow);
  EXPECT_EQ(p.evaluate(cmd("delete the file a"), ok, now).decision, Decision::NeedsConfirmation);
  auto conf = ok; conf.confirmed = true;
  EXPECT_EQ(p.evaluate(cmd("delete the file a"), conf, now).decision, Decision::Allow);
  // A spoken confirmation never authorizes administrative operations.
  EXPECT_EQ(p.evaluate(cmd("shut down the computer"), conf, now).decision, Decision::NeedsPrivilegedAuth);
  auto stale = ok; stale.generation = 6;
  EXPECT_EQ(p.evaluate(cmd("show memory usage"), stale, now).decision, Decision::Deny);
  auto unverified = ok; unverified.speaker_verified = false;
  EXPECT_EQ(p.evaluate(cmd("show memory usage"), unverified, now).decision, Decision::Deny);
  auto nosession = ok; nosession.logind_session_active = false;
  EXPECT_EQ(p.evaluate(cmd("show memory usage"), nosession, now).decision, Decision::Deny);
  auto wrongspk = ok; wrongspk.utterance_speaker_ok = false;
  EXPECT_EQ(p.evaluate(cmd("create a directory called a"), wrongspk, now).decision, Decision::Deny);
  // Control intents always work (the user can always stop VoiceOS).
  EXPECT_EQ(p.evaluate(cmd("stop listening"), SessionContext{}, now).decision, Decision::Allow);
}

TEST(Policy, RateLimit) {
  PolicyConfig pc;
  pc.rate_limit_per_minute = 3;
  PolicyEngine p(pc);
  auto reg = IntentRegistry::load(kCfg + "/commands.json");
  auto c = *reg.parse("show memory usage").command;
  SessionContext ok{true, true, true, true, c.session_generation, false};
  const int64_t now = mono_ns();
  for (int i = 0; i < 3; ++i) EXPECT_EQ(p.evaluate(c, ok, now).decision, Decision::Allow);
  EXPECT_EQ(p.evaluate(c, ok, now).decision, Decision::Deny);
  EXPECT_EQ(p.evaluate(c, ok, now + 61'000'000'000LL).decision, Decision::Allow);
}

// ------------------------------------------------------------ speaker math
TEST(Speaker, CosineSimilarity) {
  Embedding a = {1, 0, 0}, b = {0, 1, 0}, c = {2, 0, 0};
  EXPECT_FLOAT_EQ(cosine_similarity(a, b), 0.0f);
  EXPECT_FLOAT_EQ(cosine_similarity(a, c), 1.0f);
  EXPECT_FLOAT_EQ(cosine_similarity({1, 1}, {-1, -1}), -1.0f);
  EXPECT_FLOAT_EQ(cosine_similarity({1, 2}, {1, 2, 3}), -1.0f);  // dimension mismatch
  Embedding d = {3, 4};
  l2_normalize(d);
  EXPECT_FLOAT_EQ(d[0], 0.6f);
}

TEST(Speaker, VerifyRefusesUncalibratedThreshold) {
  SpeakerProfile p;
  p.dim = 2;
  p.centroid = {1, 0};
  p.enrollment = {{1, 0}};
  auto r = verify(p, {1, 0}, 0.0f);
  EXPECT_FALSE(r.accepted);
  EXPECT_NE(r.reason.find("not calibrated"), std::string::npos);
  EXPECT_TRUE(verify(p, {1, 0}, 0.5f).accepted);
  EXPECT_FALSE(verify(p, {0, 1}, 0.5f).accepted);
}

TEST(Speaker, QualityGate) {
  auto quiet = sine(16000, 200, 2.0);
  for (auto& v : quiet) v *= 0.0001f;
  EXPECT_FALSE(assess_quality(quiet.data(), quiet.size(), -90).ok);
  std::vector<float> clipped(32000, 1.0f);
  EXPECT_FALSE(assess_quality(clipped.data(), clipped.size(), -90).ok);
  auto good = sine(16000, 200, 2.0);
  EXPECT_TRUE(assess_quality(good.data(), good.size(), -60).ok);
  EXPECT_FALSE(assess_quality(good.data(), 8000, -60).ok);  // too short
}

// ------------------------------------------------------------ state machine
TEST(StateMachine, HappyPathAndGenerations) {
  StateMachine sm;
  EXPECT_EQ(sm.state(), State::BOOTING);
  for (Event e : {Event::Start, Event::ModelsReady, Event::AudioReady, Event::ProfileFound}) ASSERT_TRUE(sm.apply(e));
  EXPECT_EQ(sm.state(), State::VERIFYING);
  EXPECT_FALSE(sm.voice_authorized());
  const auto g0 = sm.generation();
  ASSERT_TRUE(sm.apply(Event::ChallengePassed));
  EXPECT_EQ(sm.generation(), g0 + 1);
  EXPECT_TRUE(sm.voice_authorized());
  for (Event e : {Event::FeedbackDone, Event::WakeWord, Event::Transcript, Event::CommandValid, Event::ExecutionDone,
                  Event::FeedbackDone})
    ASSERT_TRUE(sm.apply(e)) << to_string(e);
  EXPECT_EQ(sm.state(), State::LISTENING);
  EXPECT_EQ(sm.generation(), g0 + 1);
  // Losing audio de-authorizes and invalidates everything from that generation.
  ASSERT_TRUE(sm.apply(Event::AudioLost));
  EXPECT_EQ(sm.state(), State::RECOVERING);
  EXPECT_EQ(sm.generation(), g0 + 2);
  EXPECT_FALSE(sm.voice_authorized());
  // Recovery requires re-verification: RECOVERING -> WAITING_FOR_AUDIO -> ... -> VERIFYING.
  ASSERT_TRUE(sm.apply(Event::ComponentRecovered));
  EXPECT_EQ(sm.state(), State::WAITING_FOR_AUDIO);
  EXPECT_FALSE(sm.apply(Event::WakeWord));  // no shortcut to command capture
}

TEST(StateMachine, IllegalTransitionsRejected) {
  StateMachine sm;
  EXPECT_FALSE(sm.apply(Event::CommandValid));
  EXPECT_FALSE(sm.apply(Event::ChallengePassed));
  EXPECT_EQ(sm.state(), State::BOOTING);
  EXPECT_EQ(sm.rejected_transitions(), 2u);
}

TEST(StateMachine, TableIsDeterministicAndComplete) {
  // Every state has at least one way out (except SHUTTING_DOWN), and every
  // state can be shut down.
  for (size_t s = 0; s < kNumStates; ++s) {
    bool out = false, shut = false;
    for (auto& t : transition_table()) {
      if (static_cast<size_t>(t.from) != s) continue;
      out |= t.to != t.from;
      shut |= t.ev == Event::Shutdown;
    }
    if (static_cast<State>(s) != State::SHUTTING_DOWN) {
      EXPECT_TRUE(out) << to_string(static_cast<State>(s));
      EXPECT_TRUE(shut) << to_string(static_cast<State>(s));
    }
  }
  EXPECT_NO_THROW(StateMachine());  // constructor rejects duplicate (state,event) pairs
}

TEST(StateMachine, SafeModeAndMute) {
  StateMachine sm;
  ASSERT_TRUE(sm.apply(Event::SafeMode));
  EXPECT_EQ(sm.state(), State::MANUAL_MODE);
  EXPECT_FALSE(sm.apply(Event::ComponentRecovered));  // recovery cannot leave manual mode
  ASSERT_TRUE(sm.apply(Event::Unmute));
  EXPECT_EQ(sm.state(), State::WAITING_FOR_AUDIO);
}

TEST(BoundedQueue, NeverBlocksProducer) {
  BoundedQueue<int> q(2);
  EXPECT_TRUE(q.push(1));
  EXPECT_TRUE(q.push(2));
  EXPECT_FALSE(q.push(3));
  EXPECT_EQ(q.dropped(), 1u);
  EXPECT_EQ(q.pop(0).value(), 1);
  EXPECT_FALSE(BoundedQueue<int>(1).pop(10).has_value());
}

// ------------------------------------------------------------ backoff
TEST(Backoff, ScheduleFromSpecification) {
  Backoff b({0, 2000, 4000, 8000, 15000}, 30000);
  EXPECT_EQ(b.delay_ms_for_attempt(1), 0);
  EXPECT_EQ(b.delay_ms_for_attempt(2), 2000);
  EXPECT_EQ(b.delay_ms_for_attempt(3), 4000);
  EXPECT_EQ(b.delay_ms_for_attempt(4), 8000);
  EXPECT_EQ(b.delay_ms_for_attempt(5), 15000);
  EXPECT_EQ(b.delay_ms_for_attempt(6), 30000);
  EXPECT_EQ(b.delay_ms_for_attempt(100), 30000);
  EXPECT_TRUE(b.due(0));
  const int64_t due = b.fail(1'000'000'000);
  EXPECT_EQ(due, 1'000'000'000 + 2'000'000'000LL);
  EXPECT_FALSE(b.due(2'000'000'000));
}

// ------------------------------------------------------------ integrity
TEST(Integrity, Sha256KnownVectors) {
  EXPECT_EQ(sha256_bytes("", 0), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(sha256_bytes("abc", 3), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  std::string m(1000000, 'a');
  EXPECT_EQ(sha256_bytes(m.data(), m.size()), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Integrity, CorruptedOrUnknownModelRejected) {
  const auto d = fs::temp_directory_path() / ("voiceos-models-" + std::to_string(getpid()));
  fs::create_directories(d / "speaker");
  std::ofstream(d / "speaker" / "m.onnx") << "model bytes";
  const std::string sha = sha256_file((d / "speaker" / "m.onnx").string());
  std::ofstream(d / "manifest.json") << R"({"models":[{"name":"m","dest":"models/speaker/m.onnx","sha256":")" << sha << R"("}]})";
  EXPECT_TRUE(verify_models((d / "manifest.json").string(), d.string(), {(d / "speaker" / "m.onnx").string()}).ok);
  std::ofstream(d / "speaker" / "m.onnx", std::ios::app) << "tampered";
  auto r = verify_models((d / "manifest.json").string(), d.string(), {(d / "speaker" / "m.onnx").string()});
  EXPECT_FALSE(r.ok);
  std::ofstream(d / "other.onnx") << "x";
  EXPECT_FALSE(verify_models((d / "manifest.json").string(), d.string(), {(d / "other.onnx").string()}).ok);
  fs::remove_all(d);
}
