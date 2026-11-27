#pragma once

#include "agent/platform.hpp"

namespace agent {

class BasicSensorRules final : public IRuleEngine {
public:
    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override;
};

}  // namespace agent
