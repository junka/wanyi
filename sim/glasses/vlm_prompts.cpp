#include "vlm_prompts.hpp"

#include "tiered_inference.hpp"

#include <algorithm>
#include <cstring>

namespace agent::glasses {
namespace {

// One system prompt for every task: it is the first cached segment, so it
// must not change between tasks or requests (no time, no memory, no names).
constexpr const char* kSystem =
    "你是智能眼镜上的视觉助手。图片是佩戴者眼前的画面，画面里的手和车把属于佩戴者自己。"
    "只根据图片回答，看不清就说看不清，不要编造。"
    "必须用简体中文回答，一两句话，不超过 30 个字，不要用英文和 Markdown。";

constexpr VlmTemplate kTemplates[] = {
    {VlmTask::ask, "ask", "【回答】根据画面回答问题。", 11, 1},
    {VlmTask::describe, "describe", "【描述】用一句话说出画面里对佩戴者最重要的东西。", 17, 1},
    {VlmTask::motion, "motion",
     "【变化】第一张是 1 秒前的画面，第二张是现在的画面。"
     "说出这 1 秒里什么在动、往哪个方向；没有明显变化就回答“无变化”。",
     46, 2},
};

bool starts_with(const char* s, const char* prefix) {
    return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

bool mentions_motion(const char* text) {
    static const char* const kWords[] = {"动", "靠近", "过来", "变化", "移动", "走近", "开过来",
                                         "moving", "coming", "approach"};
    for (const char* w : kWords) {
        if (std::strstr(text, w) != nullptr) return true;
    }
    return false;
}

}  // namespace

const char* vlm_system_prompt() { return kSystem; }

const VlmTemplate& vlm_template(VlmTask task) { return kTemplates[static_cast<int>(task)]; }

const char* vlm_task_name(VlmTask task) { return vlm_template(task).name; }

VlmPlan plan_vlm(const char* event_text) {
    VlmPlan plan;
    const char* text = event_text != nullptr ? event_text : "";
    std::string question;
    if (starts_with(text, "[场景]")) {
        plan.task = VlmTask::describe;
    } else {
        // "[语音] ..." and other source tags are not part of the question.
        if (text[0] == '[') {
            const char* close = std::strchr(text, ']');
            if (close != nullptr) text = close + 1;
        }
        while (*text == ' ') ++text;
        question = text;
        plan.task = mentions_motion(text) ? VlmTask::motion : VlmTask::ask;
    }
    plan.before = vlm_template(plan.task).text;
    if (!question.empty()) {
        plan.after = "问题：" + question;
        plan.question_tokens = 2 + estimate_tokens(question.c_str());
    }
    return plan;
}

bool VlmCacheModel::vit_cached(std::uint32_t frame) const {
    return std::find(vit_.begin(), vit_.end(), frame) != vit_.end();
}

void VlmCacheModel::remember(std::uint32_t frame) {
    auto it = std::find(vit_.begin(), vit_.end(), frame);
    if (it != vit_.end()) vit_.erase(it);
    vit_.push_back(frame);
    while (vit_.size() > vit_entries_) vit_.pop_front();
}

SimTime VlmCacheModel::encode(std::uint32_t frame) {
    if (vit_cached(frame)) {
        remember(frame);
        return 0;
    }
    remember(frame);
    ++vit_runs_;
    return timing_.vit_ms;
}

VlmCost VlmCacheModel::admit(VlmTask task, const std::vector<std::uint32_t>& frames,
                             std::uint32_t question_tokens) {
    using Kind = Segment::Kind;
    std::vector<Segment> prompt;
    prompt.push_back({Kind::system, 0, kVlmSystemTokens});
    prompt.push_back({Kind::task, static_cast<std::uint32_t>(task), vlm_template(task).tokens});
    for (std::uint32_t f : frames) prompt.push_back({Kind::image, f, kVlmImageTokens});
    // A question is never reused (its text differs, and the tail follows it).
    prompt.push_back({Kind::question, UINT32_MAX, question_tokens + kVlmTailTokens});

    // Longest common prefix with the slot; the boot-time snapshots always
    // cover system + template.
    std::size_t common = 0;
    while (common < prompt.size() && common < slot_.size() && prompt[common] == slot_[common] &&
           prompt[common].kind != Kind::question) {
        ++common;
    }
    common = std::max<std::size_t>(common, 2);

    VlmCost cost;
    cost.task = task;
    cost.images = static_cast<std::uint8_t>(frames.size());
    for (std::size_t i = 0; i < prompt.size(); ++i) {
        cost.prompt_tokens += prompt[i].tokens;
        if (i < common) {
            cost.cached_tokens += prompt[i].tokens;
        } else if (prompt[i].kind == Kind::image) {
            // KV must be computed here; the ViT output may be cached.
            if (vit_cached(prompt[i].id)) {
                ++cost.vit_hits;
            } else {
                ++cost.vit_runs;
            }
            remember(prompt[i].id);
        }
    }
    const std::uint32_t fresh = cost.prompt_tokens - cost.cached_tokens;
    cost.vit_ms = static_cast<SimTime>(cost.vit_runs) * timing_.vit_ms;
    cost.prefill_ms = static_cast<SimTime>(1000.0 * fresh / timing_.prefill_tokens_per_s);
    cost.ttft_ms = timing_.fixed_ms + cost.vit_ms + cost.prefill_ms;

    slot_ = prompt;
    ++requests_;
    prompt_tokens_ += cost.prompt_tokens;
    cached_tokens_ += cost.cached_tokens;
    vit_runs_ += cost.vit_runs;
    vit_hits_ += cost.vit_hits;
    return cost;
}

std::size_t VlmCacheModel::snapshot_bytes() const {
    std::size_t tokens = 0;
    for (const VlmTemplate& t : kTemplates) tokens += kVlmSystemTokens + t.tokens;
    return tokens * kVlmKvBytesPerToken;
}

}  // namespace agent::glasses
