#pragma once

// Energy accounting per power rail, integrated over virtual time, so app
// developers see what a trigger or an escalation costs in battery.

#include "sim_types.hpp"

#include <array>
#include <string>

namespace agent::glasses {

enum class Rail : std::uint8_t { mcu, camera, soc, radio, display };
constexpr std::size_t kRailCount = 5;
const char* rail_name(Rail rail) noexcept;

// Typical figures for a glasses-class design; tune per hardware.
struct PowerProfile {
    double mcu_idle_mw = 4.0;        // FreeRTOS tickless idle + audio front end.
    double mcu_infer_mw = 25.0;      // Extra while the tiny model runs.
    double camera_low_mw = 18.0;     // Sensor streaming, MCU tap only.
    double camera_full_mw = 70.0;    // Plus the SoC CSI receiver and ISP.
    double soc_off_mw = 0.0;
    double soc_sleep_mw = 3.0;       // Suspend to RAM.
    double soc_boot_mw = 450.0;
    double soc_active_mw = 380.0;    // Awake, idle cores.
    double soc_infer_mw = 650.0;     // Extra while the medium model runs.
    double radio_mw = 120.0;         // Wi-Fi to the phone / cloud while used.
    double battery_mwh = 580.0;      // ~150 mAh at 3.85 V.
};

class PowerMeter {
public:
    explicit PowerMeter(PowerProfile profile = {}) : profile_(profile) {}

    const PowerProfile& profile() const { return profile_; }
    // Sets a rail's steady draw from now on.
    void set(Rail rail, double mw, SimTime now);
    // Adds a burst (e.g. one inference): mw for duration_ms.
    void add_burst(Rail rail, double mw, SimTime duration_ms);
    // Integrates up to now.
    void advance(SimTime now);

    double energy_mwh(Rail rail) const { return energy_mj_[index(rail)] / 3600.0; }
    double total_mwh() const;
    double average_mw(SimTime now) const;
    // Battery life at the average draw so far, in hours.
    double battery_hours(SimTime now) const;
    std::string report(SimTime now) const;

private:
    static std::size_t index(Rail rail) { return static_cast<std::size_t>(rail); }

    PowerProfile profile_;
    std::array<double, kRailCount> draw_mw_{};
    std::array<double, kRailCount> energy_mj_{};
    SimTime last_ = 0;
};

}  // namespace agent::glasses
