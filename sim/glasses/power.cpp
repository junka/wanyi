#include "power.hpp"

#include <cstdio>

namespace agent::glasses {

PowerMeter::PowerMeter(PowerProfile profile) : profile_(profile) {
    add_rail(rail::kMcu, "MCU");
    add_rail(rail::kCamera, "相机");
    add_rail(rail::kSoc, "SoC");
    add_rail(rail::kRadio, "无线");
    add_rail(rail::kDisplay, "显示屏");
}

std::size_t PowerMeter::add_rail(const std::string& id, const std::string& name) {
    for (std::size_t i = 0; i < rails_.size(); ++i) {
        if (rails_[i].id == id) return i;
    }
    rails_.push_back({id, name.empty() ? id : name, 0.0, 0.0});
    return rails_.size() - 1;
}

bool PowerMeter::has_rail(const std::string& id) const { return find(id) != nullptr; }

const PowerMeter::RailState* PowerMeter::find(const std::string& id) const {
    for (const RailState& rail : rails_) {
        if (rail.id == id) return &rail;
    }
    return nullptr;
}

void PowerMeter::advance(SimTime now) {
    if (now <= last_) {
        return;
    }
    const double seconds = static_cast<double>(now - last_) / 1000.0;
    for (RailState& rail : rails_) {
        rail.energy_mj += rail.draw_mw * seconds;
    }
    last_ = now;
}

void PowerMeter::set(std::size_t rail, double mw, SimTime now) {
    if (rail >= rails_.size()) return;
    advance(now);
    rails_[rail].draw_mw = mw;
}

void PowerMeter::add_burst(std::size_t rail, double mw, SimTime duration_ms) {
    if (rail >= rails_.size()) return;
    rails_[rail].energy_mj += mw * static_cast<double>(duration_ms) / 1000.0;
}

double PowerMeter::energy_mwh(const std::string& id) const {
    const RailState* rail = find(id);
    return rail != nullptr ? rail->energy_mj / 3600.0 : 0.0;
}

std::vector<RailSample> PowerMeter::samples() const {
    std::vector<RailSample> out;
    out.reserve(rails_.size());
    for (const RailState& rail : rails_) {
        out.push_back({rail.id, rail.name, rail.energy_mj / 3600.0});
    }
    return out;
}

double PowerMeter::total_mwh() const {
    double total = 0;
    for (const RailState& rail : rails_) {
        total += rail.energy_mj;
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
    for (const RailState& rail : rails_) {
        std::snprintf(line, sizeof(line), "%s %.3f mWh  ", rail.name.c_str(), rail.energy_mj / 3600.0);
        out += line;
    }
    std::snprintf(line, sizeof(line), "| 平均 %.1f mW，按此续航约 %.1f 小时", average_mw(now),
                  battery_hours(now));
    out += line;
    return out;
}

}  // namespace agent::glasses
