#pragma once

// Energy accounting per power rail, integrated over virtual time, so app
// developers see what a trigger or an escalation costs in battery.
//
// The set of rails is data, not an enum: the usual glasses rails
// (kMcu, kCamera, kSoc, kRadio, kDisplay) plus whatever a new piece of
// hardware adds (an LTE modem, a laser projector). Add one with add_rail()
// and read it back by id; a new rail has no cost until something draws on
// it, so the report and the viewer grow without code changes.

#include "sim_types.hpp"

#include <string>
#include <vector>

namespace agent::glasses {

// The rails a glasses-class design starts with. They are just ids: their
// defaults are created by PowerMeter's constructor, and anything may add
// more.
namespace rail {
inline constexpr const char* kMcu = "mcu";
inline constexpr const char* kCamera = "camera";
inline constexpr const char* kSoc = "soc";
inline constexpr const char* kRadio = "radio";
inline constexpr const char* kDisplay = "display";
}  // namespace rail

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
    double amp_mw = 90.0;            // Speaker amplifier while speaking (billed on "amp").
    double battery_mwh = 580.0;      // ~150 mAh at 3.85 V.
};

struct RailSample {
    std::string id;     // "mcu"
    std::string name;   // "MCU"
    double energy_mwh = 0;
};

class PowerMeter {
public:
    explicit PowerMeter(PowerProfile profile = {});

    const PowerProfile& profile() const { return profile_; }
    // A rail by id, created (drawing nothing yet) if it did not exist.
    // The returned index is stable for the meter's life.
    std::size_t add_rail(const std::string& id, const std::string& name = {});
    // The index of an existing rail, or the added one when missing.
    std::size_t rail_index(const std::string& id) { return add_rail(id); }
    bool has_rail(const std::string& id) const;
    const std::string& rail_name(std::size_t index) const { return rails_[index].name; }
    std::size_t rail_count() const { return rails_.size(); }
    const std::string& rail_id(std::size_t index) const { return rails_[index].id; }

    // Sets a rail's steady draw from now on.
    void set(std::size_t rail, double mw, SimTime now);
    void set(const std::string& id, double mw, SimTime now) { set(add_rail(id), mw, now); }
    // Adds a burst (e.g. one inference): mw for duration_ms.
    void add_burst(std::size_t rail, double mw, SimTime duration_ms);
    void add_burst(const std::string& id, double mw, SimTime duration_ms) {
        add_burst(add_rail(id), mw, duration_ms);
    }
    // Integrates up to now.
    void advance(SimTime now);

    double energy_mwh(std::size_t index) const { return rails_[index].energy_mj / 3600.0; }
    double energy_mwh(const std::string& id) const;
    // Every rail's energy, in id order.
    std::vector<RailSample> samples() const;
    double total_mwh() const;
    double average_mw(SimTime now) const;
    // Battery life at the average draw so far, in hours.
    double battery_hours(SimTime now) const;
    std::string report(SimTime now) const;

private:
    struct RailState {
        std::string id;
        std::string name;
        double draw_mw = 0;
        double energy_mj = 0;
    };
    const RailState* find(const std::string& id) const;

    PowerProfile profile_;
    std::vector<RailState> rails_;  // never shrinks: indices stay stable
    SimTime last_ = 0;
};

}  // namespace agent::glasses
