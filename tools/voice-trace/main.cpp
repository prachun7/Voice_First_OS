// voice-trace: links recognized speech to the system calls the kernel actually
// observed, using strace in controlled experimental mode.
//
//   voice-trace lab      (--wav FILE | --text "test directory creation") --config DIR [--out FILE.jsonl]
//   voice-trace dispatch (--wav FILE | --text "create a directory called projects") --config DIR [--confirm]
//   voice-trace parse    --strace FILE --request-id ID [--marker VOICEOS-LAB]
//   voice-trace overhead --test NAME [--runs N]
//
// Requested API (what VoiceOS called) and observed syscalls (what strace saw)
// are reported separately: e.g. clock_gettime() is normally served by the vDSO
// and produces no kernel entry, and that is reported as such.
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <thread>

#include "voiceos/asr.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/ipc.hpp"

using namespace voiceos;
using nlohmann::json;
namespace fs = std::filesystem;
extern char** environ;

namespace {

struct SyscallRec {
  long tid = 0;
  double ts = 0;
  std::string name, args, ret_raw;
  long ret = 0;
  std::string err;
  double dur_s = 0;
};

// Parses `strace -f -ttt -T -s 256` output. Handles <unfinished ...> / resumed pairs.
std::vector<SyscallRec> parse_strace(const std::string& path) {
  std::ifstream in(path);
  std::vector<SyscallRec> out;
  std::map<long, std::pair<double, std::string>> unfinished;  // tid -> (ts, "name(args")
  static const std::regex line_re(R"(^(\d+)\s+(\d+\.\d+)\s+(.*)$)");
  static const std::regex done_re(R"(^([a-z0-9_]+)\((.*)\)\s+=\s+(-?\d+|\?|0x[0-9a-f]+)(?:\s+([A-Z0-9_]+)\s*(\([^)]*\))?)?.*?<(\d+\.\d+)>$)");
  static const std::regex resumed_re(R"(^<\.\.\. ([a-z0-9_]+) resumed>(.*)$)");
  for (std::string line; std::getline(in, line);) {
    std::smatch m;
    if (!std::regex_match(line, m, line_re)) continue;
    const long tid = std::stol(m[1]);
    const double ts = std::stod(m[2]);
    std::string rest = m[3];
    if (rest.rfind("---", 0) == 0 || rest.rfind("+++", 0) == 0) continue;  // signals / exits
    const auto uf = rest.find(" <unfinished ...>");
    if (uf != std::string::npos) {
      unfinished[tid] = {ts, rest.substr(0, uf)};
      continue;
    }
    std::smatch r;
    if (std::regex_match(rest, r, resumed_re)) {
      auto it = unfinished.find(tid);
      if (it == unfinished.end()) continue;
      rest = it->second.second + r[2].str();
      unfinished.erase(it);
    }
    std::smatch d;
    if (!std::regex_match(rest, d, done_re)) continue;
    SyscallRec s;
    s.tid = tid;
    s.ts = ts;
    s.name = d[1];
    s.args = d[2];
    s.ret_raw = d[3];
    s.ret = (s.ret_raw == "?" ) ? 0 : std::stol(s.ret_raw, nullptr, 0);
    s.err = d[4];
    s.dur_s = std::stod(d[6]);
    out.push_back(std::move(s));
  }
  return out;
}

// Returns the calls strictly between the BEGIN and END markers of `rid` on the
// marker's thread and any thread/child created inside the window.
std::vector<SyscallRec> window(const std::vector<SyscallRec>& all, const std::string& prefix, const std::string& rid,
                               long* marker_tid) {
  std::vector<SyscallRec> w;
  long tid = -1;
  bool in = false;
  for (const auto& s : all) {
    const bool is_marker = s.name == "write" && s.args.find(prefix + " ") != std::string::npos &&
                           s.args.find(rid) != std::string::npos;
    if (is_marker && s.args.find(prefix + " BEGIN") != std::string::npos) { in = true; tid = s.tid; continue; }
    if (is_marker && s.args.find(prefix + " END") != std::string::npos) break;
    if (in) w.push_back(s);
  }
  if (marker_tid) *marker_tid = tid;
  return w;
}

int spawn_wait(std::vector<std::string> args, const std::string& stdout_file, int timeout_s = 60) {
  std::vector<char*> argv;
  for (auto& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  if (!stdout_file.empty()) posix_spawn_file_actions_addopen(&fa, 1, stdout_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  pid_t pid;
  int rc = posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  if (rc != 0) return -rc;
  int st = 0;
  const int64_t deadline = mono_ns() + static_cast<int64_t>(timeout_s) * 1'000'000'000;
  for (;;) {
    pid_t w = waitpid(pid, &st, WNOHANG);
    if (w == pid) break;
    if (mono_ns() > deadline) { kill(pid, SIGKILL); waitpid(pid, &st, 0); return -ETIMEDOUT; }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

std::string self_dir() {
  char buf[4096];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  return n > 0 ? fs::path(std::string(buf, static_cast<size_t>(n))).parent_path().string() : ".";
}
std::string find_tool(const std::string& name) {
  for (const auto& d : {self_dir(), self_dir() + "/../voice-lab", self_dir() + "/../../src/dispatcher",
                        self_dir() + "/../../src/dispatcher", std::string("/usr/bin")})
    if (fs::exists(d + "/" + name)) return fs::weakly_canonical(d + "/" + name).string();
  return name;
}

std::string recognize(const VoiceOSConfig& cfg, const std::string& wav, double* asr_ms) {
  auto asr = make_recognizer(cfg.asr.engine, cfg.asr, cfg.config_dir + "/keywords/fallback-commands.txt");
  if (!asr || !asr->init()) throw std::runtime_error("ASR init failed");
  auto samples = read_wav_16k_mono(wav);
  const int64_t t0 = mono_ns();
  std::string text;
  for (size_t i = 0; i < samples.size(); i += 320) {
    asr->accept(samples.data() + i, std::min<size_t>(320, samples.size() - i));
    asr->decode();
    if (asr->endpoint()) {
      auto r = asr->take_endpoint();
      if (!r.text.empty()) text += (text.empty() ? "" : " ") + r.text;
    }
  }
  auto r = asr->finalize();
  if (!r.text.empty()) text += (text.empty() ? "" : " ") + r.text;
  if (asr_ms) *asr_ms = ns_to_ms(mono_ns() - t0);
  return text;
}

json records_json(const std::vector<SyscallRec>& w, const std::string& rid, const std::string& text,
                  const std::string& intent, long pid, const std::string& api) {
  json arr = json::array();
  for (const auto& s : w)
    arr.push_back({{"request_id", rid}, {"recognized_text", text}, {"intent", intent}, {"process_id", pid},
                   {"thread_id", s.tid}, {"api_name", api}, {"syscall_name", s.name}, {"timestamp", s.ts},
                   {"duration", s.dur_s}, {"return_value", s.ret}, {"errno", s.err}});
  return arr;
}

void print_report(const json& j) {
  std::printf("REQUEST   : %s\n", j["request_id"].get<std::string>().c_str());
  std::printf("ASR       : %s\n", j["recognized_text"].get<std::string>().c_str());
  std::printf("INTENT    : %s\n", j["intent"].get<std::string>().c_str());
  std::printf("POLICY    : %s\n", j.value("policy", "ALLOWED").c_str());
  std::printf("API       : %s\n", j["api"].get<std::string>().c_str());
  std::printf("RESULT    : %s (return %ld)\n", j["status"].get<std::string>().c_str(), j.value("return_value", -1L));
  std::printf("IN-PROCESS: %.1f us (measured inside the process during the traced run, so it includes strace overhead)\n",
              j.value("duration_us", 0.0));
  std::printf("OBSERVED  : %zu system calls between markers\n", j["syscalls"].size());
  for (const auto& s : j["syscalls"])
    std::printf("   %-8ld %.6f %-16s = %-6ld %-8s <%.6f s>\n", s["thread_id"].get<long>(), s["timestamp"].get<double>(),
                s["syscall_name"].get<std::string>().c_str(), s["return_value"].get<long>(),
                s["errno"].get<std::string>().c_str(), s["duration"].get<double>());
  std::printf("KERNEL    : %s\n", j["kernel_transition"].get<std::string>().c_str());
}

int cmd_lab(const VoiceOSConfig& cfg, const std::string& wav, std::string text, const std::string& out_path) {
  double asr_ms = 0;
  if (!wav.empty()) text = recognize(cfg, wav, &asr_ms);
  auto reg = IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist);
  ParseResult pr = reg.parse(text);
  if (pr.status != ParseStatus::Ok) {
    std::fprintf(stderr, "recognized '%s': %s\n", text.c_str(), to_string(pr.status));
    return 3;
  }
  const Command& c = *pr.command;
  if (c.op.rfind("lab.", 0) != 0) {
    std::fprintf(stderr, "'%s' is %s, not a lab experiment (use `voice-trace dispatch`)\n", text.c_str(), c.intent.c_str());
    return 3;
  }
  const std::string test = c.op.substr(4);
  const std::string tmp = fs::temp_directory_path() / ("voice-trace-" + c.request_id);
  fs::create_directories(tmp);
  const std::string strace_out = tmp + "/trace.strace", lab_out = tmp + "/lab.json";
  const std::string ws = tmp + "/workspace";
  fs::create_directories(ws);
  int rc = spawn_wait({"/usr/bin/strace", "-f", "-ttt", "-T", "-s", "256", "-o", strace_out, "--", find_tool("voice-lab"),
                       "--test", test, "--request-id", c.request_id, "--workspace", ws, "--json"}, lab_out);
  if (rc < 0) { std::fprintf(stderr, "cannot run strace: %s\n", std::strerror(-rc)); return 1; }
  std::ifstream lf(lab_out);
  json lab = json::parse(lf, nullptr, false);
  if (lab.is_discarded()) { std::fprintf(stderr, "voice-lab produced no JSON\n"); return 1; }
  long mtid = -1;
  auto w = window(parse_strace(strace_out), "VOICEOS-LAB", c.request_id, &mtid);
  json report = {{"request_id", c.request_id}, {"recognized_text", text}, {"intent", c.intent},
                 {"api", lab.value("api", "")}, {"status", lab.value("status", "ERROR")},
                 {"return_value", lab.value("return_value", -1L)}, {"duration_us", lab.value("duration_us", 0.0)},
                 {"expected_syscalls", lab.value("expected_syscalls", json::array())}, {"asr_ms", asr_ms},
                 {"lab", lab}, {"strace_file", strace_out}};
  report["syscalls"] = records_json(w, c.request_id, text, c.intent, lab.value("pid", 0L), lab.value("api", ""));
  // Kernel transition is claimed only when an expected syscall is observed.
  std::vector<std::string> seen;
  for (auto& s : w) seen.push_back(s.name);
  json confirmed = json::array();
  for (auto& e : report["expected_syscalls"]) {
    std::stringstream alts(e.get<std::string>());
    for (std::string a; std::getline(alts, a, '|');)
      if (std::find(seen.begin(), seen.end(), a) != seen.end()) { confirmed.push_back(a); break; }
  }
  report["confirmed_syscalls"] = confirmed;
  if (report["expected_syscalls"].empty())
    report["kernel_transition"] = w.empty() ? "none observed (expected: served in user space, e.g. vDSO)"
                                            : "unexpected kernel activity observed";
  else
    report["kernel_transition"] = confirmed.size() == report["expected_syscalls"].size()
                                      ? "confirmed by strace"
                                      : "NOT confirmed: expected syscalls missing from the trace";
  print_report(report);
  if (!out_path.empty()) {
    std::ofstream o(out_path, std::ios::app);
    for (auto& s : report["syscalls"]) o << s.dump() << "\n";
    std::ofstream(out_path + ".report.json") << report.dump(2);
  }
  return report["kernel_transition"].get<std::string>().rfind("NOT", 0) == 0 ? 4 : 0;
}

int cmd_dispatch(const VoiceOSConfig& cfg, const std::string& cfgdir, const std::string& wav, std::string text, bool confirm,
                 const std::string& out_path) {
  double asr_ms = 0;
  if (!wav.empty()) text = recognize(cfg, wav, &asr_ms);
  auto reg = IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist);
  ParseResult pr = reg.parse(text);
  if (pr.status != ParseStatus::Ok) {
    std::fprintf(stderr, "recognized '%s': %s (%s)\n", text.c_str(), to_string(pr.status), pr.detail.c_str());
    return 3;
  }
  Command c = *pr.command;
  c.source = "text";  // manual experimental tool run by the logged-in user
  const std::string tmp = fs::temp_directory_path() / ("voice-trace-" + c.request_id);
  fs::create_directories(tmp);
  const std::string sock = tmp + "/dispatch.sock", strace_out = tmp + "/trace.strace";
  std::vector<std::string> args = {"/usr/bin/strace", "-f", "-ttt", "-T", "-s", "256", "-o", strace_out, "--",
                                   find_tool("voice-dispatch"), "--config", cfgdir, "--socket", sock, "--trace-markers"};
  std::vector<char*> argv;
  for (auto& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);
  pid_t pid;
  if (posix_spawn(&pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0) return 1;
  int fd = -1;
  for (int i = 0; i < 200 && fd < 0; ++i) {
    fd = UnixSeqpacket::connect_to(sock, 100);
    if (fd < 0) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  if (fd < 0) { kill(pid, SIGTERM); waitpid(pid, nullptr, 0); std::fprintf(stderr, "dispatcher did not start\n"); return 1; }
  json wire = c.to_json();
  wire["confirmed"] = confirm;
  json resp, pong;
  UnixSeqpacket::send_json(fd, {{"protocol_version", 1}, {"type", "ping"}}, 2000);
  UnixSeqpacket::recv_json(fd, pong, 5000);
  const pid_t dpid = pong.value("pid", 0);  // the traced dispatcher (strace's child)
  UnixSeqpacket::send_json(fd, {{"protocol_version", 1}, {"type", "command"}, {"command", wire}}, 2000);
  UnixSeqpacket::recv_json(fd, resp, 15000);
  ::close(fd);
  // Stop the tracee itself; strace exits when its last tracee exits.
  if (dpid > 0) kill(dpid, SIGTERM);
  int st = 0;
  for (int i = 0; i < 400 && waitpid(pid, &st, WNOHANG) == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  if (waitpid(pid, &st, WNOHANG) == 0) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
  json r = resp.value("result", json::object());
  long mtid = -1;
  auto w = window(parse_strace(strace_out), "VOICEOS-DISPATCH", c.request_id, &mtid);
  json report = {{"request_id", c.request_id}, {"recognized_text", text}, {"intent", c.intent},
                 {"api", r.value("api", "")}, {"status", r.value("status", resp.value("error", "ERROR"))},
                 {"return_value", r.value("return_value", -1L)}, {"duration_us", r.value("duration_us", 0.0)},
                 {"asr_ms", asr_ms}, {"result", r}, {"strace_file", strace_out}};
  report["syscalls"] = records_json(w, c.request_id, text, c.intent, pid, r.value("api", ""));
  std::string api = r.value("api", "");
  std::string first = api.substr(0, api.find('('));
  bool seen = false;
  for (auto& s : w) seen |= (s.name == first) || (first == "openat2" && s.name == "openat2") ||
                            (first == "newfstatat" && (s.name == "newfstatat" || s.name == "fstatat64"));
  report["kernel_transition"] = seen ? "confirmed by strace (" + first + " observed)"
                                     : (w.empty() ? "NOT confirmed: no syscalls in window" : "NOT confirmed: " + first + " not observed");
  print_report(report);
  if (!out_path.empty()) std::ofstream(out_path) << report.dump(2);
  return seen ? 0 : 4;
}

int cmd_overhead(const std::string& test, int runs) {
  const std::string tmp = fs::temp_directory_path() / "voice-trace-overhead";
  fs::create_directories(tmp + "/ws");
  std::vector<double> plain_wall, traced_wall, plain_in, traced_in;
  for (int i = 0; i < runs; ++i) {
    for (int traced = 0; traced < 2; ++traced) {
      std::vector<std::string> a;
      if (traced) a = {"/usr/bin/strace", "-f", "-o", tmp + "/t.strace", "--"};
      for (auto& x : {find_tool("voice-lab"), std::string("--test"), test, std::string("--workspace"), tmp + "/ws"}) a.push_back(x);
      const int64_t t0 = mono_ns();
      spawn_wait(a, tmp + "/out.json");
      const double wall = ns_to_ms(mono_ns() - t0);
      std::ifstream f(tmp + "/out.json");
      json j = json::parse(f, nullptr, false);
      const double in = j.is_discarded() ? -1 : j.value("duration_us", -1.0);
      (traced ? traced_wall : plain_wall).push_back(wall);
      (traced ? traced_in : plain_in).push_back(in);
    }
  }
  auto med = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
  json r = {{"test", test}, {"runs", runs},
            {"untraced", {{"process_wall_ms_median", med(plain_wall)}, {"operation_us_median", med(plain_in)}}},
            {"traced", {{"process_wall_ms_median", med(traced_wall)}, {"operation_us_median", med(traced_in)}}}};
  r["operation_overhead_factor"] = med(plain_in) > 0 ? med(traced_in) / med(plain_in) : 0;
  std::printf("%s\n", r.dump(2).c_str());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: voice-trace lab|dispatch|parse|overhead ...\n");
    return 2;
  }
  const std::string mode = argv[1];
  std::string cfgdir = "/etc/voiceos", wav, text, strace_file, rid, out, test = "getpid", marker = "VOICEOS-LAB";
  bool confirm = false;
  int runs = 30;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] { if (i + 1 >= argc) std::exit(2); return std::string(argv[++i]); };
    if (a == "--config") cfgdir = next();
    else if (a == "--wav") wav = next();
    else if (a == "--text") text = next();
    else if (a == "--strace") strace_file = next();
    else if (a == "--request-id") rid = next();
    else if (a == "--marker") marker = next();
    else if (a == "--out") out = next();
    else if (a == "--test") test = next();
    else if (a == "--runs") runs = std::stoi(next());
    else if (a == "--confirm") confirm = true;
    else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
  }
  try {
    if (mode == "overhead") return cmd_overhead(test, runs);
    if (mode == "parse") {
      auto w = window(parse_strace(strace_file), marker, rid, nullptr);
      for (auto& s : w)
        std::printf("%s\n", json{{"request_id", rid}, {"thread_id", s.tid}, {"syscall_name", s.name}, {"timestamp", s.ts},
                                 {"duration", s.dur_s}, {"return_value", s.ret}, {"errno", s.err}}.dump().c_str());
      return 0;
    }
    VoiceOSConfig cfg = load_config(cfgdir);
    set_log_level("warning");
    if (mode == "lab") return cmd_lab(cfg, wav, text, out);
    if (mode == "dispatch") return cmd_dispatch(cfg, cfgdir, wav, text, confirm, out);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "voice-trace: %s\n", e.what());
    return 1;
  }
  std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
  return 2;
}
