# Datasets

## Public datasets (evaluated, not bundled)

| Dataset | Use in VoiceOS | License / terms (verify before download) | Status here |
|---|---|---|---|
| LibriSpeech (openslr.org/12) | ASR WER/CER (test-clean, test-other) | CC BY 4.0 | host blocked in the build sandbox; 3 utterances shipped inside the sherpa-onnx model archives were used |
| Mozilla Common Voice | accent robustness | CC0 (registration + terms acceptance required) | not downloaded (requires accepting terms) |
| Google Speech Commands v2 | wake-word / short-command robustness | CC BY 4.0 | host blocked |
| VoxCeleb 1/2 | speaker verification EER | research use; access request | host blocked |
| MUSAN | additive noise | CC BY 4.0 / mixed | host blocked |
| RIRS_NOISES (openslr.org/28) | reverberation | Apache-2.0 | host blocked |
| sr-data (github.com/csukuangfj/sr-data) | speaker-verification pilot (7 speakers, 20 utterances) | Apache-2.0 | **used**: `speaker-pilot.tsv` |

`voice-bench asr|intent` take a JSONL manifest (`{"id","wav","text","split","condition","speaker"}`) and `voice-bench speaker` a TSV (`speaker<TAB>wav<TAB>dev|eval`), so any of the above can be evaluated once downloaded: convert to that format and keep speakers disjoint between `dev`/`eval` (and between train/validation/test).

## VoiceOS command corpus

`datasets/commands/commands.txt` lists the reference utterances (the specification's commands and more). Expected intents and arguments are derived by parsing the reference text with the same registry (`voice-bench intent` does this), so the gold labels always match `config/commands.json`.

### Synthetic fixtures (what exists now)

`datasets/tools/synthesize_commands.py` renders the corpus with Piper/VITS voices (sherpa-onnx, phonemes from system espeak-ng), with speaker-disjoint train/validation/test splits, several speeds, and optional additive Gaussian noise at a given SNR. **This is synthetic speech.** It makes tests deterministic and lets the pipeline be measured end to end, but it is a weak proxy for people (see `docs/models.md`), and synthetic voices must never be used as evidence for speaker-verification security.

### Human recording protocol (to do)

Record each command in `commands.txt` from at least 20 speakers (different accents, including Nepali- and Hindi-accented English), at three distances (0.3 m, 1 m, 2 m), two speeds (normal and fast), and in three conditions (quiet room, fan or HVAC noise, TV or music in the background). Record with the deployment microphone at 16 kHz or higher, 16-bit.

Store recordings as `<speaker>/<condition>/<command-id>-<take>.wav` and generate manifests with fixed speaker-disjoint splits (60/20/20). Obtain written consent, and do not include identifying metadata beyond a pseudonymous speaker id.

Metrics are WER, CER, command accuracy, intent accuracy, argument accuracy and false-activation rate on non-command speech, plus FAR, FRR and EER for speaker verification on held-out speakers. WER is computed as (S + D + I) / N, implemented in `src/asr/text.cpp`.
