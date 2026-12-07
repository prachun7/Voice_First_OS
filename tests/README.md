# Tests

| Suite | Command | Needs |
|---|---|---|
| Unit (38 tests) | `build/tests/voiceos-unit-tests` | build + models (config load) |
| Security (15 tests) | `build/tests/voiceos-security-tests` | build |
| Audio backends | `tests/audio/test_audio_backends.sh` | models, sox, ALSA "null" PCM |
| Lab trace (M3) | `tests/integration/test_lab_trace.sh` | strace |
| Fault injection | `tests/fault-injection/test_fault_injection.sh` | models |
| Boot scenarios | `tests/boot/test_boot.sh` | synthetic fixtures |
| End to end (voice) | `tests/integration/test_e2e_voice.sh` | synthetic fixtures |

`make test` runs everything except the `needs-data` suites; `make test-all` runs all of them.

All shell tests create an isolated environment (temporary `HOME`, `XDG_RUNTIME_DIR`, `XDG_STATE_HOME`, workspace) and only signal processes they started themselves (fault injection never targets system services). `KEEP=1` keeps the temporary directory for inspection.

## Synthetic speech fixtures

`VOICEOS_TEST_DATA` must point to a directory with:

```bash
D=$VOICEOS_TEST_DATA; V=models/tts/vits-piper-en_US-libritts_r-medium; S=datasets/tools/synthesize_commands.py
python3 $S --voice $V --out $D/synth-libritts --speakers 0,25,50,75,100,125,150,175,200,225 --speeds 0.9,1.1 --noise-snr 10
grep -A6 challenge_phrases config/voiceos.toml | grep '"' | tr -d ' ",' > $D/phrases.txt
python3 $S --voice $V --out $D/phr-s75   --commands $D/phrases.txt --speakers 75  --speeds 1.0
python3 $S --voice $V --out $D/phr-s75-b --commands $D/phrases.txt --speakers 75  --speeds 1.1
python3 $S --voice $V --out $D/phr-s100  --commands $D/phrases.txt --speakers 100 --speeds 1.0
printf 'confirm\nyes confirm\n' > $D/confirm.txt
python3 $S --voice $V --out $D/confirm-s75 --commands $D/confirm.txt --speakers 75 --speeds 1.0
```

(`scripts/fetch-models.sh --all` downloads the Piper voices; the synthesizer needs `pip install sherpa-onnx==2.0.3 numpy` and the `espeak-ng` binary.)

Synthetic voices do not test recognition accuracy for real users, and they do not test speaker verification against real attackers. They make the pipeline tests deterministic.
