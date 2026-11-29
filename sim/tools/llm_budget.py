#!/usr/bin/env python3
"""On-glass LLM budget (docs/soc-llm.md): parameters from each model's own
config.json on Hugging Face, int4 weight size, fp16 KV cache, and the
decode speed a memory-bandwidth-bound NPU can reach.

    python3 sim/tools/llm_budget.py [--ram-mb 2048] [--bw 10,15,25]

Decoding reads every weight once per token, so tokens/s <= bandwidth /
weight bytes; prefill is compute-bound and not modeled here. Activations
are the peak of live tensors (buffers reused by lifetime), plus a fixed
reserve for runtime libraries, tokenizer and buffers.
"""
import argparse
import json
import urllib.request

MODELS = [
    # (name, Hugging Face repo with a public config.json)
    ("Qwen3-0.6B", "Qwen/Qwen3-0.6B"),
    ("Llama-3.2-1B", "unsloth/Llama-3.2-1B-Instruct"),
    ("Qwen2.5-1.5B", "Qwen/Qwen2.5-1.5B-Instruct"),
    ("Qwen3-1.7B", "Qwen/Qwen3-1.7B"),
    ("Gemma-2-2B", "unsloth/gemma-2-2b-it"),
]


def config(repo):
    url = f"https://huggingface.co/{repo}/resolve/main/config.json"
    req = urllib.request.Request(url, headers={"User-Agent": "wanyi-glasses-sim/1.0"})
    return json.load(urllib.request.urlopen(req, timeout=30))


def budget(c):
    h = c["hidden_size"]
    layers = c["num_hidden_layers"]
    heads = c["num_attention_heads"]
    kv = c.get("num_key_value_heads", heads)
    hd = c.get("head_dim") or h // heads
    inter = c["intermediate_size"]
    vocab = c["vocab_size"]
    attn = h * heads * hd * 2 + h * kv * hd * 2          # q, o + k, v
    mlp = 3 * h * inter                                   # gate, up, down
    body = layers * (attn + mlp)
    embed = vocab * h
    tied = c.get("tie_word_embeddings", True) is not False
    head = 0 if tied else vocab * h
    kv_per_token = 2 * layers * kv * hd * 2               # K and V, fp16
    return body, embed + head, kv_per_token


def activation_peak(c, chunk):
    """Largest set of live 16-bit tensors (buffers reused by lifetime)."""
    h = c["hidden_size"]
    inter = c["intermediate_size"]
    heads = c["num_attention_heads"]
    decode = h * 2 * 2 + 2 * inter * 2 + c["vocab_size"] * 4   # fp32 logits
    prefill = chunk * h * 2 * 2 + 2 * chunk * inter * 2 + heads * chunk * chunk * 2
    return max(decode, prefill)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ram-mb", type=int, default=2048, help="device RAM")
    ap.add_argument("--bw", default="10,15,25", help="effective GB/s to try")
    ap.add_argument("--ctx", type=int, default=2048, help="context tokens")
    ap.add_argument("--chunk", type=int, default=256, help="prefill chunk in tokens")
    ap.add_argument("--runtime-mb", type=float, default=30, help="libraries, tokenizer, buffers")
    args = ap.parse_args()
    bws = [float(x) for x in args.bw.split(",")]
    print(f"| 模型 | 参数（主体+词表） | W4 权重（词表 8 位） | KV 缓存 @{args.ctx} | 合计 | 占 {args.ram_mb} MB | "
          + " | ".join(f"生成 @{b:g} GB/s" for b in bws) + " |")
    print("| --- | --- | --- | --- | --- | --- | " + " | ".join("---" for _ in bws) + " |")
    for name, repo in MODELS:
        c = config(repo)
        body, embed, kv_tok = budget(c)
        weights = body * 0.5 + embed * 1.0        # int4 body, int8 embedding/head
        kv = kv_tok * args.ctx
        runtime = activation_peak(c, args.chunk) + args.runtime_mb * 2**20
        total = weights + kv + runtime
        # Every token reads all weights: the body and the full LM head (the
        # embedding lookup itself touches one row, but tied weights are the head).
        read_per_token = weights
        speeds = [f"≈{b * 1e9 / read_per_token:.0f} tok/s" for b in bws]
        print(f"| {name} | {(body + embed) / 1e9:.2f}B（{body / 1e9:.2f}+{embed / 1e9:.2f}） | "
              f"{weights / 2**20:.0f} MB | {kv / 2**20:.0f} MB | {total / 2**20:.0f} MB | "
              f"{100 * total / (args.ram_mb * 2**20):.0f}% | " + " | ".join(speeds) + " |")


if __name__ == "__main__":
    main()
