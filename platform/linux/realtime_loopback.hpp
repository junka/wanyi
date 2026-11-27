#pragma once

#include "agent/realtime.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace agent::linux_port {

// Single-threaded deterministic adapter for API tests; it is not a network client.
//
// Media bytes are held in adapter-owned pools. The public packet/event types
// carry only metadata, so callers never have to move 1 KiB buffers by value.
class LoopbackRealtimeSession final : public IRealtimeSession {
public:
    static constexpr std::size_t kUploadQueueCapacity = 4;
    static constexpr std::size_t kEventQueueCapacity = 8;

    RealtimeResult open(RealtimeSessionId session_id,
                        const RealtimeSessionConfig& config) noexcept override;
    RealtimeResult begin_turn(RealtimeSessionId session_id,
                              RealtimeTurnId turn_id,
                              const RealtimeTurnOptions& options) noexcept override;
    RealtimeResult send(const RealtimeInputPacket& packet) noexcept override;
    RealtimeResult end_input(RealtimeSessionId session_id,
                             RealtimeTurnId turn_id) noexcept override;
    RealtimeResult request_response(RealtimeSessionId session_id,
                                    RealtimeTurnId turn_id) noexcept override;
    RealtimeResult submit_tool_result(RealtimeSessionId session_id,
                                      RealtimeTurnId turn_id,
                                      RealtimeCallId call_id,
                                      const Text& result) noexcept override;
    RealtimeResult abort_media_frame(RealtimeSessionId session_id,
                                     RealtimeTurnId turn_id,
                                     std::uint32_t frame_id) noexcept override;
    RealtimeResult interrupt(RealtimeSessionId session_id,
                             RealtimeTurnId turn_id,
                             RealtimeResponseId response_id) noexcept override;
    bool borrow_media(RealtimeSessionId session_id,
                      RealtimeEventId event_id,
                      RealtimeMediaView& view) noexcept override;
    RealtimeResult acknowledge(RealtimeSessionId session_id,
                               RealtimeEventId event_id) noexcept override;
    RealtimeResult reconnect(RealtimeSessionId session_id,
                             std::uint32_t last_server_sequence) noexcept override;
    RealtimeResult close(RealtimeSessionId session_id) noexcept override;
    RealtimePollStatus poll(RealtimeEvent& event) noexcept override;

    // Test/verification hooks that model transport progress and server events.
    // The one-argument form discards media bytes; the two-argument form exposes
    // the adapter-owned copy until the next take_uploaded() or abort.
    bool take_uploaded(RealtimeInputPacket& packet) noexcept;
    bool take_uploaded(RealtimeInputPacket& packet,
                       RealtimeMediaView& media) noexcept;
    RealtimeResult inject_server_event(RealtimeEvent event) noexcept;
    RealtimeResult inject_server_event(RealtimeEvent event,
                                       RealtimeMediaView media) noexcept;

    // Report the locally executed result of an injected tool_call.
    bool take_tool_result(RealtimeCallId& call_id, Text& result) noexcept;

    // Fault injection: models an unrecoverable transport failure so poll()
    // reports RealtimePollStatus::failed instead of empty/closed.
    void fail_transport() noexcept;
    // Number of already-accepted audio fragments discarded by interrupt();
    // the next accepted audio fragment carries discontinuity = true.
    std::size_t dropped_audio_fragments() const noexcept {
        return dropped_audio_fragments_;
    }

private:
    struct UploadSlot {
        RealtimeInputPacket packet;
        std::array<std::uint8_t, kRealtimePayloadCapacity> bytes{};
    };

    struct MediaSlot {
        RealtimeEventId event_id = 0;
        std::uint16_t size = 0;
        std::array<std::uint8_t, kRealtimePayloadCapacity> bytes{};
    };

    bool push_event(const RealtimeEvent& event,
                    const RealtimeMediaView& media) noexcept;
    bool pop_event(RealtimeEvent& event) noexcept;
    bool valid_packet(const RealtimeInputPacket& packet) const noexcept;
    bool has_unacknowledged(RealtimeEventId event_id) const noexcept;
    bool has_delivered_unacknowledged(RealtimeEventId event_id) const noexcept;
    void remove_unacknowledged(RealtimeEventId event_id) noexcept;
    std::size_t find_media_slot(RealtimeEventId event_id) const noexcept;
    void release_media_slots() noexcept;

    RealtimeSessionConfig config_;
    RealtimeSessionId session_id_ = 0;
    RealtimeTurnId active_turn_id_ = 0;
    std::uint32_t last_upload_sequence_ = 0;
    std::uint32_t next_server_sequence_ = 1;
    RealtimeEventId next_event_id_ = 1;
    bool opened_ = false;
    bool input_ended_ = false;
    bool response_requested_ = false;
    bool automatic_response_ = true;
    bool terminal_ = false;
    bool failed_ = false;
    bool input_discontinuity_pending_ = false;
    std::size_t dropped_audio_fragments_ = 0;

    std::array<UploadSlot, kUploadQueueCapacity> uploads_{};
    std::size_t upload_count_ = 0;
    // Holds the most recently taken upload so its media view stays valid until
    // the next take_uploaded() call (the queue itself is shifted).
    UploadSlot delivered_upload_{};
    std::array<RealtimeEvent, kEventQueueCapacity> events_{};
    std::size_t event_head_ = 0;
    std::size_t event_count_ = 0;
    std::array<RealtimeEventId, kRealtimeMaxReceiveWindow> unacknowledged_{};
    std::size_t unacknowledged_count_ = 0;
    std::array<RealtimeEventId, kRealtimeMaxReceiveWindow> delivered_unacknowledged_{};
    std::size_t delivered_unacknowledged_count_ = 0;
    std::array<MediaSlot, kRealtimeMaxReceiveWindow> media_slots_{};

    struct ToolCallSlot {
        RealtimeCallId call_id = 0;
        RealtimeTurnId turn_id = 0;
        bool has_result = false;
        Text result;
    };
    static constexpr std::size_t kToolCallCapacity = 4;
    std::array<ToolCallSlot, kToolCallCapacity> tool_calls_{};
    std::size_t tool_call_count_ = 0;
    // Completed results waiting for the transport to pick them up.
    std::array<ToolCallSlot, kToolCallCapacity> tool_results_{};
    std::size_t tool_result_count_ = 0;
    RealtimeCallId next_call_id_ = 1;
};

}  // namespace agent::linux_port
