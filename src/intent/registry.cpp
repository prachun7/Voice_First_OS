#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

#include "voiceos/asr.hpp"
#include "voiceos/common.hpp"
#include "voiceos/intent.hpp"

namespace voiceos {

using nlohmann::json;

const char* to_string(ParseStatus s) {
  switch (s) {
    case ParseStatus::Ok: return "ok";
    case ParseStatus::Unknown: return "unknown_intent";
    case ParseStatus::Ambiguous: return "ambiguous";
    case ParseStatus::InvalidArgument: return "invalid_argument";
    case ParseStatus::Rejected: return "rejected";
    case ParseStatus::LowConfidence: return "low_confidence";
    case ParseStatus::Empty: return "empty";
  }
  return "?";
}

json Command::to_json() const {
  return {{"protocol_version", protocol_version}, {"request_id", request_id}, {"intent", intent},
          {"arguments", arguments}, {"source", source}, {"session_generation", session_generation}};
}

bool contains_shell_syntax(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return true;  // control characters, including newlines
    switch (c) {
      case ';': case '|': case '&': case '$': case '`': case '<': case '>': case '\\':
      case '*': case '?': case '{': case '}': case '[': case ']': case '(': case ')':
      case '"': case '~': case '#': case '!': case '=': case '%': case '^':
        return true;
      default: break;
    }
  }
  return false;
}

bool valid_filename(const std::string& s, size_t max_len) {
  if (s.empty() || s.size() > max_len) return false;
  if (s == "." || s == "..") return false;
  if (s[0] == '.' || s[0] == '-') return false;  // no hidden files, no option-like names
  if (s.find("..") != std::string::npos) return false;
  for (unsigned char c : s)
    if (!(std::islower(c) || std::isdigit(c) || c == '.' || c == '_' || c == '-')) return false;
  return true;
}

std::optional<std::string> spoken_to_filename(const std::vector<std::string>& words, int max_len) {
  // "my notes dot txt" -> "my-notes.txt"; "draft underscore two" -> "draft_two"
  std::string out;
  bool sep_next = false;
  for (const auto& w : words) {
    if (w == "dot") { out += '.'; sep_next = false; continue; }
    if (w == "underscore") { out += '_'; sep_next = false; continue; }
    if (w == "dash" || w == "hyphen") { out += '-'; sep_next = false; continue; }
    if (sep_next) out += '-';
    out += w;
    sep_next = true;
  }
  if (!valid_filename(out, static_cast<size_t>(max_len))) return std::nullopt;
  return out;
}

std::optional<long> spoken_to_integer(const std::vector<std::string>& words) {
  static const std::map<std::string, long> units = {
      {"zero", 0}, {"one", 1}, {"two", 2}, {"three", 3}, {"four", 4}, {"five", 5}, {"six", 6},
      {"seven", 7}, {"eight", 8}, {"nine", 9}, {"ten", 10}, {"eleven", 11}, {"twelve", 12},
      {"thirteen", 13}, {"fourteen", 14}, {"fifteen", 15}, {"sixteen", 16}, {"seventeen", 17},
      {"eighteen", 18}, {"nineteen", 19}, {"twenty", 20}, {"thirty", 30}, {"forty", 40},
      {"fifty", 50}, {"sixty", 60}, {"seventy", 70}, {"eighty", 80}, {"ninety", 90}};
  if (words.size() == 1 && !words[0].empty() &&
      std::all_of(words[0].begin(), words[0].end(), [](unsigned char c) { return std::isdigit(c); }) &&
      words[0].size() <= 9)
    return std::stol(words[0]);
  long total = 0, cur = 0;
  for (const auto& w : words) {
    if (auto it = units.find(w); it != units.end()) cur += it->second;
    else if (w == "hundred") cur *= 100;
    else if (w == "thousand") { total += cur * 1000; cur = 0; }
    else return std::nullopt;
  }
  return total + cur;
}

namespace {
ArgType parse_type(const std::string& t) {
  if (t == "filename") return ArgType::Filename;
  if (t == "app") return ArgType::App;
  if (t == "text") return ArgType::Text;
  if (t == "integer") return ArgType::Integer;
  throw std::runtime_error("commands.json: unknown argument type '" + t + "'");
}

// Converts captured words to a typed JSON value, or nullopt if invalid.
std::optional<json> convert(const ArgSchema& s, const std::vector<std::string>& words) {
  if (words.empty() || static_cast<int>(words.size()) > s.max_words) return std::nullopt;
  switch (s.type) {
    case ArgType::Filename: {
      auto f = spoken_to_filename(words, s.max_len);
      if (!f) return std::nullopt;
      return json(*f);
    }
    case ArgType::App: {
      std::string name;
      for (size_t i = 0; i < words.size(); ++i) name += (i ? " " : "") + words[i];
      if (std::find(s.values.begin(), s.values.end(), name) == s.values.end()) return std::nullopt;
      return json(name);
    }
    case ArgType::Text: {
      std::string t;
      for (size_t i = 0; i < words.size(); ++i) t += (i ? " " : "") + words[i];
      if (static_cast<int>(t.size()) > s.max_len) return std::nullopt;
      return json(t);
    }
    case ArgType::Integer: {
      auto v = spoken_to_integer(words);
      if (!v) return std::nullopt;
      return json(*v);
    }
  }
  return std::nullopt;
}
}  // namespace

IntentRegistry IntentRegistry::load(const std::string& path, const std::vector<std::string>& apps) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  json j;
  try {
    j = json::parse(in);
  } catch (const json::exception& e) {
    throw std::runtime_error(path + ": " + e.what());
  }
  if (j.value("version", 0) != 1) throw std::runtime_error(path + ": unsupported version");
  IntentRegistry r;
  const json synonyms = j.value("synonyms", json::object());  // keep alive while iterating
  for (auto& [k, v] : synonyms.items()) r.synonyms_[k] = v.get<std::string>();

  std::vector<std::string> app_names;
  for (const auto& a : apps) app_names.push_back(a.substr(0, a.find('=')));

  std::set<std::string> seen;
  for (auto& d : j.at("intents")) {
    IntentDef def;
    def.intent = d.at("intent").get<std::string>();
    if (!seen.insert(def.intent).second) throw std::runtime_error("duplicate intent " + def.intent);
    def.op = d.at("op").get<std::string>();
    def.level = d.at("level").get<int>();
    if (def.level < 0 || def.level > 3) throw std::runtime_error(def.intent + ": level out of range");
    def.feedback = d.value("feedback", "");
    def.confirm = d.value("confirm", "");
    if (def.level >= 2 && def.confirm.empty())
      throw std::runtime_error(def.intent + ": level >= 2 intents need a \"confirm\" prompt");
    const json args = d.value("args", json::object());
    for (auto& [name, a] : args.items()) {
      ArgSchema s;
      s.type = parse_type(a.at("type").get<std::string>());
      s.max_words = a.value("max_words", s.type == ArgType::Text ? 12 : 4);
      s.max_len = a.value("max_len", s.type == ArgType::Text ? 200 : 64);
      if (s.type == ArgType::App) s.values = a.contains("values") ? a["values"].get<std::vector<std::string>>() : app_names;
      def.args[name] = s;
    }
    for (auto& p : d.at("patterns")) def.patterns.push_back(p.get<std::string>());
    if (def.patterns.empty()) throw std::runtime_error(def.intent + ": no patterns");
    r.intents_.push_back(std::move(def));
  }
  // Compile after intents_ is final so the IntentDef pointers stay valid.
  for (const auto& def : r.intents_) {
    for (const auto& pat : def.patterns) {
      CompiledPattern cp{&def, {}};
      std::istringstream ps(pat);
      for (std::string tok; ps >> tok;) {
        Element e;
        if (tok.front() == '{') {
          if (tok.back() != '}') throw std::runtime_error(def.intent + ": bad slot " + tok);
          e.kind = Element::Slot;
          e.slot = tok.substr(1, tok.size() - 2);
          if (!def.args.count(e.slot)) throw std::runtime_error(def.intent + ": slot without schema " + e.slot);
        } else if (tok.front() == '(') {
          e.kind = Element::Alt;
          if (tok.back() == '?') { e.optional = true; tok.pop_back(); }
          if (tok.back() != ')') throw std::runtime_error(def.intent + ": bad group " + tok);
          std::string inner = tok.substr(1, tok.size() - 2);
          std::stringstream is(inner);
          for (std::string w; std::getline(is, w, '|');) e.words.push_back(w);
        } else {
          e.words = {tok};
        }
        cp.elems.push_back(std::move(e));
      }
      r.compiled_.push_back(std::move(cp));
    }
  }
  return r;
}

const IntentDef* IntentRegistry::find(const std::string& intent) const {
  for (const auto& d : intents_)
    if (d.intent == intent) return &d;
  return nullptr;
}

bool IntentRegistry::word_eq(const std::string& pw, const std::string& iw) const {
  if (pw == iw) return true;
  auto it = synonyms_.find(iw);
  return it != synonyms_.end() && it->second == pw;
}

void IntentRegistry::match(const CompiledPattern& p, size_t ei, const std::vector<std::string>& in, size_t wi,
                           std::map<std::string, std::vector<std::string>>& caps,
                           std::vector<std::map<std::string, std::vector<std::string>>>& out) const {
  if (out.size() > 16) return;  // bound work on pathological inputs
  if (ei == p.elems.size()) {
    if (wi == in.size()) out.push_back(caps);
    return;
  }
  const Element& e = p.elems[ei];
  switch (e.kind) {
    case Element::Literal:
      if (wi < in.size() && word_eq(e.words[0], in[wi])) match(p, ei + 1, in, wi + 1, caps, out);
      return;
    case Element::Alt:
      if (wi < in.size())
        for (const auto& w : e.words)
          if (word_eq(w, in[wi])) { match(p, ei + 1, in, wi + 1, caps, out); break; }
      if (e.optional) match(p, ei + 1, in, wi, caps, out);
      return;
    case Element::Slot: {
      const int maxw = p.def->args.at(e.slot).max_words;
      for (int n = 1; n <= maxw && wi + n <= in.size(); ++n) {
        caps[e.slot] = std::vector<std::string>(in.begin() + wi, in.begin() + wi + n);
        match(p, ei + 1, in, wi + n, caps, out);
      }
      caps.erase(e.slot);
      return;
    }
  }
}

ParseResult IntentRegistry::parse(const std::string& raw, float conf, float min_conf) const {
  ParseResult r;
  if (raw.size() > kMaxInputChars) {
    r.status = ParseStatus::Rejected;
    r.detail = "input too long";
    return r;
  }
  if (contains_shell_syntax(raw)) {
    r.status = ParseStatus::Rejected;
    r.detail = "input contains shell or control syntax";
    return r;
  }
  const std::string text = normalize_transcript(raw);
  auto words = split_words(text);
  // Leading politeness and fillers carry no meaning.
  static const std::set<std::string> fillers = {"please", "um", "uh", "okay", "ok", "hey", "now"};
  while (!words.empty() && fillers.count(words.front())) words.erase(words.begin());
  while (!words.empty() && (words.back() == "please" || words.back() == "now")) words.pop_back();
  if (words.empty()) {
    r.status = ParseStatus::Empty;
    r.detail = "no words";
    return r;
  }
  if (words.size() > kMaxInputWords) {
    r.status = ParseStatus::Rejected;
    r.detail = "too many words";
    return r;
  }
  if (conf >= 0 && conf < min_conf) {
    r.status = ParseStatus::LowConfidence;
    r.detail = "recognition confidence below threshold";
    return r;
  }

  struct Interp { const IntentDef* def; json args; size_t slot_words; };
  std::vector<Interp> valid;
  bool shape_matched = false;
  for (const auto& cp : compiled_) {
    std::vector<std::map<std::string, std::vector<std::string>>> matches;
    std::map<std::string, std::vector<std::string>> caps;
    match(cp, 0, words, 0, caps, matches);
    for (const auto& m : matches) {
      shape_matched = true;
      json args = json::object();
      bool ok = true;
      size_t slot_words = 0;
      for (const auto& [slot, ws] : m) {
        auto v = convert(cp.def->args.at(slot), ws);
        if (!v) { ok = false; break; }
        args[slot] = *v;
        slot_words += ws.size();
      }
      if (!ok) continue;
      bool dup = false;
      for (const auto& x : valid) dup |= (x.def == cp.def && x.args == args);
      if (!dup) valid.push_back({cp.def, args, slot_words});
    }
  }
  if (valid.empty()) {
    r.status = shape_matched ? ParseStatus::InvalidArgument : ParseStatus::Unknown;
    r.detail = shape_matched ? "argument failed validation" : "no command matches";
    return r;
  }
  // Within one intent, prefer the reading where the grammar's own words
  // explain the most input ("read the file notes" -> name "notes", not
  // "the-file-notes"). Different readings that remain are ambiguous.
  {
    std::map<const IntentDef*, size_t> best;
    for (const auto& v : valid) {
      auto it = best.find(v.def);
      if (it == best.end() || v.slot_words < it->second) best[v.def] = v.slot_words;
    }
    std::vector<Interp> kept;
    for (const auto& v : valid)
      if (v.slot_words == best[v.def]) kept.push_back(v);
    valid.swap(kept);
  }
  if (valid.size() > 1) {
    r.status = ParseStatus::Ambiguous;
    r.detail = "more than one interpretation";
    for (const auto& v : valid) r.candidates.push_back(v.def->intent + " " + v.args.dump());
    return r;
  }
  Command c;
  c.request_id = new_request_id();
  c.intent = valid[0].def->intent;
  c.op = valid[0].def->op;
  c.level = valid[0].def->level;
  c.arguments = valid[0].args;
  c.recognized_text = text;
  c.asr_confidence = conf;
  r.status = ParseStatus::Ok;
  r.command = std::move(c);
  return r;
}

std::string IntentRegistry::validate(const json& w) const {
  static const std::set<std::string> keys = {"protocol_version", "request_id", "intent", "arguments",
                                             "source", "session_generation", "confirmed"};
  if (!w.is_object()) return "not an object";
  for (auto& [k, v] : w.items()) {
    (void)v;
    if (!keys.count(k)) return "unexpected field " + k;
  }
  if (!w.contains("protocol_version") || w["protocol_version"] != 1) return "unsupported protocol_version";
  if (!w.contains("request_id") || !w["request_id"].is_string()) return "missing request_id";
  const std::string rid = w["request_id"].get<std::string>();
  if (rid.size() != 32 || !std::all_of(rid.begin(), rid.end(), [](unsigned char c) { return std::isxdigit(c); }))
    return "malformed request_id";
  if (!w.contains("intent") || !w["intent"].is_string()) return "missing intent";
  const IntentDef* d = find(w["intent"].get<std::string>());
  if (!d) return "unknown intent";
  if (!w.contains("session_generation") || !w["session_generation"].is_number_unsigned())
    return "missing session_generation";
  if (!w.contains("source") || !w["source"].is_string()) return "missing source";
  static const std::set<std::string> sources = {"voice", "text", "cli", "lab"};
  if (!sources.count(w["source"].get<std::string>())) return "invalid source";
  if (w.contains("confirmed") && !w["confirmed"].is_boolean()) return "invalid confirmed flag";
  const json& a = w.contains("arguments") ? w["arguments"] : json::object();
  if (!a.is_object()) return "arguments must be an object";
  for (auto& [k, v] : a.items())
    if (!d->args.count(k)) return "unexpected argument " + k;
  for (const auto& [name, s] : d->args) {
    if (!a.contains(name)) return "missing argument " + name;
    const json& v = a[name];
    switch (s.type) {
      case ArgType::Filename:
        if (!v.is_string() || !valid_filename(v.get<std::string>(), static_cast<size_t>(s.max_len)))
          return "invalid filename for " + name;
        break;
      case ArgType::App:
        if (!v.is_string() || std::find(s.values.begin(), s.values.end(), v.get<std::string>()) == s.values.end())
          return "application not allowlisted";
        break;
      case ArgType::Text:
        if (!v.is_string() || v.get<std::string>().size() > static_cast<size_t>(s.max_len) ||
            contains_shell_syntax(v.get<std::string>()))
          return "invalid text for " + name;
        break;
      case ArgType::Integer:
        if (!v.is_number_integer()) return "invalid integer for " + name;
        break;
    }
  }
  return {};
}

static std::string render_template(std::string s, const nlohmann::json& args) {
  for (auto& [k, v] : args.items()) {
    const std::string key = "{" + k + "}";
    const std::string val = v.is_string() ? v.get<std::string>() : v.dump();
    for (size_t p; (p = s.find(key)) != std::string::npos;) s.replace(p, key.size(), val);
  }
  return s;
}

std::string IntentRegistry::render_confirm_prompt(const Command& c) const {
  const IntentDef* d = find(c.intent);
  return d ? render_template(d->confirm, c.arguments) : std::string();
}

std::string IntentRegistry::render_feedback(const Command& c) const {
  const IntentDef* d = find(c.intent);
  if (!d) return {};
  std::string s = d->feedback;
  for (auto& [k, v] : c.arguments.items()) {
    const std::string key = "{" + k + "}";
    const std::string val = v.is_string() ? v.get<std::string>() : v.dump();
    for (size_t p; (p = s.find(key)) != std::string::npos;) s.replace(p, key.size(), val);
  }
  return s;
}

}  // namespace voiceos
