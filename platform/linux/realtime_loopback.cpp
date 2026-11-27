#include "realtime_loopback.hpp"

namespace agent::linux_port {
namespace {

bool is_image_encoding(RealtimeEncoding encoding) noexcept {
    return encoding == RealtimeEncoding::jpeg || encoding == RealtimeEncoding::png;
}

bool is_supported_audio_encoding(RealtimeEncoding encoding) noexcept {
    return encoding == RealtimeEncoding::pcm_s16le ||
           encoding == RealtimeEncoding::opus;
}

}  // namespace

RealtimeResult LoopbackRealtimeSession::open(
    RealtimeSessionId session_id,
    const RealtimeSessionConfig& config) noexcept {
    if (opened_ || terminal_) {
        return RealtimeResult::invalid_state;
    }
    if (session_id == 0 || !config.is_valid()) {
        return RealtimeResult::invalid_argument;
    }
    if (config.transport == RealtimeTransportPreference::require_rtc_media) {
        return RealtimeResult::unsupported;
    }
    if (config.endpoint_mode != RealtimeEndpointMode::manual) {
        return RealtimeResult::unsupported;
    }

    config_ = config;
    session_id_ = session_id;
    opened_ = true;
    terminal_ = false;
    failed_ = false;

    RealtimeEvent event;
    event.session_id = session_id_;
    event.kind = RealtimeEventKind::session_ready;
    event.negotiation.input_modalities = config_.input_modalities;
    event.negotiation.output_modalities = config_.output_modalities;
    event.negotiation.endpoint_mode = config_.endpoint_mode;
    event.negotiation.vad_location = config_.vad_location;
    event.negotiation.media_transport = RealtimeMediaTransport::websocket;
    if (!push_event(event, RealtimeMediaView{})) {
        opened_ = false;
        session_id_ = 0;
        return RealtimeResult::would_block;
    }
    return RealtimeResult::accepted;
}

RealtimeResult LoopbackRealtimeSession::begin_turn(
    RealtimeSessionId session_id,
    RealtimeTurnId turn_id,
    const RealtimeTurnOptions& options) noexcept {
    if (!opened_ || session_id != session_id_) {
        return RealtimeResult::invalid_state;
    }
    if (turn_id == 0) {
        return RealtimeResult::invalid_argument;
    }
    if (active_turn_id_ != 0) {
        return RealtimeResult::invalid_state;
    }

    RealtimeEvent event;
    event.session_id = session_id_;
    event.turn_id = turn_id;
    event.kind = RealtimeEventKind::turn_started;
    if (!push_event(event, RealtimeMediaView{})) {
        return RealtimeResult::would_block;
    }
    active_turn_id_ = turn_id;
    input_ended_ = false;
    response_requested_ = false;
    automatic_response_ = options.automatic_response;
    return RealtimeResult::accepted;
}

bool LoopbackRealtimeSession::valid_packet(
    const RealtimeInputPacket& packet) const noexcept {
    const RealtimePayload& payload = packet.payload;
    if (packet.session_id != session_id_ || packet.turn_id != active_turn_id_ ||
        packet.sequence == 0 || packet.sequence <= last_upload_sequence_) {
        return false;
    }
    if (payload.modality == RealtimeModality::text) {
        return has_modality(config_.input_modalities, RealtimeModality::text) &&
               payload.encoding == RealtimeEncoding::utf8 && !payload.text.empty() &&
               payload.size == 0;
    }
    if (payload.size == 0 || payload.size > kRealtimePayloadCapacity ||
        packet.media.data == nullptr || packet.media.size != payload.size ||
        payload.frame_id == 0 || payload.total_bytes == 0) {
        return false;
    }
    const std::uint64_t end =
        static_cast<std::uint64_t>(payload.byte_offset) + payload.size;
    if (end > payload.total_bytes || payload.final_fragment != (end == payload.total_bytes)) {
        return false;
    }

    if (payload.modality == RealtimeModality::audio) {
        return has_modality(config_.input_modalities, RealtimeModality::audio) &&
               is_supported_audio_encoding(payload.encoding) &&
               payload.encoding == config_.input_audio_encoding;
    }
    if (payload.modality == RealtimeModality::image) {
        return has_modality(config_.input_modalities, RealtimeModality::image) &&
               is_image_encoding(payload.encoding) && payload.width > 0 &&
               payload.height > 0;
    }
    if (payload.modality == RealtimeModality::video) {
        return has_modality(config_.input_modalities, RealtimeModality::video) &&
               payload.encoding == RealtimeEncoding::h264_annexb &&
               payload.width > 0 && payload.height > 0;
    }
    return false;
}

RealtimeResult LoopbackRealtimeSession::send(
    const RealtimeInputPacket& packet) noexcept {
    if (!opened_ || input_ended_) {
        return RealtimeResult::invalid_state;
    }
    if (!valid_packet(packet)) {
        return RealtimeResult::invalid_argument;
    }
    if (upload_count_ == uploads_.size()) {
        return RealtimeResult::would_block;
    }

    UploadSlot& slot = uploads_[upload_count_++];
    slot.packet = packet;
    // The adapter owns the bytes; the caller may reuse its buffer.
    slot.packet.media = RealtimeMediaView{};
    if (packet.payload.size != 0) {
        for (std::uint16_t i = 0; i < packet.payload.size; ++i) {
            slot.bytes[i] = packet.media.data[i];
        }
    }
    // Audio continuity: a fragment following an interrupted turn is flagged as
    // a discontinuity so the transport can query decoder state instead of
    // splicing across the gap.
    if (input_discontinuity_pending_ &&
        packet.payload.modality == RealtimeModality::audio) {
        slot.packet.payload.discontinuity = true;
        input_discontinuity_pending_ = false;
    }
    last_upload_sequence_ = packet.sequence;
    return RealtimeResult::accepted;
}

RealtimeResult LoopbackRealtimeSession::end_input(
    RealtimeSessionId session_id,
    RealtimeTurnId turn_id) noexcept {
    if (!opened_ || session_id != session_id_ || turn_id != active_turn_id_) {
        return RealtimeResult::invalid_state;
    }
    if (input_ended_) {
        return RealtimeResult::invalid_state;
    }
    input_ended_ = true;
    response_requested_ = automatic_response_;
    return RealtimeResult::accepted;
}

RealtimeResult LoopbackRealtimeSession::request_response(
    RealtimeSessionId session_id,
    RealtimeTurnId turn_id) noexcept {
    if (!opened_ || session_id != session_id_ || turn_id != active_turn_id_ ||
        !input_ended_ || automatic_response_ || response_requested_) {
        return RealtimeResult::invalid_state;
    }
    response_requested_ = true;
    return RealtimeResult::accepted;
}

RealtimeResult LoopbackRealtimeSession::submit_tool_result(
    RealtimeSessionId session_id,
    RealtimeTurnId turn_id,
    RealtimeCallId call_id,
    const Text& result) noexcept {
    if (!opened_ || session_id != session_id_ || turn_id != active_turn_id_ ||
        call_id == 0) {
        return RealtimeResult::invalid_state;
    }

    std::size_t index = tool_calls_.size();
    for (std::size_t i = 0; i < tool_call_count_; ++i) {
        if (tool_calls_[i].call_id == call_id) {
            index = i;
            break;
        }
    }
    if (index == tool_calls_.size()) {
        return RealtimeResult::invalid_argument;
    }
    if (tool_calls_[index].has_result) {
        return RealtimeResult::accepted;  // idempotent replay
    }
    if (tool_result_count_ == tool_results_.size()) {
        return RealtimeResult::would_block;
    }
    tool_calls_[index].has_result = true;
    tool_calls_[index].result = result;
    tool_results_[tool_result_count_++] = tool_calls_[index];
    return RealtimeResult::accepted;
}

bool LoopbackRealtimeSession::take_tool_result(RealtimeCallId& call_id,
                                               Text& result) noexcept {
    if (tool_result_count_ == 0) {
        return false;
    }
    call_id = tool_results_[0].call_id;
    result = tool_results_[0].result;
    for (std::size_t i = 1; i < tool_result_count_; ++i) {
        tool_results_[i - 1] = tool_results_[i];
    }
    --tool_result_count_;
    return true;
}

RealtimeResult LoopbackRealtimeSession::abort_media_frame(
    RealtimeSessionId session_id,
    RealtimeTurnId turn_id,
    std::uint32_t frame_id) noexcept {
    if (!opened_ || session_id != session_id_ || turn_id != active_turn_id_ ||
        frame_id == 0 || input_ended_) {
        return RealtimeResult::invalid_state;
    }

    std::size_t kept = 0;
    for (std::size_t i = 0; i < upload_count_; ++i) {
        const bool matches =
            uploads_[i].packet.turn_id == turn_id &&
            uploads_[i].packet.payload.frame_id == frame_id &&
            uploads_[i].packet.payload.modality != RealtimeModality::text;
        if (matches && uploads_[i].packet.payload.modality == RealtimeModality::audio) {
            ++dropped_audio_fragments_;
            input_discontinuity_pending_ = true;
        }
        if (!matches) {
            if (kept != i) {
                uploads_[kept] = uploads_[i];
            }
            ++kept;
        }
    }
    upload_count_ = kept;
    return RealtimeResult::accepted;
}

RealtimeResult LoopbackRealtimeSession::interrupt(
    RealtimeSessionId session_id,
    RealtimeTurnId turn_id,
    RealtimeResponseId response_id) noexcept {
    if (!opened_ || session_id != session_id_ || turn_id != active_turn_id_) {
        return RealtimeResult::invalid_state;
    }

    RealtimeEvent event;
    event.session_id = session_id_;
    event.turn_id = turn_id;
    event.response_id = response_id;
    event.kind = RealtimeEventKind::response_interrupted;
    if (!push_event(event, RealtimeMediaView{})) {
        return RealtimeResult::would_block;
    }
    // Barge-in drops already-accepted input that was never sent. Audio must not
    // silently resume as if continuous, so record the gap; video uses
    // latest-frame-wins and simply discards.
    for (std::size_t i = 0; i < upload_count_; ++i) {
        if (uploads_[i].packet.payload.modality == RealtimeModality::audio) {
            ++dropped_audio_fragments_;
            input_discontinuity_pending_ = true;
        }
    }
    active_turn_id_ = 0;
    input_ended_ = false;
    response_requested_ = false;
    automatic_response_ = true;
    upload_count_ = 0;
    tool_call_count_ = 0;
    tool_result_count_ = 0;
    return RealtimeResult::accepted;
}

bool LoopbackRealtimeSession::has_unacknowledged(
    RealtimeEventId event_id) const noexcept {
    for (std::size_t i = 0; i < unacknowledged_count_; ++i) {
        if (unacknowledged_[i] == event_id) {
            return true;
        }
    }
    return false;
}

bool LoopbackRealtimeSession::has_delivered_unacknowledged(
    RealtimeEventId event_id) const noexcept {
    for (std::size_t i = 0; i < delivered_unacknowledged_count_; ++i) {
        if (delivered_unacknowledged_[i] == event_id) {
            return true;
        }
    }
    return false;
}

void LoopbackRealtimeSession::remove_unacknowledged(
    RealtimeEventId event_id) noexcept {
    for (std::size_t i = 0; i < unacknowledged_count_; ++i) {
        if (unacknowledged_[i] != event_id) {
            continue;
        }
        for (std::size_t j = i + 1; j < unacknowledged_count_; ++j) {
            unacknowledged_[j - 1] = unacknowledged_[j];
        }
        --unacknowledged_count_;
        break;
    }
    for (std::size_t i = 0; i < delivered_unacknowledged_count_; ++i) {
        if (delivered_unacknowledged_[i] != event_id) {
            continue;
        }
        for (std::size_t j = i + 1; j < delivered_unacknowledged_count_; ++j) {
            delivered_unacknowledged_[j - 1] = delivered_unacknowledged_[j];
        }
        --delivered_unacknowledged_count_;
        return;
    }
}

std::size_t LoopbackRealtimeSession::find_media_slot(
    RealtimeEventId event_id) const noexcept {
    for (std::size_t i = 0; i < media_slots_.size(); ++i) {
        if (media_slots_[i].event_id == event_id) {
            return i;
        }
    }
    return media_slots_.size();
}

void LoopbackRealtimeSession::release_media_slots() noexcept {
    // Drop slots whose event is no longer awaiting acknowledgement.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < media_slots_.size(); ++i) {
        const bool active = media_slots_[i].event_id != 0 &&
                            has_unacknowledged(media_slots_[i].event_id);
        if (!active) {
            continue;
        }
        if (kept != i) {
            media_slots_[kept] = media_slots_[i];
        }
        ++kept;
    }
    for (std::size_t i = kept; i < media_slots_.size(); ++i) {
        media_slots_[i] = MediaSlot{};
    }
}

bool LoopbackRealtimeSession::borrow_media(
    RealtimeSessionId session_id,
    RealtimeEventId event_id,
    RealtimeMediaView& view) noexcept {
    if (!opened_ || session_id != session_id_ ||
        !has_delivered_unacknowledged(event_id)) {
        return false;
    }
    const std::size_t index = find_media_slot(event_id);
    if (index == media_slots_.size()) {
        return false;
    }
    view.data = media_slots_[index].bytes.data();
    view.size = media_slots_[index].size;
    return true;
}

RealtimeResult LoopbackRealtimeSession::acknowledge(
    RealtimeSessionId session_id,
    RealtimeEventId event_id) noexcept {
    if (session_id != session_id_) {
        return RealtimeResult::invalid_state;
    }
    if (!has_unacknowledged(event_id) ||
        !has_delivered_unacknowledged(event_id)) {
        return RealtimeResult::invalid_argument;
    }
    remove_unacknowledged(event_id);
    release_media_slots();
    return RealtimeResult::accepted;
}

RealtimeResult LoopbackRealtimeSession::reconnect(
    RealtimeSessionId session_id,
    std::uint32_t last_server_sequence) noexcept {
    (void)last_server_sequence;
    if (!opened_ || session_id != session_id_) {
        return RealtimeResult::invalid_state;
    }
    return RealtimeResult::unsupported;
}

void LoopbackRealtimeSession::fail_transport() noexcept {
    failed_ = true;
}

RealtimeResult LoopbackRealtimeSession::close(
    RealtimeSessionId session_id) noexcept {
    if (!opened_ || session_id != session_id_) {
        return RealtimeResult::invalid_state;
    }

    RealtimeEvent event;
    event.session_id = session_id_;
    event.kind = RealtimeEventKind::session_closed;
    if (!push_event(event, RealtimeMediaView{})) {
        return RealtimeResult::would_block;
    }
    opened_ = false;
    active_turn_id_ = 0;
    upload_count_ = 0;
    terminal_ = true;
    media_slots_ = {};
    return RealtimeResult::accepted;
}

bool LoopbackRealtimeSession::push_event(
    const RealtimeEvent& source,
    const RealtimeMediaView& media) noexcept {
    if (event_count_ == events_.size() ||
        (source.requires_ack && unacknowledged_count_ >= config_.receive_window)) {
        return false;
    }
    if (media.size != 0 &&
        (media.data == nullptr || media.size != source.payload.size ||
         !source.requires_ack)) {
        // Media is only meaningful on acknowledged events; otherwise the pool
        // slot could never be released.
        return false;
    }

    RealtimeEvent event = source;
    event.session_id = session_id_;
    event.event_id = next_event_id_;
    event.sequence = next_server_sequence_;

    // Media bytes go to a separate pool so events stay small; the event keeps
    // only metadata and is resolved back through borrow_media(). Reserve the
    // slot before committing IDs so a full pool fails without side effects.
    if (media.size != 0) {
        release_media_slots();
        const std::size_t slot = find_media_slot(0);
        if (slot == media_slots_.size()) {
            return false;
        }
        media_slots_[slot].event_id = event.event_id;
        media_slots_[slot].size = media.size;
        for (std::uint16_t i = 0; i < media.size; ++i) {
            media_slots_[slot].bytes[i] = media.data[i];
        }
    }

    ++next_event_id_;
    if (next_event_id_ == 0) {
        next_event_id_ = 1;
    }
    ++next_server_sequence_;
    if (next_server_sequence_ == 0) {
        next_server_sequence_ = 1;
    }

    const std::size_t tail = (event_head_ + event_count_) % events_.size();
    events_[tail] = event;
    ++event_count_;
    if (event.requires_ack) {
        unacknowledged_[unacknowledged_count_++] = event.event_id;
    }
    return true;
}

bool LoopbackRealtimeSession::pop_event(RealtimeEvent& event) noexcept {
    if (event_count_ == 0) {
        return false;
    }
    event = events_[event_head_];
    event_head_ = (event_head_ + 1) % events_.size();
    --event_count_;
    return true;
}

RealtimePollStatus LoopbackRealtimeSession::poll(RealtimeEvent& event) noexcept {
    if (pop_event(event)) {
        if (event.requires_ack &&
            delivered_unacknowledged_count_ < delivered_unacknowledged_.size()) {
            delivered_unacknowledged_[delivered_unacknowledged_count_++] =
                event.event_id;
        }
        return RealtimePollStatus::ready;
    }
    if (failed_) {
        return RealtimePollStatus::failed;
    }
    return terminal_ ? RealtimePollStatus::closed : RealtimePollStatus::empty;
}

bool LoopbackRealtimeSession::take_uploaded(
    RealtimeInputPacket& packet) noexcept {
    RealtimeMediaView ignored;
    return take_uploaded(packet, ignored);
}

bool LoopbackRealtimeSession::take_uploaded(
    RealtimeInputPacket& packet,
    RealtimeMediaView& media) noexcept {
    if (upload_count_ == 0) {
        return false;
    }
    // Move the slot out before shifting the queue so the returned media view
    // stays valid until the next take_uploaded() call.
    delivered_upload_ = uploads_[0];
    for (std::size_t i = 1; i < upload_count_; ++i) {
        uploads_[i - 1] = uploads_[i];
    }
    --upload_count_;

    packet = delivered_upload_.packet;
    if (packet.payload.size == 0) {
        media = RealtimeMediaView{};
    } else {
        media.data = delivered_upload_.bytes.data();
        media.size = packet.payload.size;
    }
    return true;
}

RealtimeResult LoopbackRealtimeSession::inject_server_event(
    RealtimeEvent event) noexcept {
    return inject_server_event(event, RealtimeMediaView{});
}

RealtimeResult LoopbackRealtimeSession::inject_server_event(
    RealtimeEvent event,
    RealtimeMediaView media) noexcept {
    if (!opened_ ||
        (event.session_id != 0 && event.session_id != session_id_)) {
        return RealtimeResult::invalid_state;
    }
    if (event.turn_id != 0 && event.turn_id != active_turn_id_) {
        return RealtimeResult::invalid_argument;
    }
    if (event.kind == RealtimeEventKind::output_audio &&
        !has_modality(config_.output_modalities, RealtimeModality::audio)) {
        return RealtimeResult::unsupported;
    }
    if (event.kind == RealtimeEventKind::output_audio &&
        (!event.requires_ack || event.payload.modality != RealtimeModality::audio ||
         event.payload.size == 0 || event.payload.size > kRealtimePayloadCapacity ||
         media.data == nullptr || media.size != event.payload.size)) {
        return RealtimeResult::invalid_argument;
    }
    if (media.size != 0 && !event.requires_ack) {
        // Media bytes are only retained for acknowledged events; otherwise the
        // pool slot could never be released.
        return RealtimeResult::invalid_argument;
    }
    if (event.kind == RealtimeEventKind::output_text_delta &&
        !has_modality(config_.output_modalities, RealtimeModality::text)) {
        return RealtimeResult::unsupported;
    }
    if (event.kind == RealtimeEventKind::output_text_delta &&
        event.payload.text.empty()) {
        return RealtimeResult::invalid_argument;
    }
    if (event.kind == RealtimeEventKind::tool_call) {
        if (event.tool_name.empty()) {
            return RealtimeResult::invalid_argument;
        }
        // The adapter owns call identity; assign one if the caller omitted it.
        if (event.call_id == 0) {
            event.call_id = next_call_id_;
            ++next_call_id_;
            if (next_call_id_ == 0) {
                next_call_id_ = 1;
            }
        }
        // Deduplicate: a provider may stream the same call twice.
        for (std::size_t i = 0; i < tool_call_count_; ++i) {
            if (tool_calls_[i].call_id == event.call_id) {
                return RealtimeResult::accepted;
            }
        }
        if (tool_call_count_ == tool_calls_.size()) {
            return RealtimeResult::would_block;
        }
    }
    if (!push_event(event, media)) {
        return RealtimeResult::would_block;
    }
    if (event.kind == RealtimeEventKind::tool_call) {
        ToolCallSlot& slot = tool_calls_[tool_call_count_++];
        slot.call_id = event.call_id;
        slot.turn_id = event.turn_id;
        slot.has_result = false;
    }
    if (event.kind == RealtimeEventKind::response_completed) {
        active_turn_id_ = 0;
        input_ended_ = false;
        response_requested_ = false;
        automatic_response_ = true;
    }
    return RealtimeResult::accepted;
}

}  // namespace agent::linux_port
