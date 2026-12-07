# Models

All models are pretrained; nothing is trained from scratch. Every artifact is pinned in `models/manifest.json` (URL, SHA-256 of the archive, SHA-256 of each file that is loaded, size, architecture, languages, quantization, runtime dependencies, license, input format). `scripts/fetch-models.sh` installs them; `voiced` re-verifies the checksums of every file it is about to load at each start (0.5–0.75 s for 9 files on the dev VM) and refuses unknown or modified files.

| Role | Model | Why |
|---|---|---|
| Primary ASR | `sherpa-onnx-streaming-zipformer-en-2023-06-26` (int8, chunk-16, left-128) | best measured accuracy of the streaming English models tried (below); native C API; endpointing; partial results |
| Low-resource ASR (optional) | `sherpa-onnx-streaming-zipformer-en-20M-2023-02-17` | 5× smaller; measurably less accurate |
| Wake word + fallback command recognizer | `sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01` (int8) | open-vocabulary keyword spotting from text; same runtime |
| Speaker embedding | `wespeaker_en_voxceleb_resnet34_LM` (256-d) | ECAPA-TDNN English export not available (HTTP 404); see ADR 0006 |
| VAD | Silero VAD (sherpa-onnx copy) | continuous-mode onset detection |
| TTS | eSpeak NG (distribution package) | offline, tiny, low latency; Piper/VITS voices evaluated for dataset synthesis |

Runtime: sherpa-onnx **v2.0.3** prebuilt shared library (`libsherpa-onnx-c-api.so` + bundled ONNX Runtime), header from git tag `v2.0.3` (commit `38016c6e`). CPU only in this build. With `asr.provider = "cuda"` on this runtime, sherpa-onnx logs that CUDA cannot be enabled and uses the CPU provider; `voiced` additionally retries with `cpu` if recognizer creation fails (tested in `tests/fault-injection`). GPU inference was not measured: there is no GPU in the build environment.

## ASR selection (measured)

Input: the three LibriSpeech utterances shipped in the model archives (human speech; 0.wav 6.6 s and 1.wav 16.7 s at 16 kHz, 8k.wav 4.8 s at 8 kHz), streamed through the real capture path (WAV backend → resampler → SPSC ring → ASR) with `voice-transcribe`, int8, 2 threads, greedy search, on the 2-vCPU dev VM.

| Model | Word errors / 77 | WER | Notes |
|---|---|---|---|
| zipformer-en-20M-2023-02-17 (no warm-up) | 24 | 31.2 % | drops ~1 s of leading speech on a fresh stream; empty output on 8k.wav |
| zipformer-en-20M-2023-02-17 (with warm-up) | 6 | 7.8 % | |
| zipformer-en-2023-06-21 | 2 | 2.6 % | |
| **zipformer-en-2023-06-26** | **0** | **0.0 %** | selected |

Three utterances are far too few for a WER claim. They establish that the integration is correct and rank the candidates; `voice-bench asr` runs the same measurement on any manifest (e.g. a LibriSpeech test-clean subset) when the data is available.

### Stream warm-up

A fresh sherpa-onnx stream of the 20M model deleted roughly the first second of speech. This was reproduced with the official Python bindings, so it is not an integration bug (0.wav: "THE YELLOW LAMPS …" instead of "AFTER EARLY NIGHTFALL THE YELLOW LAMPS …"). Feeding 1 s of silence first removed the deletion. VoiceOS therefore:

* warms up every new stream with 1 s of silence;
* uses `SherpaOnnxOnlineStreamReset()` at endpoints, so one continuous stream keeps its encoder context across commands;
* recreates (and warms up) a stream only after recovery or after a forced finalize, and does so after the command has been handled, off the latency-critical path.

### Contextual biasing

`asr.hotwords_file` holds pre-tokenized command phrases (generated with `datasets/tools/text2keywords.py --hotwords` from `config/keywords/hotwords.phrases` and the model's own `bpe.model`) and requires `modified_beam_search`. Measured on the synthetic command corpus (test split: 2 synthetic speakers × 2 speeds × 30 commands, clean and 10 dB SNR):

| Decoding | WER clean | intent acc. clean | intent acc. 10 dB | wrong-command rate |
|---|---|---|---|---|
| greedy | 36.0 % | 28.3 % | 19.2 % | 0.8 % / 0.0 % |
| modified beam search | 36.0 % | 29.2 % | 20.8 % | 0.8 % / 0.0 % |
| beam + hotwords, score 1.5 | 26.3 % | 50.8 % | 37.5 % | 0.8 % / 0.0 % |
| **beam + hotwords, score 2.5** | **26.0 %** | **51.7 %** | **40.0 %** | 0.8 % / 0.0 % |

Biasing did not create false commands on 57 s of non-command speech (17 segments: three human LibriSpeech utterances and 12 synthetic sentences): 0 segments parsed as commands with or without biasing.

**Caveat:** the synthetic voices are a poor proxy for people. The same model makes no errors on the human LibriSpeech samples. Most errors in the synthetic corpus are on the first word ("show" heard as "those"/"your"/"joe"), a TTS artefact that a stream warm-up does not change (verified with the Python bindings). Absolute accuracy numbers for VoiceOS must come from the human-recorded corpus described in `datasets/manifests/README.md`.

## Confidence

For the streaming transducer, `AsrResult.confidence` is the geometric-mean token probability `exp(mean(ys_probs))` taken from the result JSON (`ys_probs` are per-token log-probabilities; present for both greedy and beam search in v2.0.3). Example: 0.756 for the correctly recognized LibriSpeech 0.wav. The fallback command spotter reports 1.0, because it only emits keywords that already passed its own threshold. The two scales are not comparable, which is why rejection thresholds are per engine.

`asr.min_confidence` is **0.0 (disabled)** by default: a threshold has not yet been calibrated. The procedure is to record confidences for correctly and incorrectly recognized commands on human recordings, then choose the value that trades rejected-correct against accepted-wrong. Until then, wrong transcripts are filtered by the grammar (unknown phrasings are rejected), and destructive commands still need confirmation.

## Wake word

"hey voice o s" tokenized with the KWS model's BPE (`config/keywords/wake.txt`, boost 2.0, threshold 0.20). Measured on synthetic speech (10 speakers × 2 speeds): 15/20 detected clean, 2/20 at 10 dB SNR; 0 false wakes in 57 s of non-command speech. This is not tuned; `wake.mode = "push_to_talk"` and `"continuous"` are alternatives.

## Fallback recognizer

When the primary model is missing or fails its checksum, `voiced` switches to `sherpa-command-spotter`: the KWS model restricted to `config/keywords/fallback-commands.txt` (12 essential argument-free commands). It can only ever output one of those phrases. Vosk was evaluated as the specification suggests, but its models are hosted on alphacephei.com, which the build environment cannot reach; the adapter was not built rather than shipped untested.

## Dictation

`START_DICTATION` switches the pipeline into dictation mode: transcripts are appended as **data** to `~/VoiceOSWorkspace/dictation.txt` through the dispatcher's `fs.append`, never parsed as commands; only the exact phrase "stop dictation" ends the mode. whisper.cpp integration is not done (its models are on huggingface.co, unreachable from the build environment); the streaming model is used for dictation meanwhile.

## Languages

Language support is configuration: an ASR model directory, a KWS model and keyword files, `commands.json` patterns, challenge phrases and an eSpeak voice. Adding Nepali or Hindi requires a streaming model for that language (sherpa-onnx publishes several multilingual/Indic transducers whose suitability has not been evaluated here), a translated `commands.json`, and an evaluation corpus. Filenames are restricted to ASCII `[a-z0-9._-]` today; non-Latin scripts need a transliteration rule in `spoken_to_filename()`.
