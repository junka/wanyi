#include "sim_types.hpp"

namespace agent::glasses {

const char* label_name(Label label) noexcept {
    switch (label) {
        case Label::none: return "none";
        case Label::person: return "person";
        case Label::text: return "text";
        case Label::hazard: return "hazard";
        case Label::hand_gesture: return "hand_gesture";
        case Label::object: return "object";
        case Label::road: return "road";
    }
    return "?";
}

bool parse_label(const std::string& name, Label& label) noexcept {
    for (std::size_t i = 0; i < kLabelCount; ++i) {
        const Label candidate = static_cast<Label>(i);
        if (name == label_name(candidate)) {
            label = candidate;
            return true;
        }
    }
    return false;
}

const char* reason_name(TriggerReason reason) noexcept {
    switch (reason) {
        case TriggerReason::perception: return "perception";
        case TriggerReason::wake_word: return "wake_word";
        case TriggerReason::touch: return "touch";
        case TriggerReason::sensor: return "sensor";
    }
    return "?";
}

const char* escalation_name(Escalation escalation) noexcept {
    switch (escalation) {
        case Escalation::automatic: return "auto";
        case Escalation::local: return "soc";
        case Escalation::phone: return "phone";
        case Escalation::cloud: return "cloud";
    }
    return "?";
}

}  // namespace agent::glasses
