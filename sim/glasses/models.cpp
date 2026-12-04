#include "models.hpp"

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
    const Text& text = request.event.text;
    static const char* kHard[] = {"翻译", "总结", "解释", "为什么", "怎么", "计划", "写", "意思",
                                  "translate", "explain"};
    for (const char* word : kHard) {
        if (contains(text, word)) {
            return true;
        }
    }
    return text.size() > 60;
}

bool SimLocalLlm::can_answer(const InferenceRequest& request) {
    const Text& text = request.event.text;
    if (declines(request)) {
        return false;
    }
    return contains(text, "你好") || contains(text, "看到") || contains(text, "是谁") ||
           contains(text, "是什么") || contains(text, "这是") || contains(text, "[场景]");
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
