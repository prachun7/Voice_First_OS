#!/usr/bin/env bash
# Records the hardware/software context of a benchmark run as JSON.
python3 -I - <<'PY'
import json, os, platform, subprocess
def sh(c):
    try: return subprocess.run(c, shell=False, capture_output=True, text=True, timeout=5).stdout.strip()
    except Exception: return ""
cpu = ""
for line in open("/proc/cpuinfo"):
    if line.startswith("model name"): cpu = line.split(":", 1)[1].strip(); break
cfg = ""
for p in ("/proc/config.gz",):
    cfg = "available" if os.path.exists(p) else "absent"
preempt = sh(["uname", "-v"])
print(json.dumps({
  "kernel": platform.release(), "kernel_version": preempt, "machine": platform.machine(),
  "cpu": cpu, "logical_cpus": os.cpu_count(),
  "mem_total_kb": int(next(l.split()[1] for l in open("/proc/meminfo") if l.startswith("MemTotal"))),
  "os": next((l.split("=",1)[1].strip().strip('"') for l in open("/etc/os-release") if l.startswith("PRETTY_NAME")), ""),
  "compiler": sh(["c++", "--version"]).splitlines()[0] if sh(["c++", "--version"]) else "",
  "proc_config_gz": cfg, "virtualization": sh(["systemd-detect-virt"]) or "unknown",
  "cmdline": open("/proc/cmdline").read().strip(),
  "scaling_governor": (open("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor").read().strip()
                       if os.path.exists("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor") else "n/a"),
}, indent=2))
PY
