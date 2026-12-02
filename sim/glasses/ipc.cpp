#include "ipc.hpp"

#include <cstring>

namespace agent::glasses {

void IpcMessage::set_text(const char* value) noexcept {
    // Cut at a UTF-8 boundary so the display never gets half a character.
    std::size_t length = std::strlen(value);
    if (length >= kTextCapacity) {
        length = kTextCapacity - 1;
        while (length > 0 && (static_cast<unsigned char>(value[length]) & 0xC0) == 0x80) {
            --length;
        }
    }
    std::memcpy(text, value, length);
    text[length] = '\0';
}

std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint16_t crc = 0xFFFF;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= static_cast<std::uint16_t>(data[i] << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000) ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021)
                                 : static_cast<std::uint16_t>(crc << 1);
        }
    }
    return crc;
}

std::size_t encode_ipc(const IpcMessage& message, std::uint8_t* out, std::size_t capacity) noexcept {
    const bool long_text = message.type == IpcType::hud || message.type == IpcType::ring_start;
    const char* text = long_text ? message.text : message.trigger.detail;
    const std::size_t text_len = std::strlen(text);
    const std::size_t payload = 11 + text_len;
    const std::size_t total = 3 + payload + 2;
    if (total > capacity || payload > 255) {
        return 0;
    }
    const Trigger& t = message.trigger;
    std::size_t i = 0;
    out[i++] = 0xA5;
    out[i++] = static_cast<std::uint8_t>(message.type);
    out[i++] = static_cast<std::uint8_t>(payload);
    out[i++] = static_cast<std::uint8_t>(t.reason);
    out[i++] = static_cast<std::uint8_t>(t.label);
    out[i++] = t.score;
    out[i++] = t.skill;
    for (int b = 0; b < 4; ++b) {
        out[i++] = static_cast<std::uint8_t>(t.frame_seq >> (8 * b));
    }
    out[i++] = static_cast<std::uint8_t>(t.motion);
    out[i++] = static_cast<std::uint8_t>(t.ambient);
    out[i++] = static_cast<std::uint8_t>(text_len);
    std::memcpy(out + i, text, text_len);
    i += text_len;
    const std::uint16_t crc = crc16_ccitt(out, i);
    out[i++] = static_cast<std::uint8_t>(crc >> 8);
    out[i++] = static_cast<std::uint8_t>(crc);
    return i;
}

bool decode_ipc(const std::uint8_t* data, std::size_t size, IpcMessage& message) noexcept {
    if (size < 5 || data[0] != 0xA5 || size != 3u + data[2] + 2u || data[2] < 11) {
        return false;
    }
    const std::uint16_t crc = crc16_ccitt(data, size - 2);
    if (data[size - 2] != (crc >> 8) || data[size - 1] != (crc & 0xFF)) {
        return false;
    }
    message = IpcMessage{};
    if (data[1] < 1 || data[1] > static_cast<std::uint8_t>(IpcType::ring_stop) || data[3] > 3 || data[4] >= kLabelCount || data[11] > 5 || data[12] > 5) {
        return false;
    }
    message.type = static_cast<IpcType>(data[1]);
    Trigger& t = message.trigger;
    t.reason = static_cast<TriggerReason>(data[3]);
    t.label = static_cast<Label>(data[4]);
    t.score = data[5];
    t.skill = data[6];
    t.frame_seq = 0;
    for (int b = 0; b < 4; ++b) {
        t.frame_seq |= static_cast<std::uint32_t>(data[7 + b]) << (8 * b);
    }
    t.motion = static_cast<Activity>(data[11]);
    t.ambient = static_cast<Ambient>(data[12]);
    const std::size_t text_len = data[13];
    if (14 + text_len != size - 2) {
        return false;
    }
    const bool long_text = message.type == IpcType::hud || message.type == IpcType::ring_start;
    char* target = long_text ? message.text : t.detail;
    const std::size_t capacity = long_text ? IpcMessage::kTextCapacity : sizeof(t.detail);
    if (text_len >= capacity) {
        return false;
    }
    std::memcpy(target, data + 14, text_len);
    target[text_len] = '\0';
    return true;
}

const char* ipc_transport_name(IpcTransport transport) noexcept {
    return transport == IpcTransport::shared_memory ? "shm" : "uart";
}

bool parse_ipc_transport(const std::string& name, IpcTransport& transport) noexcept {
    if (name == "uart") {
        transport = IpcTransport::uart;
        return true;
    }
    if (name == "shm" || name == "shared_memory" || name == "shared-memory") {
        transport = IpcTransport::shared_memory;
        return true;
    }
    return false;
}

std::unique_ptr<IIpcLink> make_ipc_link(const IpcConfig& config) {
    if (config.transport == IpcTransport::shared_memory) {
        return std::make_unique<SharedMemoryIpc>(config);
    }
    return std::make_unique<IpcLink>(config);
}

bool IpcLink::send(Core from, const IpcMessage& message, SimTime now) {
    const Core to = from == Core::mcu ? Core::soc : Core::mcu;
    std::deque<InFlight>& q = queue(to);
    if (q.size() >= config_.queue_depth) {
        ++dropped_;
        return false;
    }
    std::uint8_t buffer[kIpcMaxFrame];
    const std::size_t size = encode_ipc(message, buffer, sizeof(buffer));
    if (size == 0) {
        ++dropped_;
        return false;
    }
    InFlight frame;
    frame.bytes.assign(buffer, buffer + size);
    if (corrupt_next_) {
        frame.bytes[size / 2] ^= 0x10;
        corrupt_next_ = false;
    }
    // 10 bits per byte on a UART; frames on one direction serialize.
    const SimTime wire_ms = (size * 10 * 1000 + config_.baud - 1) / config_.baud;
    SimTime& busy = busy_until_[static_cast<int>(from)];
    const SimTime start = busy > now ? busy : now;
    busy = start + wire_ms;
    frame.deliver_at = busy + config_.latency_ms;
    q.push_back(std::move(frame));
    ++frames_;
    bytes_ += static_cast<std::uint32_t>(size);
    return true;
}

bool SharedMemoryIpc::send(Core from, const IpcMessage& message, SimTime now) {
    const Core to = from == Core::mcu ? Core::soc : Core::mcu;
    Ring& r = ring(to);
    // The ring's capacity is the consumer's queue depth; a full mailbox means
    // the producer busy-waits on the ready flags and the frame is lost.
    if (r.slots.size() >= config_.queue_depth) {
        ++dropped_;
        return false;
    }
    std::uint8_t buffer[kIpcMaxFrame];
    const std::size_t size = encode_ipc(message, buffer, sizeof(buffer));
    if (size == 0) {
        ++dropped_;
        return false;
    }
    // The producer's barrier: it serializes with the previous handoff in the
    // same direction, but nothing goes on a wire.
    const SimTime barrier_at = std::max(r.last_barrier, now);
    r.last_barrier = barrier_at + config_.barrier_ms;
    Slot slot;
    slot.bytes.assign(buffer, buffer + size);
    slot.ready = true;
    slot.ready_at = r.last_barrier;
    r.slots.push_back(std::move(slot));
    ++frames_;
    bytes_ += static_cast<std::uint32_t>(size);
    return true;
}

bool SharedMemoryIpc::receive(Core to, SimTime now, IpcMessage& message) {
    Ring& r = ring(to);
    while (!r.slots.empty()) {
        const Slot& front = r.slots.front();
        if (!front.ready || front.ready_at > now) return false;
        // The consumer reads the bytes the producer's barrier published; a
        // shared-memory frame is copied out, not parsed off a wire, so there
        // is no CRC to fail (the frames are still encoded the same way).
        const bool ok = decode_ipc(front.bytes.data(), front.bytes.size(), message);
        r.slots.pop_front();
        if (ok) return true;
        // A frame the consumer could not parse is still gone from the ring.
    }
    return false;
}

bool IpcLink::receive(Core to, SimTime now, IpcMessage& message) {
    std::deque<InFlight>& q = queue(to);
    while (!q.empty() && q.front().deliver_at <= now) {
        const InFlight frame = std::move(q.front());
        q.pop_front();
        if (decode_ipc(frame.bytes.data(), frame.bytes.size(), message)) {
            return true;
        }
        ++crc_errors_;  // Dropped; the sender's protocol retries if it cares.
    }
    return false;
}

}  // namespace agent::glasses
