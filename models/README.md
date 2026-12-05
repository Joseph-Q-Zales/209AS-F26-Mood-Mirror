# Expression classifier

The mirror embeds the CREST Trial 52 class-balanced retrain (150 epochs, seed 2026). The ESP32-S3 first detects a face, aligns the crop using eye landmarks when available, and applies grayscale contrast normalization. The classifier consumes a 64 × 64 single-channel INT8 image. Its five outputs are ordered **happy, sad, angry, surprised, neutral**.

The controller accepts a classification when its leading score reaches 0.60 and exceeds the runner-up by at least 0.15. These labels describe estimated facial expressions.

The [manifest](manifest.json) records the exact byte count, SHA-256 and input/output quantization. The [sampling code](preprocess.h) defines how camera pixels map to the model input.
