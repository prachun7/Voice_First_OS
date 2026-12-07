# ADR 0004 — Deterministic intent grammar, no shell

**Status:** accepted. **Decision:** intents come from `config/commands.json` (patterns with literals, alternations, optional words and typed slots). Recognized text can only select an intent and fill typed arguments that are validated twice (in `voiced` and in `voice-dispatch`). No `system()/popen()/exec` of recognized text anywhere. An LLM may later propose structured intents but must pass the same validator and policy. **Consequence:** unrecognized phrasings are rejected rather than guessed; coverage grows by editing the registry.
