#pragma once

// JSON encoding of the core value types that cross the SoC <-> phone link
// (task routing and inference requests, decisions, responses). Decoding is
// strict: a text longer than its fixed capacity, a missing field or an
// unknown enum value fails rather than being cut or guessed, so both ends
// see exactly the same request.

#include "agent/types.hpp"
#include "mini_json.hpp"

#include <string>

namespace agent::link {

namespace json = agent::claude::json;

void write_event(std::string& out, const AgentEvent& event);
bool read_event(const json::Value& in, AgentEvent& event);

void write_snapshot(std::string& out, const TaskSnapshot& task);
bool read_snapshot(const json::Value& in, TaskSnapshot& task);

void write_route_request(std::string& out, const TaskRouteRequest& request);
bool read_route_request(const json::Value& in, TaskRouteRequest& request);

void write_route_decision(std::string& out, const TaskRouteDecision& decision);
bool read_route_decision(const json::Value& in, TaskRouteDecision& decision);

void write_inference_request(std::string& out, const InferenceRequest& request);
bool read_inference_request(const json::Value& in, InferenceRequest& request);

void write_decision(std::string& out, const AgentDecision& decision);
bool read_decision(const json::Value& in, AgentDecision& decision);

void write_response(std::string& out, const AgentResponse& response);
bool read_response(const json::Value& in, AgentResponse& response);

}  // namespace agent::link
