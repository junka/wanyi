#include "vlm_prompts.hpp"

#include "scene_taxonomy.hpp"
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
    {VlmTask::ask, "ask", "【回答】根据画面回答问题。", 9, 1},
    {VlmTask::describe, "describe", "【描述】用一句话说出画面里对佩戴者最重要的东西。", 15, 1},
    {VlmTask::road, "road",
     "【路况】这是佩戴者前方的道路。用一句话提醒他此刻最该注意什么"
     "（行人、车辆、路障、路口），看不清就说看不清。",
     44, 1},
    {VlmTask::motion, "motion",
     "【变化】第一张是 1 秒前的画面，第二张是现在的画面。"
     "说出这 1 秒里什么在动、往哪个方向；没有明显变化就回答“无变化”。",
     44, 2},
    {VlmTask::translate, "translate", "【翻译】把画面里的外文翻译成中文，只输出译文。", 18, 1},
    // Texts generated from the taxonomy (scene_taxonomy.cpp); fixed per domain.
    {VlmTask::classify_domain, "classify_domain", "", 0, 1},
    {VlmTask::classify_kind, "classify_kind", "", 0, 1},
};

constexpr std::uint32_t kQuestionPrefixTokens = 3;  // "\n问题："
constexpr std::uint32_t kOcrPrefixTokens = 5;       // "\n识别到的文字："

bool starts_with(const char* s, const char* prefix) {
    return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

bool mentions_motion(const char* text) {
    static const char* const kWords[] = {"在动", "动了", "靠近", "过来", "变化", "移动", "走近",
                                         "moving", "coming", "approach"};
    for (const char* w : kWords) {
        if (std::strstr(text, w) != nullptr) return true;
    }
    return false;
}

const char* skip_spaces(const char* s) {
    while (*s == ' ') ++s;
    return s;
}

}  // namespace

VlmPlan plan_text(const char* event_text);

const char* vlm_system_prompt() { return kSystem; }

const VlmTemplate& vlm_template(VlmTask task) { return kTemplates[static_cast<int>(task)]; }

const char* vlm_task_name(VlmTask task) { return vlm_template(task).name; }

VlmPlan plan_vlm(const char* event_text) {
    VlmPlan plan = plan_text(event_text);
    if (plan.template_tokens == 0) {
        plan.template_id = static_cast<std::uint32_t>(plan.task);
        plan.template_tokens = vlm_template(plan.task).tokens;
    }
    return plan;
}

VlmPlan plan_from_task(VlmTask task) {
    VlmPlan plan;
    plan.task = task;
    plan.template_id = static_cast<std::uint32_t>(task);
    plan.template_tokens = vlm_template(task).tokens;
    plan.after = vlm_template(task).text;
    return plan;
}

VlmPlan plan_text(const char* event_text) {
    VlmPlan plan;
    const char* text = event_text != nullptr ? event_text : "";
    // "[分类] 大类" / "[分类] 小类 <domain id>": the taxonomy's questions.
    if (starts_with(text, "[分类]")) {
        const std::string rest = skip_spaces(text + std::strlen("[分类]"));
        SceneDomain domain = SceneDomain::unknown;
        const std::size_t space = rest.find(' ');
        if (space != std::string::npos && parse_domain(rest.substr(space + 1), domain)) {
            plan.task = VlmTask::classify_kind;
            plan.after = kind_prompt(domain);
            plan.schema = kind_schema(domain);
            plan.template_id = 200 + static_cast<std::uint32_t>(domain);
        } else {
            plan.task = VlmTask::classify_domain;
            plan.after = domain_prompt();
            plan.schema = domain_schema();
            plan.template_id = 100;
        }
        plan.template_tokens = estimate_tokens(plan.after.c_str());
        return plan;
    }
    if (starts_with(text, "[场景]")) {
        plan.task = VlmTask::describe;
        plan.after = vlm_template(plan.task).text;
        return plan;
    }
    if (starts_with(text, "[道路]")) {
        plan.task = VlmTask::road;
        plan.after = vlm_template(plan.task).text;
        const char* rest = skip_spaces(text + std::strlen("[道路]"));
        if (*rest != '\0') {
            plan.after += std::string("\n问题：") + rest;
            plan.question_tokens = kQuestionPrefixTokens + estimate_tokens(rest);
            plan.input_bytes = static_cast<std::uint32_t>(std::strlen(rest));
        }
        return plan;
    }
    if (starts_with(text, "[翻译]")) {
        plan.task = VlmTask::translate;
        const char* ocr = skip_spaces(text + std::strlen("[翻译]"));
        plan.after = vlm_template(plan.task).text;
        if (*ocr != '\0') {
            plan.after += std::string("\n识别到的文字：") + ocr;
            plan.question_tokens = kOcrPrefixTokens + estimate_tokens(ocr);
            plan.input_bytes = static_cast<std::uint32_t>(std::strlen(ocr));
        }
        return plan;
    }
    // "[语音] ..." and other source tags are not part of the question.
    if (text[0] == '[') {
        const char* close = std::strchr(text, ']');
        if (close != nullptr) text = close + 1;
    }
    text = skip_spaces(text);
    plan.task = mentions_motion(text) ? VlmTask::motion : VlmTask::ask;
    plan.after = vlm_template(plan.task).text;
    if (*text != '\0') {
        plan.after += std::string("\n问题：") + text;
        plan.question_tokens = kQuestionPrefixTokens + estimate_tokens(text);
        plan.input_bytes = static_cast<std::uint32_t>(std::strlen(text));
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
    const bool cached = vit_cached(frame);
    remember(frame);
    if (cached) return 0;
    ++vit_runs_;
    return timing_.vit_ms;
}

VlmCost VlmCacheModel::admit(VlmTask task, const std::vector<std::uint32_t>& frames,
                             std::uint32_t question_tokens) {
    VlmPlan plan;
    plan.task = task;
    plan.template_id = static_cast<std::uint32_t>(task);
    plan.template_tokens = vlm_template(task).tokens;
    plan.question_tokens = question_tokens;
    return admit(plan, frames);
}

VlmCost VlmCacheModel::admit(const VlmPlan& plan, const std::vector<std::uint32_t>& frames) {
    using Kind = Segment::Kind;
    const VlmTask task = plan.task;
    const std::uint32_t question_tokens = plan.question_tokens;
    std::vector<Segment> prompt;
    prompt.push_back({Kind::system, 0, kVlmSystemTokens});
    for (std::uint32_t f : frames) prompt.push_back({Kind::image, f, kVlmImageTokens});
    prompt.push_back({Kind::task, plan.template_id, plan.template_tokens});
    // A question is never reused (its text differs, and the tail follows it).
    prompt.push_back({Kind::question, UINT32_MAX, question_tokens + kVlmTailTokens});

    // Longest common prefix with the slot; the boot-time snapshot always
    // covers the system prompt.
    std::size_t common = 0;
    while (common < prompt.size() && common < slot_.size() && prompt[common] == slot_[common] &&
           prompt[common].kind != Kind::question) {
        ++common;
    }
    common = std::max<std::size_t>(common, 1);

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

}  // namespace agent::glasses
