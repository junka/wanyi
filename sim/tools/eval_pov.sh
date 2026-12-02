#!/bin/sh
# Runs every POV clip through the real-vision simulator (MCU STM32N6 person
# model, SoC COCO-80 + PP-OCRv4) with the wearer tapping every 15 s, and
# prints one Markdown table row per clip (docs/pov-datasets.md).
#
#   sim/tools/eval_pov.sh [CLIP_DIR] [SIM]
set -eu
root="$(cd "$(dirname "$0")/../.." && pwd)"
dir="${1:-$root/sim/media/pov}"
sim="${2:-$root/build-strict/wanyi_glasses_sim}"
models="$root/sim/models"
# Each clip goes into its own session bundle (make_session.sh: the wearer
# taps every 15 s, the clip replaces the synthesized video).
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo "| 片段 | MCU 触发 SoC | 其中靠视觉 | SoC 清醒 | 平均功耗 | 读到的文字（节选） |"
echo "| --- | --- | --- | --- | --- | --- |"
for clip in "$dir"/*.mp4; do
    name=$(basename "$clip" .mp4)
    ignore=""
    [ -f "$dir/$name.ocr_ignore" ] && ignore="--ocr-ignore $(cat "$dir/$name.ocr_ignore")"
    bundle="$work/$name.tar"
    SESSION_VIDEO="$clip" "$root/sim/tools/make_session.sh" "$bundle" pov_taps >/dev/null
    # shellcheck disable=SC2086
    log=$("$sim" --session "$bundle" --once --mcu n6 \
        --mcu-model "$models/st_yoloxn_d033_w025_192.onnx" \
        --soc-model "$models/st_yoloxn_d100_w025_480.onnx" --ocr-dir "$models" $ignore \
        --fast --until 76 2>&1)
    triggers=$(echo "$log" | grep -c "SoC：" || true)
    vision=$(echo "$log" | grep -c "perception/" || true)
    awake=$(echo "$log" | sed -n 's/.*清醒 [0-9.]* s（\([0-9]*%\)）.*/\1/p')
    power=$(echo "$log" | sed -n 's/.*平均 \([0-9.]* mW\).*/\1/p')
    text=$(echo "$log" | sed -nE 's/.*(看到文字|还有文字)：([^（]*).*/\2/p' | sort -u | head -3 | tr '\n' ';' | cut -c1-90)
    echo "| $name | $triggers | $vision | $awake | $power | $text |"
done
