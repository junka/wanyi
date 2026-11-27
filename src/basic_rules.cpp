#include "agent/basic_rules.hpp"

namespace agent {

bool BasicSensorRules::evaluate(const AgentEvent& event, AgentDecision& decision) noexcept {
    if (event.kind != EventKind::sensor) {
        return false;
    }

    decision = AgentDecision{};
    switch (event.sensor) {
        case SensorCode::wake_word:
            decision.kind = DecisionKind::reply;
            return decision.text.assign("wake acknowledged");
        case SensorCode::gesture:
            decision.kind = DecisionKind::reply;
            return decision.text.assign("gesture recognized");
        case SensorCode::threshold:
            decision.kind = DecisionKind::call_tool;
            if (!decision.tool_name.assign("sensor_alert")) {
                return false;
            }
            return decision.tool_args.assign(event.text.c_str(), event.text.size());
        case SensorCode::none:
            return false;
    }
    return false;
}

}  // namespace agent
