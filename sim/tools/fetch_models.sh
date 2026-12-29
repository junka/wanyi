#!/bin/sh
# Downloads the ST model zoo person detectors the glasses simulator runs on
# the host (docs/mcu-perception.md) into sim/models/, checking SHA-256.
#
#   sim/tools/fetch_models.sh --accept-st-license [--ocr] [--internvl] [--asr] [--tts]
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
# ASR (--asr): sherpa-onnx streaming zipformer 14M Chinese model (encoder/
# decoder/joiner ONNX + tokens.txt) for the Linux host agent's local speech
# recognition (platform/host/asr.py). Apache-2.0.
# TTS (--tts): sherpa-onnx VITS Chinese model (vits-zh-hf-fanchen-C: ONNX +
# lexicon.txt + tokens.txt + text-rule .fst) for spoken replies
# (platform/host/tts.py). Apache-2.0 (fanchen-C voice).
# Nothing here is committed to this repository.
set -eu

st=0
ocr=0
internvl=0
asr=0
tts=0
for arg in "$@"; do
    case "$arg" in
        --accept-st-license) st=1 ;;
        --ocr) ocr=1 ;;
        --internvl) internvl=1 ;;
        --asr) asr=1 ;;
        --tts) tts=1 ;;
        *) echo "unknown option $arg" >&2; exit 2 ;;
    esac
done
if [ "$st" = 0 ] && [ "$ocr" = 0 ] && [ "$internvl" = 0 ] && [ "$asr" = 0 ] && [ "$tts" = 0 ]; then
    echo "The ST models are licensed by STMicroelectronics under SLA0044:"
    echo "  https://github.com/STMicroelectronics/stm32ai-modelzoo/blob/main/object_detection/LICENSE.md"
    echo "Re-run with --accept-st-license (ST detectors), --ocr (PP-OCRv4, Apache-2.0),"
    echo "--internvl (InternVL3.5-1B GGUF, Apache-2.0), --asr (zipformer 14M, Apache-2.0)"
    echo "and/or --tts (VITS zh fanchen-C, Apache-2.0)."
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

if [ "$asr" = 1 ]; then
    # Streaming zipformer 14M (Chinese + English), the same family as the
    # Android voice recognizer. HF_ENDPOINT can point at a mirror.
    base="${HF_ENDPOINT:-https://huggingface.co}/csukuangfj/sherpa-onnx-streaming-zipformer-zh-14M-2023-02-23/resolve/main"
    mkdir -p "$dir/asr"
    fetch asr/encoder-epoch-99-avg-1.int8.onnx "$base/encoder-epoch-99-avg-1.int8.onnx" \
        1c556ea57cec304e55ec4b72e52c1cc098bb01476ed7d90f3de939fe126487b1
    fetch asr/decoder-epoch-99-avg-1.onnx "$base/decoder-epoch-99-avg-1.onnx" \
        5ee0f03a2768ff1d5c83ef3a493243c7935d316cd41280037b14783a3467cc78
    fetch asr/joiner-epoch-99-avg-1.int8.onnx "$base/joiner-epoch-99-avg-1.int8.onnx" \
        a7cf9d82757bdcf786059454495a9ca95e4bd7347f72473fc08d794475c36169
    fetch asr/tokens.txt "$base/tokens.txt" \
        8b294db9045d6e5f94647f4c1eec1af4da143a75053c399611444b378ff966ac
fi

if [ "$tts" = 1 ]; then
    # VITS Chinese female voice (fanchen-C), single ONNX + lexicon + tokens +
    # text-normalization FSTs. HF_ENDPOINT can point at a mirror.
    base="${HF_ENDPOINT:-https://huggingface.co}/csukuangfj/vits-zh-hf-fanchen-C/resolve/main"
    mkdir -p "$dir/tts"
    fetch tts/vits-zh-hf-fanchen-C.onnx "$base/vits-zh-hf-fanchen-C.onnx" \
        77c4bf60602d7d83f0e320063d15655e3bfc51d25b728d727203cd13e77521ab
    fetch tts/lexicon.txt "$base/lexicon.txt" \
        9af2824e49e731bf615927c768fdc36bbbe894cac57d8e0088d9c94331b07320
    fetch tts/tokens.txt "$base/tokens.txt" \
        34b035b9aeb070df6188b022f29c00e0e142c7ade9f25611ced65db5e9cc8402
    fetch tts/date.fst "$base/date.fst" \
        eb8aa079ae3cb81d8f4404992f39d61a0cb990947512b5b8d1e54d1f6980e718
    fetch tts/number.fst "$base/number.fst" \
        743f402181fcfebf76cc2f0546b71fa26476e626fbe4e460fb7b4c3a7a8bd5bd
    fetch tts/phone.fst "$base/phone.fst" \
        1ac2b6fa56b1442320c4de7db08353bab8963a2b57f365eebcdd3a2d3562f8d7
    fetch tts/new_heteronym.fst "$base/new_heteronym.fst" \
        ca14b2127e27baa571664e4bb791e143e7425f56a6bc29db08d74f97e6aa4e29
fi

echo "Models in $dir"
