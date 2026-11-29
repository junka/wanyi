#pragma once

// Output devices and the simulator log. The display panel hangs off the MCU
// (it stays on while the SoC sleeps); the speaker belongs to the SoC.

#include "ipc.hpp"
#include "sim_types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace agent::glasses {

// One log line: virtual time, a tag (MCU, SoC, IPC, 显示, ...) and the text.
using LogSink = std::function<void(SimTime t, const char* tag, const std::string& text)>;

struct ShownLine {
    SimTime t = 0;
    Core source = Core::mcu;
    std::string text;
};

class Display {
public:
    explicit Display(LogSink log) : log_(std::move(log)) {}
    using Observer = std::function<void(const ShownLine&)>;
    void set_observer(Observer observer) { observer_ = std::move(observer); }
    void show(SimTime t, Core source, const std::string& text) {
        lines_.push_back({t, source, text});
        if (observer_) {
            observer_(lines_.back());
        }
        if (log_) {
            log_(t, source == Core::mcu ? "显示·MCU" : "显示·SoC", text);
        }
    }
    const std::vector<ShownLine>& lines() const { return lines_; }

private:
    LogSink log_;
    Observer observer_;
    std::vector<ShownLine> lines_;
};

class Speaker {
public:
    explicit Speaker(LogSink log) : log_(std::move(log)) {}
    using Observer = std::function<void(SimTime, const std::string&)>;
    void set_observer(Observer observer) { observer_ = std::move(observer); }
    void say(SimTime t, const std::string& text) {
        spoken_.push_back(text);
        if (observer_) {
            observer_(t, text);
        }
        if (log_) {
            log_(t, "扬声器", text);
        }
    }
    const std::vector<std::string>& spoken() const { return spoken_; }

private:
    LogSink log_;
    Observer observer_;
    std::vector<std::string> spoken_;
};

}  // namespace agent::glasses
