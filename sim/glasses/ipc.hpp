#pragma once

// MCU <-> SoC inter-processor link (UART/SPI class). Messages are small,
// fixed-layout binary frames with a CRC, the same bytes a real UART would
// carry, so the MCU side needs no JSON and no heap:
//
//   0xA5 | type | len | payload[len] | crc16-ccitt (big endian)
//   payload: reason, label, score, skill, frame_seq (u32 LE), text_len, text
//
// The link models bandwidth and latency in virtual time and holds a few
// frames per direction (a real UART FIFO + DMA ring).

#include "sim_types.hpp"

#include <array>
#include <cstddef>
#include <deque>
#include <memory>
#include <vector>

namespace agent::glasses {

enum class IpcType : std::uint8_t {
    trigger = 1,       // MCU -> SoC: wake up (if asleep) and handle this.
    sleep_notice = 2,  // SoC -> MCU: going to sleep; MCU owns the glasses again.
    hud = 3,           // SoC -> MCU: show this on the display (the MCU drives it).
    awake_notice = 4,  // SoC -> MCU: boot finished.
    motion = 5,        // MCU -> SoC: activity changed (trigger.motion, score = confidence).
    haptic = 6,        // SoC -> MCU: one haptic pulse (a notification).
    ring_start = 7,    // SoC -> MCU: a call rings: pulse every 2 s (text: the line, score: max seconds).
    ring_stop = 8,     // SoC -> MCU: the call ended.
};

struct IpcMessage {
    static constexpr std::size_t kTextCapacity = 96;

    IpcType type = IpcType::trigger;
    Trigger trigger;               // trigger
    char text[kTextCapacity] = {};  // hud, ring_start

    void set_text(const char* value) noexcept;
};

constexpr std::size_t kIpcMaxFrame = 4 + 11 + IpcMessage::kTextCapacity + 2;

std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t size) noexcept;
std::size_t encode_ipc(const IpcMessage& message, std::uint8_t* out, std::size_t capacity) noexcept;
bool decode_ipc(const std::uint8_t* data, std::size_t size, IpcMessage& message) noexcept;

enum class Core : std::uint8_t { mcu, soc };

// How the two cores are wired. The design's parts (STM32N6 + AR1 Gen 1) are
// separate chips, so UART/SPI is the only physically possible transport;
// shared_memory models a mailbox in RAM for a design whose MCU is a core on
// the same die (an always-on island), or to compare the two in the
// simulator. The frame format and the MCU-side code are identical either
// way (docs/glasses-sim.md).
enum class IpcTransport : std::uint8_t { uart, shared_memory };
const char* ipc_transport_name(IpcTransport transport) noexcept;  // "uart", "shm"
bool parse_ipc_transport(const std::string& name, IpcTransport& transport) noexcept;

struct IpcConfig {
    IpcTransport transport = IpcTransport::uart;
    std::uint32_t baud = 3000000;  // 3 Mbit/s UART.
    SimTime latency_ms = 1;
    std::size_t queue_depth = 8;   // Frames per direction.
    // Shared memory: one cache-line handoff per frame (a memory barrier on
    // the producer, then the consumer sees it); no wire serialization.
    SimTime barrier_ms = 0;
};

// The link's interface: the nodes talk to this, so the transport is a
// plug-in. IpcLink below is the simulated UART; a real port implements the
// same five methods over its serial driver, shared memory or socket, and the
// frame format (encode_ipc/decode_ipc) does not change.
class IIpcLink {
public:
    virtual ~IIpcLink() = default;
    // False when the receiver's queue is full (the sender keeps it).
    virtual bool send(Core from, const IpcMessage& message, SimTime now) = 0;
    // Next frame delivered to `to` by now, decoded and CRC-checked.
    virtual bool receive(Core to, SimTime now, IpcMessage& message) = 0;

    virtual std::uint32_t frames() const = 0;
    virtual std::uint32_t bytes() const = 0;
    virtual std::uint32_t dropped() const = 0;
    virtual std::uint32_t crc_errors() const = 0;
};

// The simulated link: models bandwidth and latency in virtual time and holds
// a few frames per direction (a real UART FIFO + DMA ring).
class IpcLink final : public IIpcLink {
public:
    explicit IpcLink(IpcConfig config = {}) : config_(config) {}

    bool send(Core from, const IpcMessage& message, SimTime now) override;
    bool receive(Core to, SimTime now, IpcMessage& message) override;

    std::uint32_t frames() const override { return frames_; }
    std::uint32_t bytes() const override { return bytes_; }
    std::uint32_t dropped() const override { return dropped_; }
    std::uint32_t crc_errors() const override { return crc_errors_; }
    // Test hook: flip a bit in the next frame sent.
    void corrupt_next() { corrupt_next_ = true; }

private:
    struct InFlight {
        SimTime deliver_at = 0;
        std::vector<std::uint8_t> bytes;
    };
    std::deque<InFlight>& queue(Core to) { return to == Core::mcu ? to_mcu_ : to_soc_; }

    IpcConfig config_;
    std::deque<InFlight> to_mcu_;
    std::deque<InFlight> to_soc_;
    SimTime busy_until_[2] = {0, 0};
    std::uint32_t frames_ = 0;
    std::uint32_t bytes_ = 0;
    std::uint32_t dropped_ = 0;
    std::uint32_t crc_errors_ = 0;
    bool corrupt_next_ = false;
};

// Builds the simulator's link from config: the simulated UART by default,
// the shared-memory mailbox when config.transport says so (docs/glasses-sim.md).
std::unique_ptr<IIpcLink> make_ipc_link(const IpcConfig& config);

// The cores on one die share a mailbox: a ring of frame slots in RAM, each
// with a ready flag the consumer clears. No wire time and no bit errors
// (crc_errors stays 0); the handoff costs one cache-line barrier per frame
// (barrier_ms, 0 on a coherent bus). Frames keep the same encoding, so the
// MCU side is the code it always was.
class SharedMemoryIpc final : public IIpcLink {
public:
    explicit SharedMemoryIpc(IpcConfig config = {}) : config_(config) {}

    bool send(Core from, const IpcMessage& message, SimTime now) override;
    bool receive(Core to, SimTime now, IpcMessage& message) override;

    std::uint32_t frames() const override { return frames_; }
    std::uint32_t bytes() const override { return bytes_; }
    std::uint32_t dropped() const override { return dropped_; }
    std::uint32_t crc_errors() const override { return 0; }
    // The barrier is the only cost the mailbox has; exposed for tests.
    SimTime barrier_ms() const { return config_.barrier_ms; }

private:
    struct Slot {
        bool ready = false;
        SimTime ready_at = 0;  // the consumer's barrier
        std::vector<std::uint8_t> bytes;
    };
    struct Ring {
        std::deque<Slot> slots;
        SimTime last_barrier = 0;
    };
    Ring& ring(Core to) { return to == Core::mcu ? to_mcu_ : to_soc_; }

    IpcConfig config_;
    Ring to_mcu_;
    Ring to_soc_;
    std::uint32_t frames_ = 0;
    std::uint32_t bytes_ = 0;
    std::uint32_t dropped_ = 0;
};

// A stable handle the nodes hold while the transport behind it is swapped:
// the simulator owns one, so set_ipc_link() can replace the real link
// without invalidating the reference the MCU and SoC keep.
class IpcLinkPort final : public IIpcLink {
public:
    explicit IpcLinkPort(std::unique_ptr<IIpcLink> link) : link_(std::move(link)) {}

    bool send(Core from, const IpcMessage& message, SimTime now) override {
        return link_->send(from, message, now);
    }
    bool receive(Core to, SimTime now, IpcMessage& message) override {
        return link_->receive(to, now, message);
    }
    std::uint32_t frames() const override { return link_->frames(); }
    std::uint32_t bytes() const override { return link_->bytes(); }
    std::uint32_t dropped() const override { return link_->dropped(); }
    std::uint32_t crc_errors() const override { return link_->crc_errors(); }
    const IIpcLink& link() const { return *link_; }

private:
    std::unique_ptr<IIpcLink> link_;
};

}  // namespace agent::glasses
