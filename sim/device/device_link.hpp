#pragma once

// Layer 2 device-side simulation: the minimal transport between the MCU
// firmware process and the SoC Linux software process (docs/device-sim.md).
//
// The frames on the wire are the same UART frames the full simulator uses
// (sim/glasses/ipc.hpp): 0xA5 | type | len | payload | crc16-ccitt. A real
// board replaces FdEndpoint with the UART/SPI driver; the framing, MCU
// firmware and SoC software do not change.

#include "ipc.hpp"

#include <cstdint>
#include <deque>
#include <memory>

namespace agent::device {

using glasses::Core;
using glasses::IpcMessage;
using glasses::IpcType;
using glasses::kIpcMaxFrame;

// One endpoint of the MCU <-> SoC link. send() never blocks on the receiver:
// true when the frame left this side (queued or written).
class DeviceLink {
public:
    virtual ~DeviceLink() = default;
    virtual bool send(const IpcMessage& message) = 0;
    // Non-blocking receive: true when a decoded frame was ready.
    virtual bool receive(IpcMessage& message) = 0;
    virtual std::uint32_t crc_errors() const { return 0; }
};

// Reassembles the 0xA5 frame stream out of arbitrary byte chunks (a UART
// driver's DMA chunks, a socket read): resynchronizes on 0xA5 after junk or a
// bad CRC, and decodes complete frames.
class FrameStream {
public:
    explicit FrameStream(std::size_t capacity = kIpcMaxFrame);

    // Feed bytes from the transport. Complete valid frames are queued for next().
    void feed(const std::uint8_t* data, std::size_t size);
    bool next(IpcMessage& message);

    std::uint32_t crc_errors() const { return crc_errors_; }
    std::uint32_t frames() const { return frames_; }
    std::size_t buffered() const { return size_; }

private:
    void drain();

    std::deque<IpcMessage> ready_;
    std::uint8_t buffer_[512] = {};
    std::size_t size_ = 0;
    std::size_t capacity_;
    std::uint32_t crc_errors_ = 0;
    std::uint32_t frames_ = 0;
};

// A POSIX fd (socket or pipe) carrying the wire frames. Reads wait at most
// timeout_ms; a timeout is not an error (receive returns false).
class FdEndpoint final : public DeviceLink {
public:
    explicit FdEndpoint(int fd, std::size_t capacity = kIpcMaxFrame);
    ~FdEndpoint() override;

    bool valid() const { return fd_ >= 0; }
    int fd() const { return fd_; }
    void close();

    bool send(const IpcMessage& message) override;
    bool receive(IpcMessage& message) override;
    // Same as receive() but waits up to timeout_ms for bytes to arrive.
    bool receive(IpcMessage& message, int timeout_ms);
    std::uint32_t crc_errors() const override { return stream_.crc_errors(); }

private:
    int fd_ = -1;
    FrameStream stream_;
};

// Unix-domain helpers for the two device processes (a real board uses the
// UART device node instead; these are the host simulation's wires).
int listen_unix(const char* path, bool& ok);
int connect_unix(const char* path, bool& ok);
int connect_or_listen(int listen_fd);

// In-memory paired endpoints for tests and in-process simulation.
class MemoryLink final : public DeviceLink {
public:
    MemoryLink() = default;
    // Two connected ends; either side can send/receive.
    static void pair(MemoryLink& a, MemoryLink& b);
    bool send(const IpcMessage& message) override;
    bool receive(IpcMessage& message) override;
    void set_connected(bool connected) { state_->connected = connected; }
    std::size_t dropped() const { return state_->dropped; }

private:
    struct State {
        std::deque<IpcMessage> to_a;
        std::deque<IpcMessage> to_b;
        bool connected = true;
        std::size_t dropped = 0;
    };
    MemoryLink(std::shared_ptr<State> state, bool is_a) : state_(std::move(state)), is_a_(is_a) {}

    std::shared_ptr<State> state_;
    bool is_a_ = true;
};

}  // namespace agent::device
