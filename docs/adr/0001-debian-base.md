# ADR 0001 — Debian 13 with the stock kernel

**Status:** accepted. **Context:** need a bootable, reproducible, maintainable base with desktop-class audio, glibc-compatible ML runtimes and an RT kernel to compare against. **Decision:** Debian 13 trixie minimal + `linux-image-amd64`, with `linux-image-rt-amd64` installed side by side, ISO via live-build. **Consequences:** no custom kernel work; RT comparison possible without patches; image is larger than Buildroot/Yocto. See `docs/distribution-selection.md`.
