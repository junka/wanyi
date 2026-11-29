#!/usr/bin/env python3
"""Memory of small vision-language models on the glasses SoC (docs/soc-llm.md).

Parameters are counted from each model's own safetensors headers (HTTP range
requests, no weights downloaded) and split into vision tower + projector,
embedding / LM head and text body; the KV cache comes from config.json,
counting only full-attention layers (Qwen3.5 and LFM2 are hybrids).

    python3 sim/tools/vlm_budget.py [--ctx 2048] [--image 448] [--chunk 256]

Activations are not a flat reserve: runtimes plan buffers by tensor
lifetime, so the peak is the largest set of tensors alive at once (16-bit
activations), taken over the stages, which run one after another:
  decode   residual + MLP gate/up + the logits over the whole vocabulary;
  prefill  one chunk of tokens: residual, MLP gate/up, attention scores of
           the chunk;
  vision   the ViT over (image / patch)^2 patches, attention scores
           materialized (no tiling; tiled kernels need less).
A separate fixed reserve covers runtime libraries, tokenizer and buffers.
"""
import argparse
import json
import struct
import urllib.request

UA = {"User-Agent": "wanyi-glasses-sim/1.0"}
MODELS = [
    "Qwen/Qwen3.5-0.8B",
    "Qwen/Qwen3-VL-2B-Instruct",
    "OpenGVLab/InternVL3_5-1B",
    "HuggingFaceTB/SmolVLM2-500M-Video-Instruct",
    "LiquidAI/LFM2-VL-450M",
]
VISION_KEYS = ("visual", "vision", "vit.", "mlp1", "multi_modal_projector", "connector")
EMBED_KEYS = ("embed_tokens", "tok_embeddings", "lm_head")


def fetch(url, headers=None):
    req = urllib.request.Request(url, headers={**UA, **(headers or {})})
    return urllib.request.urlopen(req, timeout=60).read()


def tensors(repo):
    base = f"https://huggingface.co/{repo}/resolve/main/"
    try:
        index = json.loads(fetch(base + "model.safetensors.index.json"))
        files = sorted(set(index["weight_map"].values()))
    except Exception:
        files = ["model.safetensors"]
    out = {}
    for name in files:
        size = struct.unpack("<Q", fetch(base + name, {"Range": "bytes=0-7"}))[0]
        header = json.loads(fetch(base + name, {"Range": f"bytes=8-{7 + size}"}))
        header.pop("__metadata__", None)
        out.update(header)
    return out


def count(ts, pred):
    total = 0
    for key, value in ts.items():
        if pred(key):
            n = 1
            for d in value["shape"]:
                n *= d
            total += n
    return total


def activation_peak(cfg, image, chunk):
    tc = cfg.get("text_config") or cfg.get("llm_config") or cfg
    vc = cfg.get("vision_config") or {}
    h = tc["hidden_size"]
    inter = tc["intermediate_size"]
    heads = tc["num_attention_heads"]
    vocab = tc["vocab_size"]
    decode = h * 2 * 2 + 2 * inter * 2 + vocab * 4          # fp32 logits
    prefill = chunk * h * 2 * 2 + 2 * chunk * inter * 2 + heads * chunk * chunk * 2
    vision = 0
    patch = vc.get("patch_size")
    vh = vc.get("hidden_size")
    if patch and vh:
        p = (image // patch) ** 2
        vi = vc.get("intermediate_size") or 4 * vh
        vheads = vc.get("num_heads") or vc.get("num_attention_heads") or max(1, vh // 64)
        vision = p * vh * 2 * 2 + p * vi * 2 + vheads * p * p * 2
    return max(decode, prefill, vision), decode, prefill, vision


def kv_bytes_per_token(cfg):
    tc = cfg.get("text_config") or cfg.get("llm_config") or cfg
    layers = tc["num_hidden_layers"]
    kv = tc.get("num_key_value_heads") or tc["num_attention_heads"]
    hd = tc.get("head_dim") or tc["hidden_size"] // tc["num_attention_heads"]
    full = layers
    if tc.get("layer_types"):
        full = sum(1 for t in tc["layer_types"] if t in ("full_attention", "attention"))
    if tc.get("full_attn_idxs") is not None:
        full = len(tc["full_attn_idxs"])
    # Linear-attention layers keep a fixed state: heads x key_dim x value_dim.
    linear = layers - full if tc.get("linear_num_value_heads") else 0
    state = linear * tc.get("linear_num_value_heads", 0) * tc.get("linear_key_head_dim", 0) * \
        tc.get("linear_value_head_dim", 0) * 2
    return 2 * full * kv * hd * 2, state, full, layers


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ctx", type=int, default=2048)
    ap.add_argument("--image", type=int, default=448, help="image side in pixels")
    ap.add_argument("--chunk", type=int, default=256, help="prefill chunk in tokens")
    ap.add_argument("--runtime-mb", type=float, default=30, help="libraries, tokenizer, buffers")
    ap.add_argument("--models", default=",".join(MODELS), help="comma-separated Hugging Face repos")
    args = ap.parse_args()
    mib = 2 ** 20
    print(f"| 模型 | 总参数（视觉/词表/语言主体） | 全注意力层 | int8 权重 | KV+状态 @{args.ctx} | 激活峰值（生成/预填充/ViT） | int8 合计 | W4A16 合计 | int8 生成 @10/15/25 GB/s |")
    print("| --- | --- | --- | --- | --- | --- | --- | --- | --- |")
    for repo in args.models.split(","):
        ts = tensors(repo)
        cfg = json.loads(fetch(f"https://huggingface.co/{repo}/resolve/main/config.json"))
        total = count(ts, lambda k: True)
        vision = count(ts, lambda k: any(x in k for x in VISION_KEYS))
        embed = count(ts, lambda k: any(x in k for x in EMBED_KEYS))
        body = total - vision - embed
        kv_tok, state, full, layers = kv_bytes_per_token(cfg)
        cache = kv_tok * args.ctx + state
        peak, dec, pre, vis = activation_peak(cfg, args.image, args.chunk)
        runtime = peak + args.runtime_mb * mib
        int8 = total + cache + runtime
        w4 = body * 0.5 + embed + vision + cache + runtime  # int8 vision + embedding
        read = body + embed                                  # bytes read per token (int8)
        speeds = "/".join(f"{bw * 1e9 / read:.0f}" for bw in (10, 15, 25))
        print(f"| {repo.split('/')[1]} | {total / 1e6:.0f}M（{vision / 1e6:.0f}/{embed / 1e6:.0f}/{body / 1e6:.0f}） | "
              f"{full}/{layers} | {total / mib:.0f} MiB | {cache / mib:.0f} MiB | "
              f"{peak / mib:.0f} MiB（{dec / mib:.1f}/{pre / mib:.1f}/{vis / mib:.1f}） | "
              f"{int8 / mib:.0f} MiB | {w4 / mib:.0f} MiB | {speeds} tok/s |")


if __name__ == "__main__":
    main()
