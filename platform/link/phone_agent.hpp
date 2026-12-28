#pragma once

// The phone's side of the link, as a simulated service: it answers the SoC's
// route and infer calls the way a real phone does (LinkService protocol), but
// everything runs in the simulator, so a run needs no iPhone.
//
// It is the phone's agent, not a bare model forwarder. For each inference
// request:
//
//   1. read the glasses' context and append the phone's own sensors by scene
//      (PhoneContextEngine: place, motion, altitude, time);
//   2. offer the model the phone's tools (phone_sensors, phone_lookup) and
//      answer them on the phone without a link round trip;
//   3. choose where to answer, local or cloud (see Tier below);
//   4. fall back: a local failure is answered by the simulated model and
//      counted, so a silent degradation shows in the report.
//
// Tier (the phone's decision; the glasses only ask):
//   local  - the on-device model answers directly. The default.
//   cloud  - when a cloud engine is configured AND the request's task or event
//            opted into cloud sync. The choice is logged and counted.
// A phone with no on-device model (set_cloud_only(true)) sends every request to
// its cloud engine: the wait for the model happens off the device, and the
// phone itself only carries the request and answers. The choice is logged and
// counted like any other.
// Both tiers pass through PhoneContextEngine when sensors are configured (the
// cloud tier gets the same scene context and phone tools as the local one;
// the phone's own tool calls are answered on the phone, glasses tools go back
// to the glasses). The cloud engine is what places go to when it runs; see
// docs/phone-context.md section 2.4.
//
// Routing (semantic task routing) is answered by the phone's router; the
// default is the deterministic stub, and a real phone plugs in its own model.
//
// Preprocessing (splitting a request into parts and merging the answers) is a
// hook: set_preprocessor(). By default there is none, so the request goes
// through whole. The interface is here so splitting can be added without
// touching the link or the SoC.

#include "agent/platform.hpp"
#include "phone_context.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agent::link {

// One request, after the phone's preprocessing: the pieces to send to a
// model, and how to merge their answers. One part is the whole request.
struct PhoneTask {
    std::vector<InferenceRequest> parts;
    // merge: join the answers; empty means the default (sentence breaks).
    std::function<std::string(const std::vector<std::string>&)> merge;
};

// A phone-side preprocessing step between the request and the model: split a
// long or multi-part question, rewrite it, or leave it alone. Null (the
// default) sends the request through whole.
using PhonePreprocessor =
    std::function<bool(const InferenceRequest& request, PhoneTask& task, std::string& error)>;

enum class PhoneTier : std::uint8_t { local, cloud };

// The phone's agent. It answers routing and inference; two thin adapters
// (PhoneRouter, PhoneEngine below) expose it as the two interfaces the core
// and LinkService take, because both declare a cancel(RequestId) and one class
// cannot implement both.
class PhoneAgent {
public:
    using Note = std::function<void(const std::string& what)>;

    // local: the on-device model (required). cloud: the phone's cloud model
    // (may be null). context: the phone's sensors for step 1 (may be null).
    // router: semantic routing (may be null: every event continues its active
    // task, which is what the simulator's stub does).
    // engine_error: a short reason for a failed reply, for the SoC.
    PhoneAgent(IInferenceEngine& local, IInferenceEngine* cloud, IPhoneSensors* context,
               ITaskRouter* router = nullptr, Note note = {},
               std::function<std::string()> engine_error = {});

    // Semantic routing (the phone's own model).
    bool submit_route(const TaskRouteRequest& request, RequestId& id) noexcept;
    PollStatus poll_route(RequestId id, TaskRouteDecision& decision) noexcept;
    // The answer, local or cloud.
    bool submit(const InferenceRequest& request, RequestId& id) noexcept;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept;
    void cancel(RequestId id) noexcept;
    // The backend's diagnostic for the most recent failed part (never secrets).
    const char* failure_detail() const noexcept;

    void set_lookup(IPhoneLookup* lookup) { lookup_ = lookup; }
    void set_apps(IPhoneApps* apps) { apps_ = apps; }
    void set_preprocessor(PhonePreprocessor pre) { preprocessor_ = std::move(pre); }
    // No on-device model: every request goes to the cloud engine (when one is
    // configured). A phone that only forwards work and waits.
    void set_cloud_only(bool on) { cloud_only_ = on; }

    // Counters for the report.
    std::uint32_t local_count() const { return counts_[0]; }
    std::uint32_t cloud_count() const { return counts_[1]; }
    std::uint32_t failed() const { return failed_; }
    std::uint32_t fell_back() const { return fell_back_; }
    std::uint32_t phone_tool_calls() const {
        return context_engine_ != nullptr ? context_engine_->phone_tool_calls() : 0;
    }

private:
    struct Job {
        bool active = false;
        RequestId id = 0;
        PhoneTier tier = PhoneTier::local;
        // An infer runs its parts in order; answers are merged at the end.
        std::vector<InferenceRequest> parts;
        std::vector<std::string> answers;
        std::size_t part = 0;
        RequestId inner = 0;  // the engine's id for the current part
        bool use_cloud = false;  // the current part's tier (preprocessor may change it)
        std::function<std::string(const std::vector<std::string>&)> merge;
        // Routing: the router's id, when routed through a real router.
        bool route = false;
        RequestId router_id = 0;
    };
    static constexpr std::size_t kSlots = 8;

    Job* find(RequestId id) noexcept;
    Job* take_slot() noexcept;
    RequestId fresh_id() noexcept;
    PhoneTier choose_tier(const InferenceRequest& request) const;
    // The engine answering this job (local, wrapped with the phone's context
    // and tools, or the cloud engine).
    IInferenceEngine& engine_for(Job& job);
    // Submits the job's current part; false when the engine refused it.
    bool submit_part(Job& job);
    void note(const std::string& what) const {
        if (note_) note_(what);
    }

    IInferenceEngine& local_;
    IInferenceEngine* cloud_ = nullptr;
    IPhoneSensors* context_ = nullptr;
    ITaskRouter* router_ = nullptr;
    IPhoneLookup* lookup_ = nullptr;
    IPhoneApps* apps_ = nullptr;
    PhonePreprocessor preprocessor_;
    bool cloud_only_ = false;
    Note note_;
    std::function<std::string()> engine_error_;
    std::unique_ptr<PhoneContextEngine> context_engine_;  // local model, created on first use
    std::unique_ptr<PhoneContextEngine> cloud_context_;   // cloud model, created on first use

    std::array<Job, kSlots> jobs_{};
    RequestId next_id_ = 1;
    std::uint32_t counts_[2] = {0, 0};
    std::uint32_t failed_ = 0;
    std::uint32_t fell_back_ = 0;
    std::string last_error_;
};

// ITaskRouter over a PhoneAgent.
class PhoneRouter final : public ITaskRouter {
public:
    explicit PhoneRouter(PhoneAgent& agent) : agent_(agent) {}
    bool submit(const TaskRouteRequest& request, RequestId& id) noexcept override {
        return agent_.submit_route(request, id);
    }
    PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept override {
        return agent_.poll_route(id, decision);
    }
    void cancel(RequestId id) noexcept override { agent_.cancel(id); }

private:
    PhoneAgent& agent_;
};

// IInferenceEngine over a PhoneAgent.
class PhoneEngine final : public IInferenceEngine {
public:
    explicit PhoneEngine(PhoneAgent& agent) : agent_(agent) {}
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        return agent_.submit(request, id);
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        return agent_.poll(id, decision);
    }
    void cancel(RequestId id) noexcept override { agent_.cancel(id); }
    const char* failure_detail() const noexcept override { return agent_.failure_detail(); }

private:
    PhoneAgent& agent_;
};

}  // namespace agent::link
