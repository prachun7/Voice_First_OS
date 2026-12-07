# Distribution selection

**Decision: Debian 13 "trixie" (minimal), stock Debian kernel, Debian live-build for the ISO.** This is the specification's default; the comparison below found no documented evidence of a substantially better alternative for this project. It is a reasoned selection from documentation, **not** the winner of an executed comparative benchmark: no image of the alternatives was built.

## Facts checked (December 2026)

* Debian 13.8 is the current trixie point release (21 November 2026); 13.0 was released on 9 August 2025. Trixie has full Debian support until 9 August 2028 and LTS until 30 June 2030. (https://www.debian.org/releases/trixie/)
* The trixie point releases ship Linux 6.12 LTS (13.8: kernel ABI `6.12.117+deb13`). (https://www.debian.org/News/2026/20261121)
* Trixie provides a signed PREEMPT_RT kernel (`linux-image-rt-amd64` → `linux-image-6.12.*+deb13-rt-amd64`), and trixie-backports carries newer RT builds. (https://packages.debian.org/trixie/linux-image-rt-amd64)
* PREEMPT_RT was merged into mainline in Linux 6.12 (x86-64, ARM64, RISC-V), so the Debian RT flavour is built from mainline code rather than an out-of-tree patch set. (https://kernelnewbies.org/Linux_6.12)

Facts about the other platforms below come from their project documentation and are stable characteristics, not version-specific measurements.

## Comparison

| Criterion | Debian 13 | Ubuntu 24.04 | Arch | Fedora | Buildroot | Yocto |
|---|---|---|---|---|---|---|
| Minimal footprint | good (debootstrap minbase) | fair (more defaults) | good | fair | excellent | excellent |
| Kernel configurability | stock + RT flavour; custom via `make deb-pkg` | stock + Ubuntu Pro RT kernel | stock, AUR RT | stock, RT via extra repos | full | full |
| Real-time scheduling | `linux-image-rt-amd64` in main | real-time kernel via Ubuntu Pro | community packages | not in the main repos | build option | build option |
| Audio drivers | full upstream ALSA, PipeWire default | same | same | same | must select | must select |
| ML inference (glibc, prebuilt ONNX Runtime/sherpa-onnx wheels and libs) | works (glibc) | works | works | works | needs toolchain work; musl/uClibc builds of ONNX Runtime are not provided | layers needed |
| Boot customization | GRUB / live-build hooks | same | manual | dracut-based | full | full |
| Service supervision | systemd | systemd | systemd | systemd | BusyBox init or systemd | sysvinit or systemd |
| Hardware compatibility (laptop target) | very good (non-free-firmware component) | very good | very good | very good | per-board | per-machine |
| Reproducible builds | strong reproducibility effort; live-build is scriptable | partial | partial | partial | strong | strong |
| Bootable ISO generation | **live-build** (official) | livecd-rootfs / cubic | archiso | livemedia-creator / kiwi | image only (no installer) | wic images |
| Security updates | DSA + point releases, LTS to 2030 | 5 years standard | rolling | ~13 months per release | you maintain it | you maintain it |
| Long-term maintainability | 5-year life cycle, stable ABI | 5 years (10 with Pro) | rolling breakage risk | short cycles | high effort | high effort |

## Reasoning

* **Buildroot / Yocto** give the smallest images and total kernel control, but VoiceOS needs prebuilt ONNX Runtime/sherpa-onnx binaries (glibc), full desktop-class audio and firmware support for laptops, and ordinary package management for recovery. Rebuilding that stack for a custom image would dominate the project without benefiting the research questions.
* **Arch** is minimal and current, but rolling updates make reproducible measurements and a stable research baseline harder.
* **Fedora** is close to upstream, but its roughly 13-month release life cycle and lack of an RT kernel in the main repositories fit this project worse than Debian.
* **Ubuntu 24.04** is the development host and is nearly equivalent. Debian wins on its first-party live-build tooling, the RT kernel being available in `main` without a subscription, and a minimal default install.
* **Debian 13** combines the lowest-risk path to a bootable, reproducible image with a stock RT kernel to compare against, and five years of security support.

## Kernel policy

The distribution kernel is retained (`linux-image-amd64`). The image also installs `linux-image-rt-amd64` side by side, but keeps the stock kernel as the default GRUB entry, as required for the PREEMPT_RT comparison in `docs/performance.md`. No custom kernel, kernel module or custom system call is introduced; nothing in the current architecture needs one. The custom boot parameter `voiceos.safe_mode=1` is parsed in user space (`/proc/cmdline` and the systemd `ConditionKernelCommandLine=`), not by the kernel.

## Development-host notes

The development container used for this repository is Ubuntu 24.04.5 on a Firecracker VM: Linux 6.18 with `CONFIG_PREEMPT_DYNAMIC=y` and the default preemption model `CONFIG_PREEMPT_NONE=y`, `CONFIG_HZ=250`, 2 vCPUs, 7.8 GiB RAM, no sound device and no KVM. Debian mirrors are not reachable from it, so the ISO could not be built there (see `PROJECT_STATUS.md`).
