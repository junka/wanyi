#pragma once

// JSON encoding of the core value types that cross the SoC <-> phone link
// (task routing and inference requests, decisions, responses). Decoding is
// strict: a text longer than its fixed capacity, a missing field or an
// unknown enum value fails rather than being cut or guessed, so both ends
// see exactly the same request.

#include "agent/types.hpp"
#include "mini_json.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>

namespace agent::link {

namespace json = agent::claude::json;

// Largest base64 image payload an infer request may carry. One 448x448 JPEG
// at q85 is typically 20-60 KB (27-80 KB as base64); the cap leaves room for
// the rest of the request inside the 256 KiB link frame.
constexpr std::size_t kMaxImageBase64Bytes = 192 * 1024;

// The bytes of an image attached to an inference request, beside the small
// RequestImage metadata in the core's value type (media bytes never enter it).
struct RequestImageData {
    ImageMediaType media_type = ImageMediaType::none;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::string base64;

    bool present() const noexcept {
        return media_type != ImageMediaType::none && !base64.empty();
    }
};

// "image/jpeg" <-> ImageMediaType, for the model adapters' ImageInput.
ImageMediaType image_media_type_from_name(const std::string& media_type) noexcept;
const char* image_media_type_name(ImageMediaType type) noexcept;

// In-memory frames received over the link on the phone, keyed by the glasses
// event id. Bounded, owner thread only; never written to disk and cleared when
// the link goes down. A phone-side model engine looks images up here while
// answering an infer request (link_image_inputs in link_rpc.hpp).
class LinkImageStore {
public:
    static constexpr std::size_t kCapacity = 4;

    void put(std::uint32_t event_id, RequestImageData image);
    void remove(std::uint32_t event_id);
    void clear() { entries_.clear(); }
    bool get(std::uint32_t event_id, RequestImageData& out) const;
    const RequestImageData* find(std::uint32_t event_id) const;
    bool empty() const noexcept { return entries_.empty(); }
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::deque<std::pair<std::uint32_t, RequestImageData>> entries_;
};

void write_event(std::string& out, const AgentEvent& event);
bool read_event(const json::Value& in, AgentEvent& event);

void write_snapshot(std::string& out, const TaskSnapshot& task);
bool read_snapshot(const json::Value& in, TaskSnapshot& task);

void write_route_request(std::string& out, const TaskRouteRequest& request);
bool read_route_request(const json::Value& in, TaskRouteRequest& request);

void write_route_decision(std::string& out, const TaskRouteDecision& decision);
bool read_route_decision(const json::Value& in, TaskRouteDecision& decision);

// image is written as an optional "image" member only when present, so a
// frame without one is byte-identical to the older text-only protocol. On
// read, image (when given) receives the decoded payload and request.image the
// metadata; error (when given) explains a rejected image ("图片过大", ...).
bool write_inference_request(std::string& out, const InferenceRequest& request,
                             const RequestImageData* image = nullptr,
                             std::string* error = nullptr);
bool read_inference_request(const json::Value& in, InferenceRequest& request,
                            RequestImageData* image = nullptr,
                            std::string* error = nullptr);

void write_decision(std::string& out, const AgentDecision& decision);
bool read_decision(const json::Value& in, AgentDecision& decision);

void write_response(std::string& out, const AgentResponse& response);
bool read_response(const json::Value& in, AgentResponse& response);

}  // namespace agent::link
