#include "models.hpp"

#include "vision_policy.hpp"

#include <cstring>

namespace agent::glasses {
namespace {

bool contains(const Text& text, const char* needle) {
    return text.contains(needle, std::strlen(needle));
}

}  // namespace

PerceptionResult SimTinyModel::infer(const Frame& frame) {
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    std::uniform_int_distribution<int> score(0, 30);
    PerceptionResult result;
    result.frame_seq = frame.seq;
    result.t = frame.t;
    if (frame.truth.label != Label::none && unit(rng_) < config_.detect_rate) {
        result.label = frame.truth.label;
        result.score = static_cast<std::uint8_t>(65 + score(rng_));
    } else if (unit(rng_) < config_.false_positive_rate) {
        std::uniform_int_distribution<int> any(1, static_cast<int>(kLabelCount) - 1);
        result.label = static_cast<Label>(any(rng_));
        result.score = static_cast<std::uint8_t>(40 + score(rng_));
    }
    return result;
}

SceneResult SimSceneModel::analyze(const Frame& frame) {
    SceneResult result;
    result.frame_seq = frame.seq;
    result.t = frame.t;
    result.label = frame.truth.label;
    result.confidence = frame.truth.label == Label::none ? 50 : 90;
    const std::string& detail = frame.truth.detail;
    switch (frame.truth.label) {
        case Label::none:
            result.caption = "前方没有需要注意的东西";
            break;
        case Label::person:
            result.name = detail;
            result.caption = detail.empty() ? "前方有一位不认识的人" : "前方是" + detail;
            break;
        case Label::text:
            result.text = detail;
            result.caption = "看到文字：" + detail;
            result.text_at = frame.truth.at;
            result.text_x = frame.truth.x;
            result.text_y = frame.truth.y;
            break;
        case Label::hazard:
            result.caption = detail.empty() ? "前方有障碍物" : "前方危险：" + detail;
            break;
        case Label::hand_gesture:
            result.caption = detail.empty() ? "看到手势" : "看到手势：" + detail;
            break;
        case Label::object:
            // "qr:<payload>": a QR code in view (what a decoder would read).
            if (detail.rfind("qr:", 0) == 0) {
                result.qr = detail.substr(3);
                result.caption = "看到一个二维码";
            } else {
                result.caption = detail.empty() ? "看到一个物体" : "看到" + detail;
            }
            break;
        case Label::road:
            result.caption = detail.empty() ? "前方是道路" : "前方道路：" + detail;
            break;
    }
    return result;
}

bool SimLocalLlm::declines(const InferenceRequest& request) {
    // The boundary is the policy table (vision_policy.hpp), not a word list:
    // local_only and local_first stay, remote_only goes to the phone/cloud.
    const VlmPlan plan = plan_vlm(request.event.text.c_str());
    return vision_tier(plan, request) == VisionTier::remote_only;
}

bool SimLocalLlm::can_answer(const InferenceRequest& request) {
    // What the simulated keyword model itself can answer, on top of the
    // policy: it does not translate or classify; it answers greetings and
    // simple questions about the current scene.
    const VlmPlan plan = plan_vlm(request.event.text.c_str());
    const VisionTier tier = vision_tier(plan, request);
    if (tier == VisionTier::remote_only) {
        return false;
    }
    if (tier == VisionTier::local_only) {
        return plan.task != VlmTask::classify_domain && plan.task != VlmTask::classify_kind;
    }
    if (plan.task == VlmTask::translate) {
        return false;
    }
    const Text& text = request.event.text;
    return contains(text, "你好") || contains(text, "看到") || contains(text, "是谁") ||
           contains(text, "是什么") || contains(text, "这是");
}

AgentDecision SimLocalLlm::answer(const InferenceRequest& request) {
    AgentDecision decision;
    decision.kind = DecisionKind::reply;
    const Text& text = request.event.text;
    std::string reply;
    if (contains(text, "你好")) {
        reply = "你好，我在";
    } else if (contains(text, "是谁") && scene_.label == Label::person) {
        reply = scene_.name.empty() ? "我不认识这个人" : "这是" + scene_.name;
    } else if (!scene_.caption.empty()) {
        reply = scene_.caption;
    } else {
        reply = "我现在没看到什么特别的";
    }
    decision.text.assign_prefix(reply.data(), reply.size());
    return decision;
}

}  // namespace agent::glasses
