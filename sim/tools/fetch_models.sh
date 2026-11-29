#!/bin/sh
# Downloads the ST model zoo person detectors the glasses simulator runs on
# the host (docs/mcu-perception.md) into sim/models/, checking SHA-256.
#
#   sim/tools/fetch_models.sh --accept-st-license [--ocr] [--internvl]
#
# ST models (--accept-st-license): STMicroelectronics' work under SLA0044,
# which limits use to development for and with ST products (here: the
# STM32N6 MCU tier). Read
# https://github.com/STMicroelectronics/stm32ai-modelzoo/blob/main/object_detection/LICENSE.md
# before accepting.
# OCR (--ocr): PaddleOCR PP-OCRv4 mobile det/rec as ONNX from the RapidOCR
# project and PaddleOCR's character dictionary, Apache-2.0.
# InternVL (--internvl): InternVL3.5-1B as GGUF (Q4_0 weights, f16 vision
# projector) for the SoC vision-language tier, served with llama.cpp by
# the simulator (--soc-vlm starts llama-server itself). OpenGVLab, Apache-2.0; GGUF conversion by
# bartowski (huggingface.co/bartowski/OpenGVLab_InternVL3_5-1B-GGUF).
# Nothing here is committed to this repository.
set -eu

st=0
ocr=0
internvl=0
for arg in "$@"; do
    case "$arg" in
        --accept-st-license) st=1 ;;
        --ocr) ocr=1 ;;
        --internvl) internvl=1 ;;
        *) echo "unknown option $arg" >&2; exit 2 ;;
    esac
done
if [ "$st" = 0 ] && [ "$ocr" = 0 ] && [ "$internvl" = 0 ]; then
    echo "The ST models are licensed by STMicroelectronics under SLA0044:"
    echo "  https://github.com/STMicroelectronics/stm32ai-modelzoo/blob/main/object_detection/LICENSE.md"
    echo "Re-run with --accept-st-license (ST detectors), --ocr (PP-OCRv4, Apache-2.0)"
    echo "and/or --internvl (InternVL3.5-1B GGUF, Apache-2.0)."
    exit 1
fi

dir="$(cd "$(dirname "$0")/../models" && pwd)"
zoo="https://media.githubusercontent.com/media/STMicroelectronics/stm32ai-modelzoo/main/object_detection/st_yoloxn/ST_pretrainedmodel_public_dataset"

# fetch <file name> <url> <sha256>
fetch() {
    out="$dir/$1"; url="$2"; sha="$3"
    if [ -f "$out" ] && [ "$(shasum -a 256 "$out" | cut -d' ' -f1)" = "$sha" ]; then
        echo "ok   $1 (cached)"
        return
    fi
    curl -fsSL -o "$out.part" "$url"
    got="$(shasum -a 256 "$out.part" | cut -d' ' -f1)"
    if [ "$got" != "$sha" ]; then
        rm -f "$out.part"
        echo "FAIL $1: SHA-256 $got, expected $sha (the source may have changed)" >&2
        exit 1
    fi
    mv "$out.part" "$out"
    echo "ok   $1"
}

if [ "$st" = 1 ]; then
    # MCU tier (always-on, 1 fps): YOLOX-nano 192x192, COCO person, int8 QDQ.
    n=st_yoloxn_d033_w025_192
    fetch $n.onnx "$zoo/coco_2017_person/$n/${n}_qdq_int8.onnx" \
        df0870508f5a17834f8a6d0a15ca00a6b4ead30241364881413d6467be3dcf1b
    # SoC tier person check at 256x256.
    n=st_yoloxn_d033_w025_256
    fetch $n.onnx "$zoo/coco_2017_person/$n/${n}_qdq_int8.onnx" \
        6a15914d8a9fb75b2ce8279a4f5de295c8390e66f5d1841d156e4376912a1991
    # SoC tier objects: COCO 80 classes at 480x480 (people, vehicles, ...).
    n=st_yoloxn_d100_w025_480
    fetch $n.onnx "$zoo/coco_2017_80_classes/$n/${n}_qdq_int8.onnx" \
        d2c69f0a94c565813e59ae521fed53c05a961a228d33b37a0d5b7fb9ab96bac1
fi

if [ "$ocr" = 1 ]; then
    hf="https://huggingface.co/SWHL/RapidOCR/resolve/main/PP-OCRv4"
    fetch ch_PP-OCRv4_det_infer.onnx "$hf/ch_PP-OCRv4_det_infer.onnx" \
        d2a7720d45a54257208b1e13e36a8479894cb74155a5efe29462512d42f49da9
    fetch ch_PP-OCRv4_rec_infer.onnx "$hf/ch_PP-OCRv4_rec_infer.onnx" \
        48fc40f24f6d2a207a2b1091d3437eb3cc3eb6b676dc3ef9c37384005483683b
    fetch ppocr_keys_v1.txt \
        "https://raw.githubusercontent.com/PaddlePaddle/PaddleOCR/main/ppocr/utils/ppocr_keys_v1.txt" \
        a1c84d9bdb9ab29043c58896224d32941783eb821629618416dcb08f12886492
fi

if [ "$internvl" = 1 ]; then
    hf="https://huggingface.co/bartowski/OpenGVLab_InternVL3_5-1B-GGUF/resolve/main"
    fetch InternVL3_5-1B-Q4_0.gguf "$hf/OpenGVLab_InternVL3_5-1B-Q4_0.gguf" \
        f1367fa6c0fbaa2862da87fa3951927bd16ca47f5b9cbe85fe102a4739f8e282
    fetch mmproj-InternVL3_5-1B-f16.gguf "$hf/mmproj-OpenGVLab_InternVL3_5-1B-f16.gguf" \
        6cfc8577bef359ae14ab6f508a2ba72b9cb6160e11cc64ee27a09c871e0963f5
fi

echo "Models in $dir"
