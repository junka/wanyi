#pragma once

// The SoC's vision capability boundary (docs/soc-prompts.md section 8).
//
// Which vision task the small on-device model (InternVL3.5-1B) takes, and
// which belongs to the phone or the cloud, is one policy, not keyword
// guessing spread over callers. SimLocalLlm, TieredInferenceEngine and the
// cloud frame gate all consult this header.
//
// The inputs are the task plan (plan_vlm) and the request's shape: the small
// model has no memory, no tools and a 2k context, so a step continuation or
// a request carrying earlier answers is not its to answer. The output is a
// tier:
//
//   local_only   the small model does it; a failure is said plainly and is
//                never escalated (a photo caption does not get better by
//                paying a cloud call for the same frame)
//   local_first  local when it can, escalate to phone/cloud when the model
//                declines or is unavailable (a short question about the
//                frame, short foreign text)
//   remote_only  never local: multi-turn questions with context, long
//                questions, explanations/planning/long translation, the
//                motion task (measured: the 1B model answers "看不清" to
//                "is that car getting closer?")
//
// The same policy decides whether a request shown to a model carries the
// frame: fixed visual tasks and questions about the scene do; greetings
// and knowledge questions do not (they would pay for an image token for
// an answer the frame does not affect).

#include "agent/types.hpp"
#include "vlm_prompts.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace agent::glasses {

enum class VisionTier : std::uint8_t {
    local_only,
    local_first,
    remote_only,
};

inline const char* vision_tier_name(VisionTier tier) noexcept {
    switch (tier) {
        case VisionTier::local_only: return "local_only";
        case VisionTier::local_first: return "local_first";
        case VisionTier::remote_only: return "remote_only";
    }
    return "?";
}

struct VisionPolicy {
    // Longest question text (after the source tag) the small model answers;
    // measured prompt budget (docs/soc-llm.md 7.5: 2k context with room for
    // the answer).
    std::size_t max_question_bytes = 90;
    // Longest OCR text handled locally in the translate task.
    std::size_t max_translate_bytes = 90;
};

inline VisionPolicy default_vision_policy() noexcept { return VisionPolicy{}; }

namespace vision_detail {

inline bool has_word(const char* text, const char* const* words, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (std::strstr(text, words[i]) != nullptr) return true;
    }
    return false;
}

inline const char* skip_source_tag(const char* text) noexcept {
    if (text == nullptr) return "";
    if (text[0] == '[') {
        const char* close = std::strchr(text, ']');
        if (close != nullptr) text = close + 1;
    }
    while (*text == ' ') ++text;
    return text;
}

// Greetings and small talk: the simulated keyword model answers them; the
// frame does not help.
inline bool is_greeting(const char* text) noexcept {
    static const char* const kWords[] = {"你好", "在吗", "谢谢", "好的", "再见", "hello", "hi"};
    return has_word(text, kWords, sizeof(kWords) / sizeof(kWords[0]));
}

// Questions answered from knowledge or a remote model, not from the frame
// (the old SimLocalLlm::declines list, kept as the policy's explicit list).
inline bool is_knowledge_question(const char* text) noexcept {
    static const char* const kWords[] = {"翻译", "总结", "解释", "为什么", "怎么", "计划",
                                         "写",   "意思", "天气", "新闻", "几点", "时间",
                                         "提醒", "日程", "translate", "explain"};
    return has_word(text, kWords, sizeof(kWords) / sizeof(kWords[0]));
}

}  // namespace vision_detail

// True when a plain (untagged) question asks about what the wearer sees.
inline bool vision_ask_is_about_scene(const char* event_text) noexcept {
    const char* text = vision_detail::skip_source_tag(event_text);
    if (*text == '\0') return false;
    if (vision_detail::is_greeting(text)) return false;
    if (vision_detail::is_knowledge_question(text)) return false;
    return true;
}

// The policy decision for one request.
inline VisionTier vision_tier(const VlmPlan& plan, const InferenceRequest& request,
                              const VisionPolicy& policy = default_vision_policy()) noexcept {
    // A tool-step continuation belongs to the tier that started the turn:
    // the small model runs no tools (docs/soc-prompts.md, section 1).
    if (request.steps.count != 0) {
        return VisionTier::remote_only;
    }
    switch (plan.task) {
        case VlmTask::describe:
        case VlmTask::road:
        case VlmTask::classify_domain:
        case VlmTask::classify_kind:
            return VisionTier::local_only;
        case VlmTask::translate:
            if (plan.input_bytes > policy.max_translate_bytes) {
                return VisionTier::remote_only;
            }
            return VisionTier::local_first;
        case VlmTask::motion:
            // Measured: the 1B model answers "看不清" to movement questions
            // (docs/soc-prompts.md 4.3); comparing frames is a detector,
            // feature or remote-model job.
            return VisionTier::remote_only;
        case VlmTask::ask:
            break;
    }
    const char* text = request.event.text.c_str();
    const char* question = vision_detail::skip_source_tag(text);
    if (*question == '\0') {
        return VisionTier::remote_only;
    }
    if (vision_detail::is_greeting(question)) {
        return VisionTier::local_first;
    }
    if (vision_detail::is_knowledge_question(question)) {
        return VisionTier::remote_only;
    }
    if (plan.input_bytes > policy.max_question_bytes) {
        return VisionTier::remote_only;
    }
    return VisionTier::local_first;
}

// Where a fixed visual task should be looked at. The same capability table
// and the same remote preference (prefer_phone) decide for apps and for the
// router: local when a real local model may take it, otherwise the reachable
// remote sides in the preferred order. A SoC direct cloud is therefore the
// fallback when the phone is away, unless the device prefers the cloud.
enum class VisionSide : std::uint8_t { none, local, phone, cloud };

inline const char* vision_side_name(VisionSide side) noexcept {
    switch (side) {
        case VisionSide::none: return "none";
        case VisionSide::local: return "local";
        case VisionSide::phone: return "phone";
        case VisionSide::cloud: return "cloud";
    }
    return "?";
}

inline VisionSide vision_side_for(VlmTask task, bool has_local_model, bool has_phone,
                                  bool has_cloud_model, bool prefer_phone,
                                  const VisionPolicy& policy = default_vision_policy()) noexcept {
    // A plain question depends on its text (greeting, knowledge question),
    // so it is not decided from the task alone: the router asks the policy
    // with the request text.
    if (task == VlmTask::ask) {
        return VisionSide::none;
    }
    if (has_local_model &&
        vision_tier(plan_from_task(task), InferenceRequest{}, policy) != VisionTier::remote_only) {
        return VisionSide::local;
    }
    if (prefer_phone) {
        if (has_phone) return VisionSide::phone;
        if (has_cloud_model) return VisionSide::cloud;
    } else {
        if (has_cloud_model) return VisionSide::cloud;
        if (has_phone) return VisionSide::phone;
    }
    return VisionSide::none;
}

// Whether the device can take this task over the frame on the given side:
// local (a real SoC VLM runs, and the policy allows local) or cloud (a
// cloud model the SoC reaches directly, and the policy does not say the
// small model alone owns it). Apps ask this instead of "is there a model".
inline bool vision_can_take(VlmTask task, bool has_local_model, bool has_cloud_model,
                            const VisionPolicy& policy = default_vision_policy()) noexcept {
    return vision_side_for(task, has_local_model, false, has_cloud_model, false, policy) !=
           VisionSide::none;
}

// Whether a request shown to a vision model carries the frame. Fixed visual
// tasks and questions about the scene do; greetings and knowledge questions
// do not.
inline bool vision_shows_frame(const VlmPlan& plan, const char* event_text) noexcept {
    switch (plan.task) {
        case VlmTask::describe:
        case VlmTask::road:
        case VlmTask::translate:
        case VlmTask::motion:
        case VlmTask::classify_domain:
        case VlmTask::classify_kind:
            return true;
        case VlmTask::ask:
            return vision_ask_is_about_scene(event_text);
    }
    return false;
}

}  // namespace agent::glasses
