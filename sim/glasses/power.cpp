#include "power.hpp"

#include <cstdio>

namespace agent::glasses {

const char* rail_name(Rail rail) noexcept {
    switch (rail) {
        case Rail::mcu: return "MCU";
        case Rail::camera: return "相机";
        case Rail::soc: return "SoC";
        case Rail::radio: return "无线";
        case Rail::display: return "显示屏";
    }
    return "?";
}

void PowerMeter::advance(SimTime now) {
    if (now <= last_) {
        return;
    }
    const double seconds = static_cast<double>(now - last_) / 1000.0;
    for (std::size_t i = 0; i < kRailCount; ++i) {
        energy_mj_[i] += draw_mw_[i] * seconds;
    }
    last_ = now;
}

void PowerMeter::set(Rail rail, double mw, SimTime now) {
    advance(now);
    draw_mw_[index(rail)] = mw;
}

void PowerMeter::add_burst(Rail rail, double mw, SimTime duration_ms) {
    energy_mj_[index(rail)] += mw * static_cast<double>(duration_ms) / 1000.0;
}

double PowerMeter::total_mwh() const {
    double total = 0;
    for (double mj : energy_mj_) {
        total += mj;
    }
    return total / 3600.0;
}

double PowerMeter::average_mw(SimTime now) const {
    if (now == 0) {
        return 0;
    }
    return total_mwh() * 3600.0 / (static_cast<double>(now) / 1000.0);
}

double PowerMeter::battery_hours(SimTime now) const {
    const double average = average_mw(now);
    return average > 0 ? profile_.battery_mwh / average : 0;
}

std::string PowerMeter::report(SimTime now) const {
    char line[160];
    std::string out;
    for (std::size_t i = 0; i < kRailCount; ++i) {
        std::snprintf(line, sizeof(line), "%s %.3f mWh  ", rail_name(static_cast<Rail>(i)),
                      energy_mj_[i] / 3600.0);
        out += line;
    }
    std::snprintf(line, sizeof(line), "| 平均 %.1f mW，按此续航约 %.1f 小时", average_mw(now),
                  battery_hours(now));
    out += line;
    return out;
}

}  // namespace agent::glasses
