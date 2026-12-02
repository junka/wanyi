#include "devices.hpp"

#include <algorithm>
#include <cmath>

namespace agent::glasses {

// Speech at about 5.5 CJK characters a second (Mandarin TTS, the pace the
// sample apps read at), at least 0.4 s so a short "好" still costs a burst.
SimTime utterance_ms(const std::string& text) noexcept {
    // Count UTF-8 code points, not bytes: one CJK character is three bytes.
    std::size_t characters = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++characters;
    }
    if (characters == 0) return 0;
    const double seconds = static_cast<double>(characters) / 5.5;
    const double ms = std::max(400.0, seconds * 1000.0);
    return static_cast<SimTime>(std::llround(ms));
}

void Speaker::account_power(PowerMeter* meter, double amp_mw) {
    power_ = meter;
    amp_mw_ = amp_mw;
}

void Speaker::say(SimTime t, const std::string& text) {
    spoken_.push_back(text);
    if (observer_) {
        observer_(t, text);
    }
    if (log_) {
        log_(t, "扬声器", text);
    }
    // The amplifier's burst goes on its own rail, which appears in the
    // report and the viewer the first time anything is said.
    if (power_ != nullptr && amp_mw_ > 0.0) {
        const SimTime ms = utterance_ms(text);
        if (ms > 0) {
            power_->add_rail("amp", "功放");
            power_->add_burst("amp", amp_mw_, ms);
        }
    }
}

void HapticMotor::pulse(SimTime t) {
    ++pulses_;
    if (log_) {
        log_(t, "MCU", "振动");
    }
}

}  // namespace agent::glasses
