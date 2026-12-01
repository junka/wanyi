#pragma once

// Scenario scripts: a timeline of what happens around the wearer.
//
//   # time  command  arguments
//   0       scene    none
//   2s      scene    person 张三
//   +3s     scene    text Exit 出口
//   +2s     say      这段英文是什么意思
//   12s     tap
//   15s     fall
//   20s     end
//
// Times are absolute (2s, 1500ms, 2.5s) or relative to the previous line
// (+3s). Commands: scene <label> [detail], wake, say <text>, tap, fall, end.

#include "sim_types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace agent::glasses {

struct ScenarioStep {
    SimTime t = 0;
    std::string command;
    std::string args;  // The rest of the line.
    int line = 0;
};

struct Scenario {
    std::vector<ScenarioStep> steps;
    SimTime end = 0;  // Time of "end", or of the last step.
};

// Commands the parser itself handles. Any other command is accepted as a
// sensor's own ("temperature set 36.5"): a sensor plug-in (sensors.hpp)
// dispatches it at run time, so the parser cannot know its name up front.
using ScenarioCommandFilter = std::function<bool(const std::string& command)>;

// Parses a whole script; on error returns false with "line N: why". With no
// filter, only the built-in commands are accepted.
bool parse_scenario(const std::string& text, Scenario& scenario, std::string& error,
                    const ScenarioCommandFilter& accept = nullptr);
bool load_scenario(const std::string& path, Scenario& scenario, std::string& error,
                   const ScenarioCommandFilter& accept = nullptr);
// "2s", "1500ms", "2.5s", "3" (seconds). False when malformed.
bool parse_duration(const std::string& text, SimTime& ms);

}  // namespace agent::glasses
