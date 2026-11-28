#pragma once

#include "agent/types.hpp"

#include <cstddef>
#include <cstdint>

namespace agent {

using RealtimeSessionId = std::uint64_t;
using RealtimeTurnId = std::uint32_t;
using RealtimeResponseId = std::uint32_t;
using RealtimeEventId = std::uint32_t;
// Stable identifier for one tool invocation; models sometimes stream the same
// call twice, so results are keyed by this and must be deduplicated.
using RealtimeCallId = std::uint32_t;

constexpr std::size_t kRealtimePayloadCapacity = 1024;
constexpr std::uint8_t kRealtimeMaxReceiveWindow = 8;

enum class RealtimeModality : std::uint8_t {
    text = 1U << 0U,
    audio = 1U << 1U,
    image = 1U << 2U,
    video = 1U << 3U,
};

constexpr std::uint8_t modality_mask(RealtimeModality modality) noexcept {
    return static_cast<std::uint8_t>(modality);
}

constexpr bool has_modality(std::uint8_t mask,
                            RealtimeModality modality) noexcept {
    return (mask & modality_mask(modality)) != 0;
}

enum class RealtimeEncoding : std::uint8_t {
    none,
    utf8,
    pcm_s16le,
    opus,
    jpeg,
    png,
    h264_annexb,
};

enum class RealtimeEndpointMode : std::uint8_t {
    manual,
    acoustic_vad,
    semantic_endpointing,
    native_full_duplex,
};

enum class RealtimeVadLocation : std::uint8_t {
    device,
    server,
};

enum class RealtimeTransportPreference : std::uint8_t {
    websocket_only,
    prefer_rtc_media,
    require_rtc_media,
};

enum class RealtimeMediaTransport : std::uint8_t {
    websocket,
    rtc,
};

struct RealtimeSessionConfig {
    FixedText<64> model;
    FixedText<32> voice;
    std::uint8_t input_modalities =
        modality_mask(RealtimeModality::text) |
        modality_mask(RealtimeModality::audio);
    std::uint8_t output_modalities =
        modality_mask(RealtimeModality::text) |
        modality_mask(RealtimeModality::audio);
    RealtimeEncoding input_audio_encoding = RealtimeEncoding::opus;
    RealtimeEncoding output_audio_encoding = RealtimeEncoding::opus;
    std::uint32_t input_audio_sample_rate = 24000;
    std::uint32_t output_audio_sample_rate = 24000;
    std::uint8_t input_audio_channels = 1;
    std::uint8_t output_audio_channels = 1;
    RealtimeEndpointMode endpoint_mode = RealtimeEndpointMode::acoustic_vad;
    RealtimeVadLocation vad_location = RealtimeVadLocation::server;
    std::uint16_t vad_silence_ms = 500;
    std::uint16_t semantic_min_silence_ms = 800;
    std::uint16_t semantic_max_wait_ms = 1500;
    std::uint8_t vad_threshold_percent = 40;
    RealtimeTransportPreference transport =
        RealtimeTransportPreference::websocket_only;
    std::uint8_t receive_window = 4;
    bool input_transcription = true;
    bool allow_barge_in = true;

    bool is_valid() const noexcept {
        constexpr std::uint8_t known_modalities =
            modality_mask(RealtimeModality::text) |
            modality_mask(RealtimeModality::audio) |
            modality_mask(RealtimeModality::image) |
            modality_mask(RealtimeModality::video);
        if (model.empty() || input_modalities == 0 || output_modalities == 0 ||
            (input_modalities & static_cast<std::uint8_t>(~known_modalities)) != 0 ||
            (output_modalities & static_cast<std::uint8_t>(~known_modalities)) != 0 ||
            receive_window == 0 || receive_window > kRealtimeMaxReceiveWindow) {
            return false;
        }
        if (endpoint_mode != RealtimeEndpointMode::manual &&
            endpoint_mode != RealtimeEndpointMode::acoustic_vad &&
            endpoint_mode != RealtimeEndpointMode::semantic_endpointing &&
            endpoint_mode != RealtimeEndpointMode::native_full_duplex) {
            return false;
        }
        if (vad_location != RealtimeVadLocation::device &&
            vad_location != RealtimeVadLocation::server) {
            return false;
        }
        if (transport != RealtimeTransportPreference::websocket_only &&
            transport != RealtimeTransportPreference::prefer_rtc_media &&
            transport != RealtimeTransportPreference::require_rtc_media) {
            return false;
        }
        if (vad_threshold_percent > 100 || vad_silence_ms == 0 ||
            semantic_min_silence_ms == 0 ||
            semantic_max_wait_ms < semantic_min_silence_ms) {
            return false;
        }
        if (has_modality(input_modalities, RealtimeModality::audio) &&
            (!is_audio_encoding(input_audio_encoding) ||
             input_audio_sample_rate == 0 || input_audio_sample_rate > 48000 ||
             input_audio_channels == 0 || input_audio_channels > 2)) {
            return false;
        }
        if (has_modality(output_modalities, RealtimeModality::audio) &&
            (!is_audio_encoding(output_audio_encoding) ||
             output_audio_sample_rate == 0 || output_audio_sample_rate > 48000 ||
             output_audio_channels == 0 || output_audio_channels > 2)) {
            return false;
        }
        return true;
    }

private:
    static bool is_audio_encoding(RealtimeEncoding encoding) noexcept {
        return encoding == RealtimeEncoding::pcm_s16le ||
               encoding == RealtimeEncoding::opus;
    }
};

struct RealtimeTurnOptions {
    bool automatic_response = true;
};

struct RealtimeSessionNegotiation {
    std::uint8_t input_modalities = 0;
    std::uint8_t output_modalities = 0;
    RealtimeEndpointMode endpoint_mode = RealtimeEndpointMode::manual;
    RealtimeVadLocation vad_location = RealtimeVadLocation::server;
    RealtimeMediaTransport media_transport = RealtimeMediaTransport::websocket;
};

// Non-owning view of one media fragment. The bytes never live inside the public
// value types: for send() the view points at caller memory and is only read
// during that call; for a delivered event it points into adapter-owned storage
// (see IRealtimeSession::borrow_media). data is null for text-only payloads.
struct RealtimeMediaView {
    const std::uint8_t* data = nullptr;
    std::uint16_t size = 0;
};

// Metadata for one input fragment or output event. size is the byte count of
// the associated media fragment (0 for text); the bytes themselves are carried
// by RealtimeMediaView so this struct stays small enough for MCU queues.
struct RealtimePayload {
    RealtimeModality modality = RealtimeModality::audio;
    RealtimeEncoding encoding = RealtimeEncoding::none;
    std::uint64_t timestamp_us = 0;
    std::uint32_t frame_id = 0;
    std::uint32_t byte_offset = 0;
    std::uint32_t total_bytes = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint16_t size = 0;
    bool final_fragment = false;
    bool key_frame = false;
    bool discontinuity = false;
    Text text;
};

struct RealtimeInputPacket {
    RealtimeSessionId session_id = 0;
    RealtimeTurnId turn_id = 0;
    std::uint32_t sequence = 0;
    RealtimePayload payload;
    // Valid only for the duration of send(); the adapter copies size bytes into
    // its own bounded queue on accepted. Ignored for text payloads.
    RealtimeMediaView media;
};

enum class RealtimeResult : std::uint8_t {
    accepted,
    would_block,
    invalid_argument,
    invalid_state,
    unsupported,
    failed,
};

enum class RealtimeEventKind : std::uint8_t {
    session_ready,
    session_resumed,
    session_reset,
    session_closed,
    turn_started,
    speech_started,
    speech_stopped,
    input_transcript_delta,
    input_transcript_final,
    response_started,
    output_text_delta,
    output_audio,
    tool_call,
    response_completed,
    // The user barged in. When the provider tracks playback (for example after
    // truncating its transcript to the audio actually played), message holds
    // the part of the reply the user heard; otherwise it is empty.
    response_interrupted,
    error,
};

struct RealtimeEvent {
    RealtimeEventId event_id = 0;
    RealtimeSessionId session_id = 0;
    RealtimeTurnId turn_id = 0;
    RealtimeResponseId response_id = 0;
    // Set for tool_call events; echoed back with the result.
    RealtimeCallId call_id = 0;
    std::uint32_t sequence = 0;
    RealtimeEventKind kind = RealtimeEventKind::error;
    RealtimeSessionNegotiation negotiation;
    // Metadata only. When payload.size != 0 the bytes live in adapter-owned
    // storage; retrieve them with IRealtimeSession::borrow_media().
    RealtimePayload payload;
    ToolName tool_name;
    ToolArgs tool_args;
    Text message;
    // Optional routing intent supplied by the app on input_transcript_final so
    // the bridge can force/forbid a task switch; automatic otherwise.
    TaskRouteHint task_route_hint = TaskRouteHint::automatic;
    TaskId requested_task_id = 0;
    bool requires_ack = false;
};

enum class RealtimePollStatus : std::uint8_t {
    empty,
    ready,
    closed,
    failed,
};

class IRealtimeSession {
public:
    virtual ~IRealtimeSession() = default;

    // Session setup is asynchronous; session_ready/error arrives through poll().
    virtual RealtimeResult open(RealtimeSessionId session_id,
                                const RealtimeSessionConfig& config) noexcept = 0;
    virtual RealtimeResult begin_turn(RealtimeSessionId session_id,
                                      RealtimeTurnId turn_id,
                                      const RealtimeTurnOptions& options) noexcept = 0;

    // accepted means the adapter copied the packet into bounded owned storage.
    // would_block means the caller should retry the same sequence later.
    virtual RealtimeResult send(const RealtimeInputPacket& packet) noexcept = 0;
    virtual RealtimeResult end_input(RealtimeSessionId session_id,
                                     RealtimeTurnId turn_id) noexcept = 0;
    virtual RealtimeResult request_response(RealtimeSessionId session_id,
                                            RealtimeTurnId turn_id) noexcept = 0;
    // Return the result of a tool the app executed locally for a tool_call
    // event. The call_id must match an outstanding tool_call for this turn.
    // Results are deduplicated by call_id, so retrying after would_block is
    // safe; submitting the same call_id twice is a no-op.
    virtual RealtimeResult submit_tool_result(RealtimeSessionId session_id,
                                              RealtimeTurnId turn_id,
                                              RealtimeCallId call_id,
                                              const Text& result) noexcept = 0;
    virtual RealtimeResult abort_media_frame(RealtimeSessionId session_id,
                                             RealtimeTurnId turn_id,
                                             std::uint32_t frame_id) noexcept = 0;
    virtual RealtimeResult interrupt(RealtimeSessionId session_id,
                                     RealtimeTurnId turn_id,
                                     RealtimeResponseId response_id) noexcept = 0;

    // Acknowledge media only after it has been copied into a bounded consumer
    // queue (for example, the platform audio playback queue).
    //
    // borrow_media() exposes the bytes that the adapter copied out of an event
    // it already delivered through poll(). The view stays valid until the event
    // is acknowledged (or the session is closed) and must not outlive it.
    // Returns false when event_id is not a delivered, still-unacknowledged
    // media event.
    virtual bool borrow_media(RealtimeSessionId session_id,
                              RealtimeEventId event_id,
                              RealtimeMediaView& view) noexcept = 0;
    virtual RealtimeResult acknowledge(RealtimeSessionId session_id,
                                       RealtimeEventId event_id) noexcept = 0;
    // Resume is optional. Implementations must not silently replay audio input.
    virtual RealtimeResult reconnect(RealtimeSessionId session_id,
                                     std::uint32_t last_server_sequence) noexcept = 0;
    virtual RealtimeResult close(RealtimeSessionId session_id) noexcept = 0;
    virtual RealtimePollStatus poll(RealtimeEvent& event) noexcept = 0;
};

}  // namespace agent
