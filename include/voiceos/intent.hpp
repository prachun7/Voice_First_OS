// Deterministic intent recognition: a registry of commands loaded from
// config/commands.json, matched with a small phrase grammar.
//
// Pattern grammar (one pattern = sequence of elements separated by spaces):
//   word            literal word (synonyms from the registry also match)
//   (a|b|c)         alternation of single words
//   (a|b)?          optional alternation
//   {slot}          typed argument; captures 1..max_words words
//
// Recognized speech is never passed to a shell; the only output of this module
// is a typed, schema-validated Command.
#pragma once

#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace voiceos {

enum class ArgType { Filename, App, Text, Integer };

struct ArgSchema {
  ArgType type = ArgType::Filename;
  int max_words = 4;
  int max_len = 64;
  std::vector<std::string> values;  // for App: allowed names
};

struct IntentDef {
  std::string intent;   // e.g. CREATE_DIRECTORY
  std::string op;       // dispatcher operation, e.g. fs.mkdir; "control.*" handled by daemon
  int level = 0;        // 0..3, see docs/security.md
  std::map<std::string, ArgSchema> args;
  std::vector<std::string> patterns;
  std::string feedback;  // template with {arg} placeholders
  std::string confirm;   // level >= 2: what will happen, e.g. "delete the file {name}"
};

struct Command {
  int protocol_version = 1;
  std::string request_id;
  std::string intent;
  std::string op;
  int level = 0;
  nlohmann::json arguments = nlohmann::json::object();
  std::string source = "voice";  // voice | text | cli | lab
  uint64_t session_generation = 0;
  std::string recognized_text;   // kept in memory only; not logged by default
  float asr_confidence = -1.0f;
  nlohmann::json to_json() const;  // wire format (without recognized_text)
};

enum class ParseStatus {
  Ok,
  Unknown,          // nothing matched
  Ambiguous,        // more than one distinct interpretation
  InvalidArgument,  // matched shape but argument failed validation
  Rejected,         // oversized input, shell syntax, control characters
  LowConfidence,
  Empty,
};
const char* to_string(ParseStatus s);

struct ParseResult {
  ParseStatus status = ParseStatus::Unknown;
  std::optional<Command> command;
  std::string detail;                     // human-readable reason
  std::vector<std::string> candidates;    // for Ambiguous
};

class IntentRegistry {
 public:
  // Throws std::runtime_error on schema errors in the file.
  static IntentRegistry load(const std::string& path,
                             const std::vector<std::string>& app_allowlist = {});
  ParseResult parse(const std::string& text, float asr_confidence = -1.0f, float min_confidence = 0.0f) const;
  const IntentDef* find(const std::string& intent) const;
  const std::vector<IntentDef>& intents() const { return intents_; }
  // Validates a command received over IPC against the registry schema.
  // Returns empty string when valid, otherwise the reason.
  std::string validate(const nlohmann::json& wire) const;
  std::string render_feedback(const Command& c) const;
  std::string render_confirm_prompt(const Command& c) const;

  static constexpr size_t kMaxInputChars = 256;
  static constexpr size_t kMaxInputWords = 32;

 private:
  struct Element {
    enum Kind { Literal, Alt, Slot } kind = Literal;
    std::vector<std::string> words;  // Literal: 1 word; Alt: options
    bool optional = false;
    std::string slot;
  };
  struct CompiledPattern {
    const IntentDef* def;
    std::vector<Element> elems;
  };
  void match(const CompiledPattern& p, size_t ei, const std::vector<std::string>& in, size_t wi,
             std::map<std::string, std::vector<std::string>>& caps,
             std::vector<std::map<std::string, std::vector<std::string>>>& out) const;
  bool word_eq(const std::string& pattern_word, const std::string& input_word) const;

  std::vector<IntentDef> intents_;
  std::vector<CompiledPattern> compiled_;
  std::map<std::string, std::string> synonyms_;  // spoken word -> canonical
};

// Argument conversion and validation helpers (exposed for tests).
std::optional<std::string> spoken_to_filename(const std::vector<std::string>& words, int max_len);
bool valid_filename(const std::string& s, size_t max_len = 64);
bool contains_shell_syntax(const std::string& s);
std::optional<long> spoken_to_integer(const std::vector<std::string>& words);

}  // namespace voiceos
