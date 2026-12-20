#pragma once

// Prompts for the SoC's vision-language model (InternVL3.5-1B) and a model
// of what the target can reuse between requests. Design: docs/soc-prompts.md.
//
// Every request has the same shape, ordered from most to least stable so the
// target can reuse the computed part of the prompt (prefix cache):
//
//   [system]      fixed, shared by all tasks, + user header  73 tokens
//   [image]...    one 448 tile each (<img> + 256 + </img>)  259 tokens each
//   [task]        fixed text per task, after the images      9-44 tokens
//   [question]    the user's words or the OCR text           varies
//   [tail]        end of turn + assistant header               5 tokens
//
// The images come before the task (InternVL's own "<image>\nquestion"
// order), so one frame serves several tasks: decide, then act on the same
// frame, reusing the image's KV (measured: 332 of ~350 tokens reused).
//
// What can be reused, and why:
//   - KV of a prompt prefix: attention is causal, so the KV of a segment
//     depends only on what comes before it. A request that starts with the
//     same segments as the last one reuses their KV (same frame, another
//     task or question: only the task text, question and tail are new). The
//     system prompt's KV is computed once at boot and kept as a snapshot.
//   - ViT output of a frame: the vision encoder sees only the image, so its
//     output (256 x 1024 after the projector, 512 KB fp16) does not depend
//     on the position in the prompt. A frame encoded a second ago (watch
//     mode, or an earlier request) is not encoded again. Its KV still has to
//     be computed at the new position: KV is position- and prefix-dependent.

#include "sim_types.hpp"

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace agent::glasses {

enum class VlmTask : std::uint8_t {
    ask,        // a question about what the wearer sees
    describe,   // "what am I looking at" (tap, scene trigger)
    road,       // the road ahead: what to watch out for (the MCU's road trigger)
    motion,     // what moved in the last second: the frame 1 s ago, then now
    translate,  // foreign text in view; the OCR result goes along as a hint
    classify_domain,  // scene domain (大类), JSON-constrained (scene_taxonomy.hpp)
    classify_kind,    // scene kind (小类) within a domain, JSON-constrained
};

struct VlmTemplate {
    VlmTask task;
    const char* name;
    const char* text;      // the task text, after the images
    std::uint16_t tokens;  // InternVL3.5 tokenizer
    std::uint8_t images;   // frames sent, oldest first
};

// Token counts measured with the InternVL3.5-1B tokenizer (llama.cpp
// /tokenize), docs/soc-prompts.md.
constexpr std::uint32_t kVlmSystemTokens = 73;  // system turn + user header
constexpr std::uint32_t kVlmImageTokens = 259;  // <img>, 256 visual tokens, </img>
constexpr std::uint32_t kVlmTailTokens = 5;     // <|im_end|>, assistant header
constexpr std::uint32_t kVlmKvBytesPerToken = 28 * 8 * 128 * 2 * 2;  // 112 KB fp16

const char* vlm_system_prompt();
const VlmTemplate& vlm_template(VlmTask task);
const char* vlm_task_name(VlmTask task);

// The task and the text after the images for an event's text: "[场景] ..."
// (a tap or scene trigger) describes, "[翻译] <OCR text>" translates, a
// question about movement compares two frames, anything else asks about
// the current frame.
struct VlmPlan {
    VlmTask task = VlmTask::ask;
    std::uint32_t template_id = 0;      // distinct per fixed task text (cache identity)
    std::uint32_t template_tokens = 0;
    std::string after;                  // task text, then the question or OCR hint
    std::uint32_t question_tokens = 0;  // what follows the task text, without the tail
    // The varying input's raw size in bytes: the question after the tag, or
    // the OCR text for translate. The vision policy bounds the small model
    // by it (sim/glasses/vision_policy.hpp).
    std::uint32_t input_bytes = 0;
    std::string schema;                 // JSON schema to constrain the reply, if any
};
VlmPlan plan_vlm(const char* event_text);
// A plan for a task with no question or OCR hint (what an app checking a
// capability asks about).
VlmPlan plan_from_task(VlmTask task);

// The target's timing figures, assumptions until measured on the AR1 (the
// split follows the compute: the 300M ViT on 1025 patches is ~0.7 TFLOP,
// the 0.44B language model ~0.9 GFLOP per prompt token).
struct VlmTargetTiming {
    SimTime fixed_ms = 30;               // request setup, sampling start
    SimTime vit_ms = 800;                // one 448 tile through ViT + projector
    double prefill_tokens_per_s = 700;   // new prompt tokens
    double decode_tokens_per_s = 20;     // reply tokens
};

struct VlmCost {
    VlmTask task = VlmTask::ask;
    std::uint32_t prompt_tokens = 0;
    std::uint32_t cached_tokens = 0;  // KV reused (snapshot or last request)
    std::uint8_t images = 0;
    std::uint8_t vit_runs = 0;        // frames encoded for this request
    std::uint8_t vit_hits = 0;        // frames whose ViT output was cached
    SimTime vit_ms = 0;
    SimTime prefill_ms = 0;
    SimTime ttft_ms = 0;              // fixed + ViT + prefill
};

// The target's caches, updated request by request in submission order.
class VlmCacheModel {
public:
    explicit VlmCacheModel(VlmTargetTiming timing = {}, std::size_t vit_entries = 2)
        : timing_(timing), vit_entries_(vit_entries) {}

    // The cost of a request on frames (sequence numbers, oldest first) and
    // the cache state after it: the slot holds this prompt's KV, encoded
    // frames enter the ViT cache.
    VlmCost admit(VlmTask task, const std::vector<std::uint32_t>& frames,
                  std::uint32_t question_tokens);
    VlmCost admit(const VlmPlan& plan, const std::vector<std::uint32_t>& frames);
    // Watch mode: put a frame's ViT output in the cache. Returns the NPU time
    // spent, 0 when the frame was already cached.
    SimTime encode(std::uint32_t frame);
    bool vit_cached(std::uint32_t frame) const;

    const VlmTargetTiming& timing() const { return timing_; }
    // Memory the caches take on the target: the system prompt's fp16 KV
    // snapshot, and the ViT entries.
    std::size_t snapshot_bytes() const { return kVlmSystemTokens * kVlmKvBytesPerToken; }
    std::size_t vit_cache_bytes() const { return vit_entries_ * 256u * 1024u * 2u; }

    std::uint32_t requests() const { return requests_; }
    std::uint64_t prompt_tokens() const { return prompt_tokens_; }
    std::uint64_t cached_tokens() const { return cached_tokens_; }
    std::uint32_t vit_runs() const { return vit_runs_; }
    std::uint32_t vit_hits() const { return vit_hits_; }

private:
    struct Segment {
        enum class Kind : std::uint8_t { system, image, task, question } kind;
        std::uint32_t id;  // frame sequence, task; questions never match
        std::uint32_t tokens;
        bool operator==(const Segment& o) const { return kind == o.kind && id == o.id; }
    };
    void remember(std::uint32_t frame);

    VlmTargetTiming timing_;
    std::size_t vit_entries_;
    std::vector<Segment> slot_;       // the prompt whose KV the slot holds
    std::deque<std::uint32_t> vit_;   // most recent last
    std::uint32_t requests_ = 0;
    std::uint64_t prompt_tokens_ = 0;
    std::uint64_t cached_tokens_ = 0;
    std::uint32_t vit_runs_ = 0;
    std::uint32_t vit_hits_ = 0;
};

}  // namespace agent::glasses
