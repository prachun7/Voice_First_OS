# Distribution

* `live-build/` — Debian live-build configuration for the VoiceOS ISO (Debian 13 "trixie", amd64, UEFI + BIOS).
* `debian/` — maintainer scripts used by the CPack-generated `voiceos` package.
* `includes.chroot/` — files shared by the packages and the image (polkit action).

Build: `make package && make iso` (see `docs/installation.md`). Requires network access to a Debian mirror and root (live-build uses debootstrap and chroot).
