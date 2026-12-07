# ADR 0006 — WeSpeaker ResNet34 instead of ECAPA-TDNN

**Status:** accepted. **Context:** the specification prefers ECAPA-TDNN. The sherpa-onnx release that publishes speaker models returned HTTP 404 for `3dspeaker_speech_ecapa_tdnn_sv_en_voxceleb_16k.onnx`. **Decision:** `wespeaker_en_voxceleb_resnet34_LM.onnx` (256-dim, VoxCeleb-trained), a documented alternative with the same C API. **Consequence:** threshold must be calibrated for this model; profiles are bound to the model's SHA-256 so switching models forces re-enrollment.
