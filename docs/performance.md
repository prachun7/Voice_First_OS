# Performance

Every number below comes from running the code in this repository; the raw outputs are in `benchmarks/results/`. Measurements were made on the **development VM**, not the target laptop: Firecracker VM, 2 vCPUs (Intel Xeon @ 2.30 GHz), 7.8 GiB RAM, Linux 6.18 (`PREEMPT_DYNAMIC`, default model none, `HZ=250`), Ubuntu 24.04.5, GCC 13.3, `-O2 -g` (RelWithDebInfo), CPU inference only. Expect very different absolute numbers on a Ryzen 7 6800H. Re-run `scripts/benchmark.sh` and `benchmarks/latency/run_latency.sh` there.

## Timestamps

`voiced` records `CLOCK_MONOTONIC` timestamps per command and appends them to `$XDG_STATE_HOME/voiceos/latency.csv` (timings only; no text or audio):

| | Meaning | Where |
|---|---|---|
| t0 | first audio sample of the utterance | first frame fed to the ASR stream |
| t1 | last speech sample | last frame whose energy exceeds the calibrated noise floor by 12 dB (VAD hangover would make it late) |
| t2 | endpoint detected | engine endpoint rule or energy endpoint |
| t3 | final ASR result | |
| t4 | speaker verification complete | embedding of the whole utterance + scoring |
| t5 | intent parsing complete | |
| t6 | policy complete | |
| t7 | dispatcher request sent | daemon side |
| t8 | operation begins | dispatcher (same system-wide monotonic clock) |
| t9 | operation completes | dispatcher |
| t10 | feedback begins | daemon |

Stages are reported separately with their own percentiles. Overlapping stages are never summed: the end-to-end figures are measured directly as `t8 − t1` and `t10 − t1`.

## End-to-end latency (voice → dispatch)

Method: `benchmarks/latency/run_latency.sh`. It plays a 161 s real-time WAV "conversation" (startup challenge plus 20 commands: 10 commands × 2 speeds, one synthetic voice) through `voiced` (continuous mode) and a real `voice-dispatch`, with beam search, hotword biasing, int8 and 2 threads. Only commands that were recognized and dispatched produce rows (n = 9–11 per configuration; the rest were misrecognized). The sample sizes are small, so treat p95 as approximately the second-largest value.

| Endpointing | n | t2−t1 endpoint p50 | speaker t4−t3 p50 | **t8−t1 p50** | **t8−t1 p95** | t10−t1 p50 |
|---|---|---|---|---|---|---|
| engine rules, trailing silence 0.6 s | 9 | 1042 ms | 106 ms | **1147 ms** | 1377 ms | 1148 ms |
| engine rules, trailing silence 0.3 s | 10 | 728 ms | 113 ms | **837 ms** | 1068 ms | 838 ms |
| **energy endpoint 400 ms** (default) | 11 | 423 ms | 96 ms | **556 ms** | 702 ms | 557 ms |
| energy endpoint 250 ms | 11 | 263 ms | 92 ms | **389 ms** | 431 ms | 390 ms |

All other stages are small: ASR finalize 24–118 ms with the energy endpoint and under 0.3 ms with engine endpoints; intent parse about 0.06 ms; policy about 0.05 ms; daemon→dispatcher→operation start about 0.3 ms (p95 3.4 ms); operation 0.01–1 ms; result→feedback about 0.3 ms.

**Bottleneck:** endpoint detection. With engine rules, the endpointer needs the streaming encoder to *observe* trailing silence, which arrives one model chunk (about 0.4 s for chunk-16) after the trailing-silence window. The energy endpoint removes that wait by forcing `InputFinished()` once 250–400 ms of silence has been seen. After endpointing, the next stage is speaker verification (~0.1 s on the whole utterance). The OS-facing part of the pipeline (parse, policy, IPC, syscall) takes well under 1 ms.

**Trade-off:** with 250 ms, one of 11 commands lost its final consonant ("projects" → "projec"). That is an argument error that would have created a directory with the wrong name. The default is therefore 400 ms (correctness before latency); 250 ms is the documented latency-oriented setting.

### Targets

| Target | Result on the dev VM | Met? |
|---|---|---|
| median end-of-speech → dispatch ≤ 300 ms | 556 ms (default), 389 ms (250 ms endpoint) | **no** |
| p95 dispatch ≤ 500 ms | 702 ms (default), 431 ms (250 ms endpoint) | only with the 250 ms endpoint |
| intent parsing < 5 ms | p50 4.5 µs, p99 13 µs (micro); ~60 µs in situ | yes |
| local command IPC < 5 ms | dispatcher round trip (uname) p50 89 µs, p99 162 µs | yes |
| streaming ASR RTF < 1 | 0.07–0.29 depending on precision and threads | yes |
| zero unbounded queues | ring, event queues, task queue, message size and client count are all bounded | yes (by construction; unit-tested) |
| no continuous audio loss under ordinary load | 0 dropped frames in all WAV-backend runs; live microphone not measurable here | not verified for live capture |
| failure detection within the watchdog interval | frozen `voiced` detected and replaced by the process-backend coordinator in the fault test; systemd `WatchdogSec` not exercisable (no systemd user manager here) | partially |
| manual recovery independent of voice health | `voicectl` works with `voiced` dead, frozen or misconfigured (boot and fault tests) | yes |

Ways to reach the median target, in expected order of effect: (1) compute the speaker embedding incrementally during capture so only scoring remains after the endpoint (≈ −90 ms); (2) a smaller-chunk streaming model export (less look-ahead); (3) run ASR finalize and speaker scoring in parallel; (4) the faster CPU of the target laptop. Each needs measuring.

## ASR throughput and model load

Human speech (the three LibriSpeech samples, 28.1 s of audio) through the full capture path (`scripts/benchmark.sh`, `asr-human-*.jsonl`), shipped configuration (beam search + hotwords):

| Precision | Threads | RTF | Cold model load | WER |
|---|---|---|---|---|
| int8 | 1 | **0.073** | 4.1 s | 1.3 % (1/77) |
| int8 | 2 | 0.196 | 3.6 s | 1.3 % |
| fp32 | 1 | 0.189 | 2.3 s | 1.3 % |
| fp32 | 2 | 0.289 | 3.7 s | 1.3 % |

* On 2 vCPUs, 2 inference threads were *slower* than 1, because the capture and pipeline threads compete for the same cores. Repeated int8/1-thread runs varied between RTF 0.069 and 0.093, so differences below ~0.03 are noise. Re-tune `asr.num_threads` on the target CPU.
* int8 is 2.6× faster than fp32 with identical output on these samples.
* Greedy search scored 0/77 on the same files. The one error with the shipped configuration is an insertion ("on on") caused by beam search plus biasing, the price of the large intent-accuracy gain on commands (`docs/models.md`).
* Model integrity verification (SHA-256 of the 9 files loaded at start) took 0.38–0.75 s; the total from start to `ModelsReady` was 4–6 s.
* Cold vs warm (`benchmarks/results/asr-cold-warm-synthetic20.json`, 20 short synthetic commands, sequential): model load 4.2 s; first utterance 710 ms of compute (cold); warm RTF 0.30–0.32. That RTF is higher than in the table above because `voice-bench` starts every utterance on a fresh stream, and the 1 s warm-up is counted in its compute time (in `voiced` the warm-up happens after the command, off the critical path).

## Micro-benchmarks

`voice-bench micro` (5000 iterations, live dispatcher; `micro.json`):

| Operation | p50 | p95 | p99 | max |
|---|---|---|---|---|
| intent parse (4 phrases, incl. one non-command) | 4.5 µs | 10.0 µs | 13.4 µs | 105 µs |
| policy evaluation | 0.04 µs | 0.05 µs | 0.19 µs | 70 µs |
| SPSC ring push + pop of one 20 ms frame | 51 ns | 240 ns | 360 ns | 146 µs |
| resample 20 ms of 48 kHz → 16 kHz | 4.6 µs | 5.6 µs | 5.9 µs | 120 µs |
| IPC ping round trip (SEQPACKET + JSON) | 56 µs | 82 µs | 108 µs | 559 µs |
| client send → dispatcher receive | 34 µs | 56 µs | 83 µs | 806 µs |
| full dispatch round trip (validate + `uname()` + reply) | 89 µs | 131 µs | 162 µs | 940 µs |

Single vs separated processes: separating the dispatcher costs about 0.09 ms per command (the round trip above). That is negligible next to endpointing, and it buys the privilege boundary. Audio stays in-process: one IPC message per 20 ms frame would cost about 0.3 % of a core at the measured ping cost. Even so, the frames are kept in the SPSC ring, so a failed consumer can never block capture.

## Tracing overhead

`voice-trace overhead` (30 runs each; `trace-overhead-*.json`). "Operation" is the time measured inside `voice-lab` around the experiment; "process" is spawn-to-exit wall time.

| Experiment | Operation untraced | Operation under strace | Factor | Process wall untraced → traced |
|---|---|---|---|---|
| getpid | 2.3 µs | 79.7 µs | 34× | 5.8 ms → 31.2 ms |
| mkdirat | 28.4 µs | 108 µs | 3.8× | 5.7 ms → 26.0 ms |

strace (ptrace) inflates every syscall by tens of µs, so traced timings are only valid for *which* calls happen, never for how long they take. Benchmarks are run untraced. eBPF-based tracing (lower overhead) is not implemented: it needs privileges that VoiceOS deliberately does not hold.

## Scheduling (stock kernel, VM)

`cyclictest -m -t1 -i 1000 -l 10000` (10 s each; `benchmarks/results/scheduling/`). Wake-up latency in µs:

| Load | Policy | min | avg | max |
|---|---|---|---|---|
| idle | SCHED_FIFO 80 | 15 | 55 | 17 681 |
| idle | SCHED_OTHER | 16 | 52 | 4 386 |
| 2 × CPU stress | SCHED_FIFO 80 | 17 | 33 | 1 946 |
| 2 × CPU stress | SCHED_OTHER | 17 | 44 | 4 568 |
| 2 × 2 GiB memory stress | SCHED_FIFO 80 | 9 | 35 | 5 354 |
| 2 × disk I/O stress | SCHED_FIFO 80 | 13 | 68 | 7 373 |

`voice-lab --test sched` (200 × 1 ms `clock_nanosleep`, SCHED_OTHER): idle p50 80 µs / p99 1280 µs / max 1609 µs; under CPU stress p50 127 / p99 183 / max 191 µs. `voice-lab --test ctxsw`: 26.7 µs per pipe round trip (two hand-offs).

On this VM the worst cases (2–18 ms) do not depend on the scheduling policy. They come from the hypervisor descheduling vCPUs, so **no conclusion about SCHED_FIFO or PREEMPT_RT can be drawn here.** The stock-vs-PREEMPT_RT comparison (Debian `linux-image-rt-amd64`) requires bare metal or a VM with pinned, isolated vCPUs. The procedure is below. Thermal throttling and CPU-frequency effects were likewise not measurable (no cpufreq in the VM).

For context, a 20 ms audio period with a 10 s ring tolerates scheduling stalls of several seconds without losing audio. Real-time scheduling of the capture thread protects against XRUNs in the ALSA buffer (8 periods = 160 ms), not against ring overflow.

## Not measured here (blockers) and how to run them

| Comparison | Blocker | Procedure |
|---|---|---|
| CPU vs GPU inference | no GPU; prebuilt sherpa-onnx is CPU-only | build sherpa-onnx with `-DSHERPA_ONNX_ENABLE_GPU=ON`, set `asr.provider = "cuda"`, run `scripts/benchmark.sh` |
| stock vs PREEMPT_RT kernel | cannot boot another kernel in the container | on the ISO choose the RT entry; run `scripts/benchmark.sh` and `cyclictest` (idle and under `stress-ng --cpu/--vm/--hdd`) on both kernels with `realtime_capture` on and off |
| direct ALSA vs PipeWire | no audio hardware or PipeWire | `audio.backend = "alsa"` vs `"pipewire"`; compare `voicectl status` (xruns, dropped) and latency CSVs during playback |
| sherpa-onnx vs Vosk | alphacephei.com (Vosk models) unreachable | add a Vosk engine behind `SpeechRecognizer`; `voice-bench asr` on the same manifest |
| streaming vs Whisper | huggingface.co (whisper.cpp models) unreachable | `voice-bench asr` with a whisper.cpp engine on the same manifest; measure finalization latency, not only RTF |
| human-speech command accuracy | no human command recordings | record per `datasets/manifests/README.md`; `voice-bench intent` |
| recovery duration under systemd | no systemd user manager in the container | `systemctl --user kill -s KILL voiced` in the VM; measure time from the kill to "Speaker verified" in the journal |

## Reproduce

```bash
scripts/benchmark.sh                                  # ASR, micro, tracing overhead, lab scheduling, speaker pilot
VOICEOS_TEST_DATA=... benchmarks/latency/run_latency.sh OUT 0.6                 # engine endpoint
VOICEOS_TEST_DATA=... ENERGY_MS=400 benchmarks/latency/run_latency.sh OUT 0.6   # energy endpoint
python3 benchmarks/plot_results.py benchmarks/results/<run> --latency-csv OUT/latency-*.csv
```
