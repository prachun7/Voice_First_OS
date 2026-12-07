# ADR 0005 — Kernel-enforced workspace confinement

**Status:** accepted. **Decision:** every file operation is relative to an `O_PATH` fd of `~/VoiceOSWorkspace` and resolved by `openat2(RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS)`; the last component is handled with `*at()` on the resolved parent. **Why:** path checks in user space are racy; the kernel check is atomic with the open. Verified by a symlink-swap race test. **Fallback:** kernels without openat2 (< 5.6) accept single-component names only.
