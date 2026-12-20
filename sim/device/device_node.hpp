#pragma once

// Layer 2: a single process that runs both device softwares on a virtual
// millisecond clock (docs/device-sim.md) for tests and fast scenario runs.
// It is the minimal counterpart of the full simulator: no camera, models or
// UI rendering, only the MCU rule core, the SoC agent core and the IPC wire.

#include "device_mcu.hpp"
#include "device_soc.hpp"

#include <memory>
#include <string>

namespace agent::device {

class DeviceNode {
public:
    using LineSink = std::function<void(std::uint64_t now_ms, const char* tag, const std::string& text)>;

    explicit DeviceNode(LineSink log = {}, SocDeviceConfig soc_config = {});

    void wake_word(const char* utterance = nullptr) { mcu_.wake_word(utterance); }
    void tap() { mcu_.tap(); }
    void fall() { mcu_.fall(); }
    // Advances both cores by one millisecond up to and including `now_ms`.
    void run_until(std::uint64_t now_ms);
    std::uint64_t now() const { return now_; }

    McuDevice& mcu() { return mcu_; }
    SocDevice& soc() { return soc_; }
    const McuDevice& mcu() const { return mcu_; }
    const SocDevice& soc() const { return soc_; }

private:
    MemoryLink mcu_link_;
    MemoryLink soc_link_;
    McuDevice mcu_;
    SocDevice soc_;
    std::uint64_t now_ = 0;
};

}  // namespace agent::device
