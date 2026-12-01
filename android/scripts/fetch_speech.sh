#!/bin/sh
# Fetches the on-device speech recognizer the app uses to transcribe a map
# app's spoken guidance (sherpa-onnx, Apache-2.0, and a small streaming
# Chinese model). Both are large, so they are not committed:
#
#   android/app/libs/sherpa-onnx.aar                      (runtime, per-ABI .so)
#   android/app/src/main/assets/asr/{model.int8.onnx,tokens.txt}
#
#   ./android/scripts/fetch_speech.sh
#
# Checksums are pinned; a mismatch aborts. The Gradle build runs this script
# when either file is missing (app/build.gradle.kts, fetchSpeech).
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
LIBS="$ROOT/android/app/libs"
ASSETS="$ROOT/android/app/src/main/assets/asr"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

AAR_URL=https://github.com/k2-fsa/sherpa-onnx/releases/download/v2.0.3/sherpa-onnx-static-link-onnxruntime-2.0.3.aar
AAR_SHA=7744a3a8f08f017d59c2d8ed8d9b700345561f5abe9f4e06dc6eaef3a0b977b4
MODEL=sherpa-onnx-streaming-zipformer-small-ctc-zh-int8-2025-04-01
MODEL_URL=https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/$MODEL.tar.bz2
MODEL_SHA=b3b309f7ce4a737195fcc6963ea19b0653a7d3401580af5ae0d3e284cbb71f0b

fetch() {  # url dest expected-sha256
    curl -fL --retry 3 -o "$2" "$1"
    got=$(shasum -a 256 "$2" | cut -d' ' -f1)
    if [ -n "$3" ] && [ "$got" != "$3" ]; then
        echo "fetch_speech: checksum mismatch for $1 ($got)" >&2
        exit 1
    fi
    echo "fetch_speech: $(basename "$2") sha256 $got"
}

mkdir -p "$LIBS" "$ASSETS"
fetch "$AAR_URL" "$LIBS/sherpa-onnx.aar" "$AAR_SHA"
fetch "$MODEL_URL" "$WORK/model.tar.bz2" "$MODEL_SHA"
tar -xjf "$WORK/model.tar.bz2" -C "$WORK"
cp "$WORK/$MODEL"/model.int8.onnx "$WORK/$MODEL"/tokens.txt "$ASSETS/"
echo "fetch_speech: OK"
