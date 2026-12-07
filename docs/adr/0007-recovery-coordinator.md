# ADR 0007 — Separate recovery coordinator with bounded backoff

**Status:** accepted. **Context:** systemd `StartLimitBurst` stops restarting a crash-looping unit. **Decision:** `voice-recovery` polls unit state over sd-bus, calls `ResetFailedUnit` + `StartUnit` with the bounded schedule (0, 2, 4, 8, 15, then 30 s), and restarts units that are active but whose pipeline reports no progress. It honours mute and safe mode. A process backend supervises children directly where no user manager exists (tests, containers).
