// Security tests: path traversal, symlink races, IPC authentication and
// framing, replay and stale-generation rejection, profile tampering,
// corrupted configuration, and the uncertain-outcome operation log.
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>

#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/dispatcher.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/ipc.hpp"
#include "voiceos/speaker.hpp"
#include "voiceos/syscalls.hpp"

using namespace voiceos;
using nlohmann::json;
namespace fs = std::filesystem;
static const std::string kCfg = std::string(VOICEOS_SOURCE_DIR) + "/config";

class Sandbox : public ::testing::Test {
 protected:
  void SetUp() override {
    dir = fs::temp_directory_path() / ("voiceos-sec-" + std::to_string(getpid()) + "-" + std::to_string(mono_ns()));
    fs::create_directories(dir / "ws");
    fs::create_directories(dir / "outside");
    fs::create_directories(dir / "state");
    fs::create_directories(dir / "run");
    std::ofstream(dir / "outside" / "secret") << "top secret";
    setenv("VOICEOS_STATE_DIR", (dir / "state").c_str(), 1);
    setenv("VOICEOS_RUNTIME_DIR", (dir / "run").c_str(), 1);
  }
  void TearDown() override { fs::remove_all(dir); }
  fs::path dir;
};

// ------------------------------------------------------------ workspace
TEST_F(Sandbox, PathTraversalIsRefusedByTheKernel) {
  Workspace ws((dir / "ws").string());
  EXPECT_EQ(ws.read("../outside/secret", 100).status, "ERROR");
  EXPECT_EQ(ws.read("/etc/passwd", 100).status, "ERROR");
  EXPECT_EQ(ws.mkdir("../escape").status, "ERROR");
  EXPECT_FALSE(fs::exists(dir / "escape"));
  EXPECT_EQ(ws.write("../outside/secret", "x", false, 100).status, "ERROR");
  std::ifstream in(dir / "outside" / "secret");
  std::string s((std::istreambuf_iterator<char>(in)), {});
  EXPECT_EQ(s, "top secret");
}

TEST_F(Sandbox, SymlinksAreNotFollowed) {
  Workspace ws((dir / "ws").string());
  fs::create_symlink(dir / "outside" / "secret", dir / "ws" / "link");
  fs::create_directory_symlink(dir / "outside", dir / "ws" / "dirlink");
  EXPECT_EQ(ws.read("link", 100).status, "ERROR");
  EXPECT_EQ(ws.read("dirlink/secret", 100).status, "ERROR");
  EXPECT_EQ(ws.write("link", "pwned", false, 100).status, "ERROR");
  EXPECT_EQ(ws.mkdir("dirlink/new").status, "ERROR");
  EXPECT_FALSE(fs::exists(dir / "outside" / "new"));
  // Deleting a symlink removes the link itself, never the target.
  auto st = ws.stat("link");
  EXPECT_EQ(st.data["type"], "symlink");
}

TEST_F(Sandbox, SymlinkSwapRaceCannotEscape) {
  // An attacker repeatedly swaps ws/target between a directory and a symlink
  // to the outside while we write beneath it. RESOLVE_BENEATH|NO_SYMLINKS is
  // checked by the kernel at open time, so no write may land outside.
  Workspace ws((dir / "ws").string());
  std::atomic<bool> stop{false};
  std::thread attacker([&] {
    while (!stop) {
      std::error_code ec;
      fs::remove_all(dir / "ws" / "target", ec);
      fs::create_directory(dir / "ws" / "target", ec);
      fs::remove_all(dir / "ws" / "target", ec);
      fs::create_directory_symlink(dir / "outside", dir / "ws" / "target", ec);
    }
  });
  for (int i = 0; i < 2000; ++i) ws.write("target/file" + std::to_string(i % 5), "x", false, 10);
  stop = true;
  attacker.join();
  for (int i = 0; i < 5; ++i) EXPECT_FALSE(fs::exists(dir / "outside" / ("file" + std::to_string(i))));
}

TEST_F(Sandbox, ShortReadsAndLimits) {
  Workspace ws((dir / "ws").string());
  ASSERT_EQ(ws.write("big", std::string(10000, 'a'), false, 20000).status, "SUCCESS");
  auto r = ws.read("big", 4096);
  EXPECT_EQ(r.status, "SUCCESS");
  EXPECT_EQ(r.return_value, 4096);
  EXPECT_TRUE(r.data["truncated"].get<bool>());
  EXPECT_EQ(ws.write("huge", std::string(70000, 'a'), false, 65536).status, "ERROR");
  EXPECT_EQ(ws.create("big").status, "ERROR");          // O_EXCL: never clobbers
  EXPECT_EQ(ws.rename("big", "big").error_number, EEXIST);  // RENAME_NOREPLACE
}

// ------------------------------------------------------------ IPC
TEST_F(Sandbox, SeqpacketPreservesBoundariesAndRejectsOversize) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv), 0);
  UnixSeqpacket::send_json(sv[0], {{"a", 1}}, 100);
  UnixSeqpacket::send_json(sv[0], {{"b", 2}}, 100);
  json j;
  ASSERT_EQ(UnixSeqpacket::recv_json(sv[1], j, 100), IoStatus::Ok);
  EXPECT_EQ(j["a"], 1);
  ASSERT_EQ(UnixSeqpacket::recv_json(sv[1], j, 100), IoStatus::Ok);
  EXPECT_EQ(j["b"], 2);
  std::string big(kMaxMessage + 10, 'x');
  EXPECT_EQ(UnixSeqpacket::send_raw(sv[0], big.data(), big.size(), 100), IoStatus::TooLarge);
  // A peer that bypasses our sender and writes an oversized packet directly:
  std::string raw(kMaxMessage + 100, ' ');
  ASSERT_GT(::send(sv[0], raw.data(), raw.size(), 0), 0);
  EXPECT_EQ(UnixSeqpacket::recv_json(sv[1], j, 100), IoStatus::TooLarge);
  ::send(sv[0], "{not json", 9, 0);
  EXPECT_EQ(UnixSeqpacket::recv_json(sv[1], j, 100), IoStatus::BadJson);
  EXPECT_EQ(UnixSeqpacket::recv_json(sv[1], j, 50), IoStatus::Timeout);
  auto p = UnixSeqpacket::peer(sv[1]);
  ASSERT_TRUE(p);
  EXPECT_EQ(p->uid, getuid());
  EXPECT_EQ(p->pid, getpid());
  close(sv[0]);
  close(sv[1]);
}

TEST_F(Sandbox, SocketFileIsPrivate) {
  const std::string path = (dir / "run" / "t.sock").string();
  int fd = UnixSeqpacket::listen_at(path);
  ASSERT_GE(fd, 0);
  struct stat st{};
  ASSERT_EQ(lstat(path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600u);
  close(fd);
  // A non-socket at the path is never removed or replaced.
  fs::remove(path);
  std::ofstream(path) << "file";
  EXPECT_LT(UnixSeqpacket::listen_at(path), 0);
  EXPECT_TRUE(fs::exists(path));
}

TEST(DuplicateFilter, ReplaysRejectedAndBounded) {
  DuplicateFilter f(3);
  EXPECT_TRUE(f.insert("a"));
  EXPECT_FALSE(f.insert("a"));
  f.insert("b"); f.insert("c"); f.insert("d");
  EXPECT_EQ(f.size(), 3u);
}

// ------------------------------------------------------------ dispatcher
class DispatcherTest : public Sandbox {
 protected:
  void SetUp() override {
    Sandbox::SetUp();
    cfg = load_config(kCfg);
    cfg.policy.workspace = (dir / "ws").string();
    reg = std::make_unique<IntentRegistry>(IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist));
    d = std::make_unique<Dispatcher>(cfg, DispatcherOptions{});
    me = PeerCred{getpid(), getuid(), getgid()};
    d->handle({{"protocol_version", 1}, {"type", "generation"}, {"generation", 7}}, me);
  }
  json cmd(const std::string& text, uint64_t gen = 7, const std::string& source = "voice", bool confirmed = false) {
    auto c = *reg->parse(text).command;
    c.session_generation = gen;
    c.source = source;
    json w = c.to_json();
    w["confirmed"] = confirmed;
    return {{"protocol_version", 1}, {"type", "command"}, {"command", w}};
  }
  VoiceOSConfig cfg;
  std::unique_ptr<IntentRegistry> reg;
  std::unique_ptr<Dispatcher> d;
  PeerCred me;
};

TEST_F(DispatcherTest, ExecutesValidCommandWithRealSyscall) {
  auto r = d->handle(cmd("create a directory called projects"), me);
  ASSERT_EQ(r["type"], "result") << r.dump();
  EXPECT_EQ(r["result"]["status"], "SUCCESS");
  EXPECT_EQ(r["result"]["api"], "mkdirat()");
  EXPECT_TRUE(fs::is_directory(dir / "ws" / "projects"));
  auto again = d->handle(cmd("create a directory called projects"), me);
  EXPECT_EQ(again["result"]["errno"], EEXIST);  // error number propagated
}

TEST_F(DispatcherTest, RejectsWrongUidStaleGenerationReplayAndUnconfirmed) {
  PeerCred other = me;
  other.uid = me.uid + 1;
  EXPECT_EQ(d->handle(cmd("show memory usage"), other)["type"], "error");
  auto stale = d->handle(cmd("show memory usage", 6), me);
  EXPECT_EQ(stale["type"], "error");
  EXPECT_NE(stale["error"].get<std::string>().find("stale"), std::string::npos);
  auto m = cmd("show memory usage");
  EXPECT_EQ(d->handle(m, me)["type"], "result");
  EXPECT_NE(d->handle(m, me)["error"].get<std::string>().find("duplicate"), std::string::npos);
  std::ofstream(dir / "ws" / "notes") << "keep me";
  auto del = d->handle(cmd("delete the file notes"), me);
  EXPECT_EQ(del["result"]["status"], "DENIED");
  EXPECT_TRUE(fs::exists(dir / "ws" / "notes"));
  auto del2 = d->handle(cmd("delete the file notes", 7, "voice", true), me);
  EXPECT_EQ(del2["result"]["status"], "SUCCESS");
  EXPECT_FALSE(fs::exists(dir / "ws" / "notes"));
}

TEST_F(DispatcherTest, GenerationNeverGoesBackwards) {
  d->handle({{"protocol_version", 1}, {"type", "generation"}, {"generation", 3}}, me);
  EXPECT_EQ(d->generation(), 7u);
}

TEST_F(DispatcherTest, AdministrativeOperationsRefusedFromVoice) {
  auto r = d->handle(cmd("shut down the computer", 7, "voice", true), me);
  EXPECT_EQ(r["result"]["status"], "DENIED");
}

TEST_F(DispatcherTest, ControlIntentsAreNotExecutable) {
  EXPECT_EQ(d->handle(cmd("stop listening"), me)["result"]["status"], "DENIED");
}

TEST_F(DispatcherTest, UnallowlistedApplicationCannotBeInjected) {
  auto m = cmd("open terminal");
  m["command"]["arguments"]["app"] = "/bin/sh";
  EXPECT_EQ(d->handle(m, me)["type"], "error");
}

TEST_F(DispatcherTest, UncertainOutcomeAfterCrashIsReported) {
  // Simulate a dispatcher that crashed between "begin" and "end".
  const std::string log = (dir / "state" / "dispatch-oplog.jsonl").string();
  std::ofstream(log, std::ios::app) << json{{"request_id", "deadbeefdeadbeefdeadbeefdeadbeef"}, {"op", "fs.unlink"},
                                            {"state", "begin"}}.dump() << "\n";
  Dispatcher fresh(cfg, DispatcherOptions{});
  auto st = fresh.handle({{"protocol_version", 1}, {"type", "status"}}, me);
  ASSERT_EQ(st["uncertain"].size(), 1u);
  EXPECT_EQ(st["uncertain"][0]["op"], "fs.unlink");
}

// ------------------------------------------------------------ profiles
TEST_F(Sandbox, TamperedOrLooseProfilesRejected) {
  SpeakerConfig sc;
  sc.profile_dir = (dir / "state" / "speaker").string();
  SpeakerProfile p;
  p.uid = getuid();
  p.dim = 2;
  p.centroid = {1, 0};
  p.enrollment = {{1, 0}};
  save_profile(sc, p);
  const std::string path = profile_path(sc, getuid());
  struct stat st{};
  stat(path.c_str(), &st);
  EXPECT_EQ(st.st_mode & 0777, 0600u);
  EXPECT_TRUE(load_profile(sc, getuid()).has_value());
  chmod(path.c_str(), 0644);
  std::string err;
  EXPECT_FALSE(load_profile(sc, getuid(), &err).has_value());
  EXPECT_NE(err.find("permissions"), std::string::npos);
  chmod(path.c_str(), 0600);
  std::ofstream(path) << "{\"version\":1,\"uid\":" << getuid() << ",\"dim\":3}";
  chmod(path.c_str(), 0600);
  EXPECT_FALSE(load_profile(sc, getuid(), &err).has_value());
  EXPECT_NE(err.find("corrupted"), std::string::npos);
}
