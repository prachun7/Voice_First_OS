# Boot menu

`scripts/build-iso.sh` copies live-build's default `grub-pc` and `isolinux`
templates (from `/usr/share/live/build/bootloaders`) into this directory and
appends a **VoiceOS (safe mode)** entry with `voiceos.safe_mode=1` to each, so
the ISO offers it for both UEFI (GRUB) and legacy BIOS (syslinux). The
templates are copied at build time rather than vendored so they always match
the installed live-build version.
