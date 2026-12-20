#include "device_node.hpp"

namespace agent::device {

DeviceNode::DeviceNode(LineSink log, SocDeviceConfig soc_config)
    : mcu_(mcu_link_, log), soc_(soc_link_, soc_config, log) {
    MemoryLink::pair(mcu_link_, soc_link_);
}

void DeviceNode::run_until(std::uint64_t now_ms) {
    while (now_ < now_ms) {
        ++now_;
        mcu_.tick(now_);
        soc_.tick(now_);
    }
}

}  // namespace agent::device
