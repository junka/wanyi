#include "scenario.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

std::string trim(const std::string& text) {
    const std::size_t begin = text.find_first_not_of(" \t\r");
    if (begin == std::string::npos) {
        return {};
    }
    const std::size_t end = text.find_last_not_of(" \t\r");
    return text.substr(begin, end - begin + 1);
}

bool known_command(const std::string& command) {
    return command == "scene" || command == "wake" || command == "say" || command == "tap" ||
           command == "fall" || command == "end" || command == "motion" || command == "imu_fall" ||
           command == "wear" || command == "sound" || command == "ambient" || command == "head" ||
           command == "notify" || command == "call" || command == "clock" || command == "phone_ble" || command == "swipe" || command == "ui_demo" ||
           command == "workout";
}

}  // namespace

bool parse_duration(const std::string& text, SimTime& ms) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || value < 0) {
        return false;
    }
    const std::string unit(end);
    double scale = 1000.0;
    if (unit == "ms") {
        scale = 1.0;
    } else if (unit != "s" && !unit.empty()) {
        return false;
    }
    ms = static_cast<SimTime>(value * scale + 0.5);
    return true;
}

bool parse_scenario(const std::string& text, Scenario& scenario, std::string& error,
                    const ScenarioCommandFilter& accept) {
    scenario = Scenario{};
    std::istringstream in(text);
    std::string raw;
    int line_no = 0;
    SimTime previous = 0;
    while (std::getline(in, raw)) {
        ++line_no;
        const std::size_t hash = raw.find('#');
        const std::string line = trim(hash == std::string::npos ? raw : raw.substr(0, hash));
        if (line.empty()) {
            continue;
        }
        std::istringstream fields(line);
        std::string when;
        ScenarioStep step;
        fields >> when >> step.command;
        std::getline(fields, step.args);
        step.args = trim(step.args);
        step.line = line_no;
        SimTime offset = 0;
        const bool relative = !when.empty() && when[0] == '+';
        if (!parse_duration(relative ? when.substr(1) : when, offset)) {
            error = "line " + std::to_string(line_no) + ": bad time '" + when + "'";
            return false;
        }
        step.t = relative ? previous + offset : offset;
        if (step.t < previous) {
            error = "line " + std::to_string(line_no) + ": time goes backwards";
            return false;
        }
        if (!known_command(step.command) && !(accept && accept(step.command))) {
            error = "line " + std::to_string(line_no) + ": unknown command '" + step.command + "'";
            return false;
        }
        if (step.command == "scene") {
            Label label;
            std::istringstream args(step.args);
            std::string name;
            args >> name;
            if (!parse_label(name, label)) {
                error = "line " + std::to_string(line_no) + ": unknown label '" + name + "'";
                return false;
            }
        }
        if (step.command == "say" && step.args.empty()) {
            error = "line " + std::to_string(line_no) + ": say needs text";
            return false;
        }
        previous = step.t;
        scenario.steps.push_back(step);
        if (step.command == "end") {
            break;
        }
    }
    scenario.end = previous;
    return true;
}

bool load_scenario(const std::string& path, Scenario& scenario, std::string& error,
                   const ScenarioCommandFilter& accept) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_scenario(buffer.str(), scenario, error, accept);
}

}  // namespace agent::glasses
