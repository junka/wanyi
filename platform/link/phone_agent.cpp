#include "phone_agent.hpp"

namespace agent::link {
namespace {

// The default merge: the answers in order, a sentence break between them.
std::string join_answers(const std::vector<std::string>& answers) {
    std::string out;
    for (const std::string& a : answers) {
        if (a.empty()) continue;
        if (!out.empty()) out += "；";
        out += a;
    }
    return out;
}

}  // namespace

PhoneAgent::PhoneAgent(IInferenceEngine& local, IInferenceEngine* cloud, IPhoneSensors* context,
                       ITaskRouter* router, Note note, std::function<std::string()> engine_error)
    : local_(local), cloud_(cloud), context_(context), router_(router), note_(std::move(note)),
      engine_error_(std::move(engine_error)) {}

PhoneAgent::Job* PhoneAgent::find(RequestId id) noexcept {
    for (Job& j : jobs_) {
        if (j.active && j.id == id) return &j;
    }
    return nullptr;
}

PhoneAgent::Job* PhoneAgent::take_slot() noexcept {
    for (Job& j : jobs_) {
        if (!j.active) return &j;
    }
    return nullptr;
}

RequestId PhoneAgent::fresh_id() noexcept {
    for (;;) {
        const RequestId candidate = next_id_++;
        if (next_id_ == 0) next_id_ = 1;
        bool used = false;
        for (const Job& j : jobs_) {
            if (j.active && j.id == candidate) {
                used = true;
                break;
            }
        }
        if (!used) return candidate;
    }
}

PhoneTier PhoneAgent::choose_tier(const InferenceRequest& request) const {
    // The phone's rule: with no on-device model, or a task or event that opted
    // into cloud sync, the cloud answers when the phone has one; everything
    // else is answered on the device.
    if (cloud_ != nullptr &&
        (cloud_only_ || request.event.sync == SyncScope::cloud ||
         request.task.sync == SyncScope::cloud)) {
        return PhoneTier::cloud;
    }
    return PhoneTier::local;
}

// --- routing -----------------------------------------------------------------

bool PhoneAgent::submit_route(const TaskRouteRequest& request, RequestId& id) noexcept {
    Job* job = take_slot();
    if (job == nullptr) return false;
    *job = Job{};
    job->route = true;
    if (router_ != nullptr) {
        if (!router_->submit(request, job->router_id)) {
            *job = Job{};
            return false;
        }
    } else {
        // No router: continue the active task (the simulator's stub semantics).
        job->router_id = 0;
    }
    job->active = true;
    job->id = fresh_id();
    id = job->id;
    return true;
}

PollStatus PhoneAgent::poll_route(RequestId id, TaskRouteDecision& decision) noexcept {
    Job* job = find(id);
    if (job == nullptr || !job->route) return PollStatus::failed;
    if (job->router_id == 0) {
        // The stub decision: continue the active task.
        decision = TaskRouteDecision{};
        *job = Job{};
        return PollStatus::ready;
    }
    const PollStatus status = router_->poll(job->router_id, decision);
    if (status == PollStatus::pending) return status;
    *job = Job{};
    return status;
}

void PhoneAgent::cancel(RequestId id) noexcept {
    Job* job = find(id);
    if (job == nullptr) return;
    if (job->route) {
        if (job->router_id != 0 && router_ != nullptr) router_->cancel(job->router_id);
    } else {
        IInferenceEngine& engine = engine_for(*job);
        engine.cancel(job->inner);
    }
    *job = Job{};
}

const char* PhoneAgent::failure_detail() const noexcept {
    return last_error_.empty() ? nullptr : last_error_.c_str();
}

// --- inference ---------------------------------------------------------------

bool PhoneAgent::submit(const InferenceRequest& request, RequestId& id) noexcept {
    Job* job = take_slot();
    if (job == nullptr) return false;
    last_error_.clear();
    *job = Job{};
    job->route = false;
    job->tier = choose_tier(request);
    // Step 1: the preprocessing hook. Without one the request is its own part.
    if (preprocessor_) {
        PhoneTask task;
        std::string error;
        if (!preprocessor_(request, task, error)) {
            note("手机预处理失败：" + error);
            *job = Job{};
            ++failed_;
            return false;
        }
        job->parts = task.parts.empty() ? std::vector<InferenceRequest>{request}
                                        : std::move(task.parts);
        job->merge = std::move(task.merge);
    } else {
        job->parts.push_back(request);
    }
    if (job->tier == PhoneTier::cloud) note("手机：交给云端");
    // Step 2 (context + tools) happens inside PhoneContextEngine for both
    // tiers: the cloud model gets the same scene context and phone tools, and
    // its phone-tool calls are answered here; glasses tools still go back.
    if (!submit_part(*job)) {
        *job = Job{};
        ++failed_;
        return false;
    }
    job->active = true;
    job->id = fresh_id();
    id = job->id;
    ++counts_[job->tier == PhoneTier::cloud ? 1 : 0];
    return true;
}

IInferenceEngine& PhoneAgent::engine_for(Job& job) {
    const bool cloud = job.use_cloud && cloud_ != nullptr;
    if (context_ != nullptr) {
        std::unique_ptr<PhoneContextEngine>& wrapper = cloud ? cloud_context_ : context_engine_;
        if (wrapper == nullptr) {
            wrapper = std::make_unique<PhoneContextEngine>(
                cloud ? *cloud_ : local_, *context_,
                [this](const std::string& what) { note(what); });
            wrapper->set_lookup(lookup_);
            wrapper->set_apps(apps_);
        }
        return *wrapper;
    }
    return cloud ? *cloud_ : local_;
}

// Submits the job's current part. False when the engine refused it.
bool PhoneAgent::submit_part(Job& job) {
    if (job.part >= job.parts.size()) return true;  // nothing to submit
    job.use_cloud = job.tier == PhoneTier::cloud && cloud_ != nullptr;
    job.inner = 0;
    return engine_for(job).submit(job.parts[job.part], job.inner);
}

PollStatus PhoneAgent::poll(RequestId id, AgentDecision& decision) noexcept {
    Job* job = find(id);
    if (job == nullptr || job->route) return PollStatus::failed;
    for (;;) {
        if (job->part >= job->parts.size()) {
            // Every part answered: merge and hand the reply back.
            decision = AgentDecision{};
            decision.kind = DecisionKind::reply;
            const std::string merged =
                job->merge ? job->merge(job->answers) : join_answers(job->answers);
            decision.text.assign(merged.c_str(), utf8_cut(merged, decision.text.capacity()));
            *job = Job{};
            return PollStatus::ready;
        }
        AgentDecision d;
        const PollStatus status = engine_for(*job).poll(job->inner, d);
        if (status == PollStatus::pending) return status;
        if (status == PollStatus::failed) {
            IInferenceEngine& engine = engine_for(*job);
            const char* detail = engine.failure_detail();
            if (detail != nullptr && detail[0] != '\0') {
                last_error_ = detail;
            } else if (engine_error_) {
                last_error_ = engine_error_();
            }
            ++failed_;
            if (job->tier == PhoneTier::local) ++fell_back_;
            *job = Job{};
            return PollStatus::failed;
        }
        if (d.kind != DecisionKind::reply) {
            // A glasses tool call (or remote delegation): hand it straight
            // back to the glasses; the next request continues the turn.
            decision = d;
            *job = Job{};
            return PollStatus::ready;
        }
        // This part is answered: keep it, move to the next.
        job->answers.emplace_back(d.text.c_str());
        ++job->part;
        if (job->part < job->parts.size() && !submit_part(*job)) {
            ++failed_;
            if (job->tier == PhoneTier::local) ++fell_back_;
            *job = Job{};
            return PollStatus::failed;
        }
    }
}

}  // namespace agent::link
