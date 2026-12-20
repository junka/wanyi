// The host's side of the process boundary (docs/app-host.md §12, step 2).
//
// The mirror of app_client.cpp: everything this file sends the client parses,
// every message it reads the client wrote. The two share only app_ipc.hpp --
// that is what makes the boundary real rather than decorative.

#include "app_process.hpp"

#include "app_ipc.hpp"
#include "card_frame.hpp"
#include "sensors.hpp"

namespace aj = agent::claude::json;

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

namespace agent::glasses {
namespace {

// The fd numbers the host hands the child (app_client.hpp's AppProcessOptions).
constexpr int kChannelFd = 3;
constexpr int kCameraFd = 4;

std::int64_t millis_left(std::chrono::steady_clock::time_point deadline) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                 std::chrono::steady_clock::now())
        .count();
}

}  // namespace

// The host's end of one app process: the channel, the camera ring, the
// callback loop, and the answers to the app's own SocContext calls. There is
// no SocContext implementation here -- the app's context lives in the app
// process (app_client.cpp); this side answers its messages.
struct AppProcess::Impl {
    Config config;
    appipc::Channel channel;
    appipc::SharedRing camera_ring;
    pid_t pid = -1;
    bool alive = false;
    bool ready = false;
    SimTime retry_at = 0;
    // Set by note_crash: the backoff starts from the next tick, not from the
    // crash, because a crash has no host clock of its own (the kill happened
    // outside a tick). restart_if_due arms retry_at on its first look.
    bool backoff_pending = false;
    SimTime backoff_ms = 0;
    std::string last_error;
    LogSink owner_log;
    // The hook table SocNode fills in (devices). Read by serve().
    const AppProcess::Host* host = nullptr;
    Authorizer* auth = nullptr;
    SimTime keep_awake_max_ms = 60000;
    std::uint32_t tick_hz = 60;
    // A copy, because the app's process cannot hold a pointer into the host's.
    mutable SensorReading sensor_snapshot;

    // --- sending ---------------------------------------------------------

    bool send_frame(appipc::Frame& frame) {
        std::string error;
        if (!channel.send(frame, error)) {
            last_error = error;
            return false;
        }
        return true;
    }

    // --- the callback loop ------------------------------------------------

    // Sends `request` and serves the app's own calls until its reply comes
    // back. False on a timeout or protocol failure -- the app is not making
    // progress, which the caller records as a crash.
    bool call(appipc::Frame& request, appipc::Message& reply);
    // One call from the app, answered from the host's devices. Returns the
    // reply to send (unless the call was oneway).
    bool serve(const appipc::Message& message, appipc::Frame& out);
};

// ------------------------------------------------------------- the loop

bool AppProcess::Impl::call(appipc::Frame& request, appipc::Message& reply) {
    if (!send_frame(request)) return false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(config.limits.callback_ms);
    for (;;) {
        const std::int64_t left = millis_left(deadline);
        if (left <= 0) {
            last_error = "callback exceeded " + std::to_string(config.limits.callback_ms) + " ms";
            return false;
        }
        appipc::Frame frame;
        std::string error;
        if (!channel.recv(frame, static_cast<int>(left), error)) {
            last_error = error;
            return false;
        }
        appipc::Message message;
        if (!appipc::parse_message(frame, message)) {
            last_error = "protocol: " + message.error;
            return false;
        }
        if (frame.type == appipc::MsgType::reply) {
            reply = std::move(message);
            return true;
        }
        if (frame.type == appipc::MsgType::call) {
            appipc::Frame answer;
            if (!serve(message, answer)) return false;
            if ((frame.flags & appipc::kFlagOneway) == 0 && !send_frame(answer)) return false;
            continue;
        }
        last_error = "protocol: type " + std::to_string(static_cast<int>(frame.type)) +
                     " while waiting for a reply";
        return false;
    }
}

bool AppProcess::Impl::serve(const appipc::Message& message, appipc::Frame& out) {
    const std::string op = message.op();
    out = appipc::Frame{};
    out.type = appipc::MsgType::reply;
    std::string extra;
    const Authorizer& auth = *this->auth;
    auto deny = [&](AppCapability cap, const char* why) {
        if (owner_log) {
            owner_log(0, "应用宿主", "应用[" + config.name + "] " + capability_name(cap) +
                                         " 被拒绝（" + why + "）");
        }
        extra = ",\"error\":\"denied\"";
        appipc::append_member(extra, "cap", capability_name(cap));
        out.json = appipc::reply_payload(message.seq(), false, extra);
    };
    if (op == "show") {
        if (!auth.check(AppCapability::display_toast)) return deny(AppCapability::display_toast, "show"), true;
        if (host != nullptr && host->show) host->show(message.text("text"));
    } else if (op == "speak") {
        if (!auth.check(AppCapability::audio_speak)) return deny(AppCapability::audio_speak, "speak"), true;
        if (host != nullptr && host->speak) host->speak(message.text("text"));
    } else if (op == "log") {
        if (host != nullptr && host->log) host->log(message.text("text"));
    } else if (op == "keep_awake") {
        if (host != nullptr && host->keep_awake) {
            SimTime ms = static_cast<SimTime>(message.number("ms", 0));
            if (ms > keep_awake_max_ms) {
                if (owner_log) {
                    owner_log(0, "应用宿主",
                              config.name + "：keep_awake " + std::to_string(ms) + " ms 超过授权 " +
                                  std::to_string(keep_awake_max_ms) + " ms，已截断");
                }
                ms = keep_awake_max_ms;
            }
            host->keep_awake(ms);
        }
    } else if (op == "clear_card") {
        const auto layer = static_cast<HudLayer>(static_cast<int>(message.number("layer", 0)));
        const AppCapability cap = layer == HudLayer::app ? AppCapability::display_app
                              : layer == HudLayer::toast ? AppCapability::display_toast
                              : AppCapability::display_alert;
        if (!auth.check_layer(layer)) return deny(cap, "layer not granted"), true;
        // The app layer belongs to the front app (docs §8): a background app
        // cannot clear the foreground app's card.
        if (layer == HudLayer::app && host != nullptr && host->foreground && !host->foreground()) {
            if (owner_log) owner_log(0, "应用宿主", "应用[" + config.name + "] display.app 被拒绝（不在前台）");
            extra = ",\"error\":\"denied\"";
            appipc::append_member(extra, "cap", capability_name(AppCapability::display_app));
            out.json = appipc::reply_payload(message.seq(), false, extra);
            return true;
        }
        if (host != nullptr && host->clear_card) host->clear_card(layer);
    } else if (op == "release_focus") {
        if (host != nullptr && host->release_focus) host->release_focus();
    } else if (op == "show_card") {
        CardFrame frame;
        std::string decode_error;
        const auto layer = static_cast<HudLayer>(static_cast<int>(message.number("layer", 0)));
        const AppCapability cap = layer == HudLayer::app ? AppCapability::display_app
                              : layer == HudLayer::toast ? AppCapability::display_toast
                              : AppCapability::display_alert;
        if (!auth.check_layer(layer)) return deny(cap, "layer not granted"), true;
        if (!decode_card_frame(message.frame.binary.data(), message.frame.binary.size(), frame,
                               decode_error)) {
            last_error = "card refused: " + decode_error;
            if (owner_log) owner_log(0, "应用宿主", config.name + "：卡片被拒绝：" + decode_error);
        } else if (host != nullptr && host->show_card) {
            host->show_card(layer, std::move(frame.card));
        }
    } else if (op == "ask") {
        if (!auth.check(AppCapability::agent_ask)) return deny(AppCapability::agent_ask, "ask"), true;
        if (host != nullptr && host->ask) {
            const auto where = static_cast<Escalation>(static_cast<int>(message.number("escalation", 0)));
            appipc::append_number(extra, "id", host->ask(message.text("text"), where));
        }
    } else if (op == "utterance" || op == "claim_utterance") {
        if (!auth.check(AppCapability::voice_hear)) return deny(AppCapability::voice_hear, "voice"), true;
        if (host != nullptr && host->utterance) {
            appipc::append_member(extra, "text", host->utterance(op == "claim_utterance"));
        }
    } else if (op == "phone_connected") {
        if (!auth.check(AppCapability::link_status)) return deny(AppCapability::link_status, "status"), true;
        appipc::append_bool(extra, "value",
                            host != nullptr && host->phone_connected && host->phone_connected());
    } else if (op == "can_see_locally" || op == "can_see_in_cloud") {
        // The vision capability boundary (vision_policy.hpp) is part of the
        // ask path: what the agent may be asked about the frame.
        if (!auth.check(AppCapability::agent_ask)) return deny(AppCapability::agent_ask, "ask"), true;
        const auto task = static_cast<VlmTask>(static_cast<int>(message.number("task", 0)));
        const bool local = op == "can_see_locally";
        const bool allowed = host != nullptr &&
                             (local ? (host->can_see_locally && host->can_see_locally(task))
                                    : (host->can_see_in_cloud && host->can_see_in_cloud(task)));
        appipc::append_bool(extra, "value", allowed);
    } else if (op == "vision_side") {
        // The one tier for a fixed visual task: local, phone, cloud or none.
        if (!auth.check(AppCapability::agent_ask)) return deny(AppCapability::agent_ask, "ask"), true;
        const auto task = static_cast<VlmTask>(static_cast<int>(message.number("task", 0)));
        const auto side = host != nullptr && host->vision_side ? host->vision_side(task)
                                                                : VisionSide::none;
        appipc::append_number(extra, "value", static_cast<double>(static_cast<int>(side)));
    } else if (op == "hand_off") {
        const std::string kind = message.text("kind");
        if (!auth.check(AppCapability::link_handoff, kind)) {
            return deny(AppCapability::link_handoff, "kind"), true;
        }
        const bool allowed = host != nullptr && host->hand_off &&
                             host->hand_off(kind, message.text("payload"));
        appipc::append_bool(extra, "value", allowed);
    } else if (op == "sensor") {
        const std::string id = message.text("id");
        if (!auth.check(AppCapability::sensor_read, id)) {
            return deny(AppCapability::sensor_read, "id"), true;
        }
        const SensorReading* reading =
            host != nullptr && host->sensor ? host->sensor(id) : nullptr;
        if (reading != nullptr) sensor_snapshot = *reading;
        if (reading == nullptr) {
            appipc::append_bool(extra, "found", false);
        } else {
            appipc::append_bool(extra, "found", true);
            appipc::append_number(extra, "t", static_cast<double>(sensor_snapshot.t));
            appipc::append_number(extra, "count", static_cast<double>(sensor_snapshot.count));
        }
    } else {
        last_error = "protocol: unknown op '" + op + "'";
        return false;
    }
    out.json = appipc::reply_payload(message.seq(), true, extra);
    return true;
}

// ------------------------------------------------------------- construction

AppProcess::AppProcess(Config config)
    : impl_(std::make_unique<Impl>()),
      name_(config.name.empty() ? config.executable : config.name),
      dev_grant_(config.grant),
      limits_(config.limits),
      log_(config.log) {
    if (config.use_manifest) {
        const GrantRecord* record = config.has_record ? &config.record : nullptr;
        authorizer_ = Authorizer::derive(config.manifest, config.policy, record);
    } else {
        EffectiveGrant dev;
        dev.camera = dev_grant_.camera;
        dev.camera_w = dev_grant_.camera_w;
        dev.camera_h = dev_grant_.camera_h;
        dev.camera_fps = 10;
        dev.camera_slots = dev_grant_.camera_slots;
        dev.audio_speak = dev_grant_.speak;
        dev.agent_ask = dev_grant_.ask;
        dev.link_handoff = dev_grant_.handoff;
        dev.handoff_kinds = dev_grant_.handoff_kinds;
        dev.display_toast = dev_grant_.toast;
        dev.display_app = dev_grant_.app_layer;
        dev.voice_hear = dev_grant_.voice_hear;
        dev.link_status = dev_grant_.link_status;
        dev.sensors = dev_grant_.sensors;
        dev.tick_hz = dev_grant_.tick_hz;
        dev.keep_awake_max_ms = dev_grant_.keep_awake_max_ms;
        authorizer_ = Authorizer::for_dev(dev, config.policy);
    }
    impl_->owner_log = log_;
    impl_->config = std::move(config);
    impl_->config.name = name_;
    impl_->auth = &authorizer_;
    impl_->keep_awake_max_ms = dev_grant_.keep_awake_max_ms;
    impl_->tick_hz = dev_grant_.tick_hz;
}

AppProcess::~AppProcess() { stop(); }

void AppProcess::set_host(Host host) {
    host_ = std::move(host);
    impl_->host = &host_;
}

const char* AppProcess::name() const { return name_.c_str(); }
bool AppProcess::running() const { return impl_->alive; }
long AppProcess::pid() const { return static_cast<long>(impl_->pid); }
std::uint32_t AppProcess::crashes() const { return crashes_; }
std::uint32_t AppProcess::restarts() const { return restarts_; }
const std::string& AppProcess::last_error() const { return last_error_; }

bool AppProcess::start(std::string& error) {
    if (impl_->alive) {
        error = "already running";
        return false;
    }
    appipc::Channel host_side, app_side;
    if (!appipc::Channel::pair(host_side, app_side, error)) return false;

    const EffectiveGrant& grant = authorizer_.grant();
    if (grant.camera) {
        appipc::SharedRing::Geometry geometry;
        geometry.slot_count = grant.camera_slots;
        geometry.slot_bytes = grant.camera_w * grant.camera_h * 3;
        if (!impl_->camera_ring.create(geometry, error)) return false;
    }

    impl_->retry_at = 0;
    const pid_t pid = ::fork();
    if (pid < 0) {
        error = std::string("fork: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0) {
        // Child. Only the channel and the camera ring outlive exec, on the
        // two numbers the client expects; everything else of the host's is
        // gone with the exec.
        ::dup2(app_side.fd(), kChannelFd);
        // fd 4 only when the camera was granted: an app without the
        // permission has no ring to map (docs/app-host.md §6.5).
        if (grant.camera) ::dup2(impl_->camera_ring.fd(), kCameraFd);
        std::string exe = impl_->config.executable;
        char* argv[] = {const_cast<char*>(exe.c_str()), nullptr};
        // The child gets exactly the environment it was configured with --
        // nothing inherited, so the host's variables (API keys among them) do
        // not leak into an app.
        std::vector<std::string> env = impl_->config.env;
        std::vector<char*> envp;
        for (std::string& entry : env) envp.push_back(const_cast<char*>(entry.c_str()));
        envp.push_back(nullptr);
        ::execve(exe.c_str(), argv, envp.data());
        ::_exit(127);  // exec failed; the parent sees the channel close
    }
    // Parent.
    app_side.close();
    impl_->pid = pid;
    impl_->channel = std::move(host_side);

    // The app's identity comes from the kernel, not from the app. SO_PEERCRED
    // is useless here: it reports the pid that created the pair, which is this
    // host. SCM_CREDENTIALS on each message is the pid that actually sent it,
    // so the `ready` we are about to read must come from the child we forked
    // (docs/app-host.md §5.1: never trust an app's self-description).
    if (!impl_->channel.request_peer_credentials(error)) {
        stop();
        return false;
    }

    // hello: the protocol and the grant -- the host's ruling, not the app's
    // request.
    appipc::Frame hello;
    hello.type = appipc::MsgType::hello;
    std::string json = "{\"proto\":1";
    appipc::append_member(json, "app", name_);
    appipc::append_bool(json, "camera", grant.camera);
    appipc::append_number(json, "camera_w", static_cast<double>(grant.camera_w));
    appipc::append_number(json, "camera_h", static_cast<double>(grant.camera_h));
    appipc::append_number(json, "camera_slots", static_cast<double>(grant.camera_slots));
    appipc::append_number(json, "tick_hz", static_cast<double>(grant.tick_hz));
    appipc::append_number(json, "keep_awake_max_ms", static_cast<double>(grant.keep_awake_max_ms));
    appipc::append_bool(json, "speak", grant.audio_speak);
    appipc::append_bool(json, "ask", grant.agent_ask);
    appipc::append_bool(json, "handoff", grant.link_handoff);
    appipc::append_bool(json, "toast", grant.display_toast);
    appipc::append_bool(json, "app_layer", grant.display_app);
    appipc::append_bool(json, "voice_hear", grant.voice_hear);
    appipc::append_bool(json, "link_status", grant.link_status);
    json += ",\"kinds\":[";
    for (std::size_t i = 0; i < grant.handoff_kinds.size(); ++i) {
        if (i > 0) json += ',';
        appipc::append_string_raw(json, grant.handoff_kinds[i]);
    }
    json += "],\"sensors\":[";
    for (std::size_t i = 0; i < grant.sensors.size(); ++i) {
        if (i > 0) json += ',';
        appipc::append_string_raw(json, grant.sensors[i]);
    }
    json += "],\"caps\":[";
    bool first_cap = true;
    for (int i = 0; i < static_cast<int>(AppCapability::count); ++i) {
        const auto cap = static_cast<AppCapability>(i);
        bool allowed = authorizer_.check(cap);
        if (cap == AppCapability::sensor_read) allowed = !grant.sensors.empty();
        if (cap == AppCapability::link_handoff) allowed = grant.link_handoff && !grant.handoff_kinds.empty();
        if (!allowed) continue;
        if (!first_cap) json += ',';
        first_cap = false;
        appipc::append_string_raw(json, capability_name(cap));
    }
    json += "]}";
    hello.json = std::move(json);
    if (!impl_->send_frame(hello)) {
        error = "hello: " + impl_->last_error;
        stop();
        return false;
    }

    appipc::Frame frame;
    std::string recv_error;
    if (!impl_->channel.recv(frame, static_cast<int>(limits_.handshake_ms), recv_error)) {
        error = "no ready from the app: " + recv_error;
        stop();
        return false;
    }
    appipc::Message ready;
    if (!appipc::parse_message(frame, ready)) {
        error = "ready: " + ready.error;
        stop();
        return false;
    }
    if (frame.type != appipc::MsgType::ready) {
        error = "the app's first message was not ready";
        stop();
        return false;
    }
    // The kernel said who sent `ready`: it must be the child this host forked,
    // not something the app talked into relaying for it.
    if (impl_->channel.peer_pid() != 0 && impl_->channel.peer_pid() != impl_->pid) {
        error = "ready came from pid " + std::to_string(impl_->channel.peer_pid()) +
                ", not the child " + std::to_string(impl_->pid);
        stop();
        return false;
    }
    // The app may give its own name; the executable's is only a guess.
    const aj::Value* declared_name = ready.root.get("name");
    if (declared_name != nullptr && !declared_name->str().empty()) name_ = declared_name->str();
    impl_->config.name = name_;
    // What it wants, cached: the host dispatches from this and never asks a
    // frozen process anything (see app_process.hpp).
    reasons_.clear();
    labels_.clear();
    launch_words_.clear();
    if (const aj::Value* wants = ready.root.get("wants");
        wants != nullptr && wants->kind == aj::Value::Kind::object) {
        if (const aj::Value* list = wants->get("reasons"); list != nullptr) {
            for (const aj::Value& v : list->array) {
                if (v.kind != aj::Value::Kind::string) continue;
                for (int i = 0; i <= static_cast<int>(TriggerReason::sensor); ++i) {
                    const auto reason = static_cast<TriggerReason>(i);
                    if (v.string == reason_name(reason)) reasons_.push_back(reason);
                }
            }
        }
        if (const aj::Value* list = wants->get("labels"); list != nullptr) {
            for (const aj::Value& v : list->array) {
                Label label = Label::none;
                if (v.kind == aj::Value::Kind::string && parse_label(v.string, label)) {
                    labels_.push_back(label);
                }
            }
        }
        if (const aj::Value* list = wants->get("launch_words"); list != nullptr) {
            for (const aj::Value& v : list->array) {
                if (v.kind == aj::Value::Kind::string) launch_words_.push_back(v.string);
            }
        }
    }
    impl_->alive = true;
    impl_->ready = true;
    impl_->backoff_ms = 0;
    impl_->backoff_pending = false;
    impl_->retry_at = 0;
    return true;
}

void AppProcess::stop() {
    if (impl_->pid <= 0) {
        impl_->channel.close();
        impl_->camera_ring.reset();
        return;
    }
    {
        appipc::Frame bye;
        bye.type = appipc::MsgType::bye;
        bye.json = "{}";
        (void)impl_->send_frame(bye);
    }
    impl_->channel.close();
    // A short grace period, then SIGKILL: an app that ignores `bye` has not
    // earned a longer wait (docs/app-host.md §7.1).
    for (int i = 0; i < 50; ++i) {
        int status = 0;
        if (::waitpid(impl_->pid, &status, WNOHANG) == impl_->pid) {
            impl_->pid = -1;
            impl_->alive = false;
            impl_->camera_ring.reset();
            return;
        }
        ::usleep(1000);
    }
    ::kill(impl_->pid, SIGKILL);
    int status = 0;
    ::waitpid(impl_->pid, &status, 0);
    impl_->pid = -1;
    impl_->alive = false;
    impl_->camera_ring.reset();
}

void AppProcess::restart_if_due(SimTime now) {
    if (impl_->alive || impl_->config.executable.empty()) return;
    if (impl_->backoff_pending) {
        // The crash happened outside a tick (the kill is wall clock), so the
        // backoff is armed on the first tick that sees the app gone rather
        // than from a clock the crash did not have.
        impl_->backoff_pending = false;
        impl_->retry_at = now + impl_->backoff_ms;
        return;
    }
    if (impl_->retry_at != 0 && now < impl_->retry_at) return;
    std::string error;
    if (start(error)) {
        ++restarts_;
        return;
    }
    last_error_ = error;
    impl_->backoff_ms = impl_->backoff_ms == 0 ? limits_.restart_backoff_ms
                                               : std::min(impl_->backoff_ms * 2,
                                                          limits_.restart_backoff_max_ms);
    impl_->retry_at = now + impl_->backoff_ms;
    if (log_) {
        log_(now, "应用宿主", name_ + "：重启失败（" + error + "），" +
                                  std::to_string(impl_->backoff_ms) + " ms 后再试");
    }
}

void AppProcess::push_camera_frame(const Frame& frame) {
    if (!impl_->alive || !impl_->camera_ring.valid()) return;
    if (!authorizer_.check(AppCapability::camera_frames)) return;
    impl_->camera_ring.write(frame.rgb.data(), frame.rgb.size());
}

bool AppProcess::camera_allowed() const { return authorizer_.check(AppCapability::camera_frames); }

bool AppProcess::camera_ring_has_frame() const {
    return impl_->camera_ring.published_seq() > 0;
}

void AppProcess::clear_camera_ring() {
    // Zero the whole mapping, header included: the app's read then sees
    // write_seq == 0 and gets nothing, not a stale picture (docs §4.6).
    if (impl_->camera_ring.valid()) impl_->camera_ring.zero();
}

// ---------------------------------------------------------------- SocApp

bool AppProcess::wants(const Trigger& trigger) const {
    // What the app declared at startup (SocApp::describe): a frozen process
    // cannot be asked per event, and a round trip per app per event is not a
    // design. An app that declared nothing is not dispatched at all.
    bool reason = false;
    for (TriggerReason r : reasons_) {
        if (r == trigger.reason) reason = true;
    }
    if (!reason) return false;
    if (!labels_.empty() && trigger.reason == TriggerReason::perception) {
        bool label = false;
        for (Label l : labels_) {
            if (l == trigger.label) label = true;
        }
        if (!label) return false;
    }
    return true;
}

bool AppProcess::wants_utterance(const std::string& words) const {
    for (const std::string& word : launch_words_) {
        if (!word.empty() && words.find(word) != std::string::npos) return true;
    }
    return false;
}

bool AppProcess::on_suspend(SocStateWriter& out) {
    if (!impl_->alive) return false;
    appipc::Frame request;
    request.type = appipc::MsgType::call;
    request.json = appipc::call_payload(0, "suspend");
    appipc::Message reply;
    if (!impl_->call(request, reply)) {
        note_crash();
        return false;
    }
    if (!reply.boolean("saved", false)) return false;
    const std::vector<std::uint8_t>& payload = reply.frame.binary;
    if (payload.size() < 4 || payload.size() > kSocStateCap) {
        // The app's payload starts with its own version word (SocStateWriter
        // reserves it), so anything shorter is not a payload at all.
        last_error_ = "state is " + std::to_string(payload.size()) + " bytes, cap " +
                      std::to_string(kSocStateCap);
        return false;
    }
    // The app's payload is opaque to the host, and across a process the version
    // word is the app's own layout rather than SocStateWriter's. But `out` (the
    // host's writer) reserves a version word of its own at the front, so the
    // app's word is carried over into it and the rest is copied after it --
    // otherwise the app would be handed a version 0 it never wrote, and the
    // state it saved would be discarded on restore.
    const std::uint32_t version = static_cast<std::uint32_t>(payload[0]) |
                                  (static_cast<std::uint32_t>(payload[1]) << 8) |
                                  (static_cast<std::uint32_t>(payload[2]) << 16) |
                                  (static_cast<std::uint32_t>(payload[3]) << 24);
    out.set_version(version);
    for (std::size_t i = 4; i < payload.size(); ++i) {
        if (!out.put_u8(payload[i])) return false;
    }
    // Unlike an in-process app, this one can really go away: the bytes are
    // saved, so there is nothing left to keep in memory. Ending the process is
    // what makes an eviction cost what the design says it costs (§4.10), and
    // what makes the `restored` resume a genuine cold start rather than a
    // formality -- the app's constructor runs again.
    stop();
    return true;
}

void AppProcess::on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) {
    if (!impl_->alive) {
        // Evicted: the process was stopped with its state, so coming back is a
        // cold start. A failure here leaves it down and the host's backoff
        // retry owns it, where a crash would be counted.
        std::string error;
        if (!start(error)) {
            last_error_ = "restart for resume: " + error;
            if (log_) log_(0, "应用宿主", name_ + "：恢复时启动失败（" + error + "）");
            return;
        }
    }
    appipc::Frame request;
    request.type = appipc::MsgType::call;
    std::string extra;
    appipc::append_number(extra, "why", static_cast<double>(why));
    appipc::append_number(extra, "away_ms", static_cast<double>(away_ms));
    request.json = appipc::call_payload(0, "resume", extra);
    // The state goes back verbatim, version word included: the app's layout is
    // the app's business, and after an eviction the host is the only place it
    // survived. The reader already holds the app's own version word at the
    // front (on_suspend carried it into the host's writer), so its bytes are
    // exactly the payload the app wrote.
    //
    // A restored resume implies the process was started again (AppProcess is
    // started lazily by restart_if_due on the tick after the focus change), so
    // the app here is a fresh process that has just completed its handshake.
    if (why == ResumeReason::restored && in.ok() && in.size() > 0) {
        request.binary.assign(in.data(), in.data() + in.size());
    }
    appipc::Message reply;
    if (!impl_->call(request, reply)) note_crash();
}

void AppProcess::on_trigger(const Trigger& trigger, const SceneResult* scene, SocContext& ctx) {
    (void)ctx;
    if (!impl_->alive) {
        // Nothing to hand the event to. The host will restart the app on its
        // next tick after the backoff; this trigger is not queued for it.
        restart_if_due(host_.now ? host_.now() : 0);
        return;
    }
    appipc::Frame request;
    request.type = appipc::MsgType::call;
    std::string extra;
    appipc::append_number(extra, "reason", static_cast<double>(trigger.reason));
    appipc::append_number(extra, "label", static_cast<double>(trigger.label));
    appipc::append_number(extra, "score", static_cast<double>(trigger.score));
    appipc::append_member(extra, "detail", std::string(trigger.detail));
    appipc::append_bool(extra, "has_scene", scene != nullptr);
    if (scene != nullptr) {
        appipc::append_member(extra, "caption", scene->caption);
        appipc::append_member(extra, "name", scene->name);
        appipc::append_member(extra, "text", scene->text);
        appipc::append_number(extra, "confidence", static_cast<double>(scene->confidence));
        appipc::append_number(extra, "text_x", scene->text_x);
        appipc::append_number(extra, "text_y", scene->text_y);
    }
    request.json = appipc::call_payload(0, "trigger", extra);
    appipc::Message reply;
    if (!impl_->call(request, reply)) note_crash();
}

void AppProcess::on_tick(SimTime now, SocContext& ctx) {
    (void)ctx;
    if (!impl_->alive) {
        // A crashed app is not ticked, but the host keeps offering to bring it
        // back: that is what the backoff is for.
        restart_if_due(now);
        return;
    }
    // The head goes with the tick: the app polls ctx.head_input() and cannot
    // ask for it separately (there is no round trip inside a callback).
    const HeadInput head = host_.head_input ? host_.head_input() : HeadInput{};
    appipc::Frame request;
    request.type = appipc::MsgType::call;
    std::string extra;
    appipc::append_number(extra, "now", static_cast<double>(now));
    appipc::append_number(extra, "yaw", head.yaw_deg);
    appipc::append_number(extra, "pitch", head.pitch_deg);
    appipc::append_number(extra, "rate", head.rate);
    appipc::append_number(extra, "still_ms", static_cast<double>(head.still_ms));
    request.json = appipc::call_payload(0, "tick", extra);
    appipc::Message reply;
    if (!impl_->call(request, reply)) note_crash();
}

bool AppProcess::on_reply(const AgentResponse& response, Escalation answered_by, SocContext& ctx) {
    (void)ctx;
    if (!impl_->alive) return false;
    appipc::Frame request;
    request.type = appipc::MsgType::call;
    std::string extra;
    appipc::append_number(extra, "event_id", static_cast<double>(response.event_id));
    appipc::append_member(extra, "text", response.text.c_str());
    appipc::append_number(extra, "answered_by", static_cast<double>(answered_by));
    appipc::append_bool(extra, "is_error", response.is_error);
    request.json = appipc::call_payload(0, "reply", extra);
    appipc::Message reply;
    if (!impl_->call(request, reply)) {
        note_crash();
        return false;
    }
    return reply.boolean("handled", false);
}

bool AppProcess::revoke_capability(AppCapability cap, const std::string& detail) {
    const std::string cap_name = capability_name(cap);
    if (!authorizer_.revoke(cap, detail)) return false;
    if (cap == AppCapability::camera_frames) clear_camera_ring();
    // Persist the revocation if a store was configured (decision false for
    // the whole capability).
    if (!impl_->config.grant_store_path.empty() && impl_->config.use_manifest && detail.empty()) {
        GrantRecord record = impl_->config.record;
        record.decisions[cap_name] = false;
        std::string store_error;
        GrantStore store(impl_->config.grant_store_path);
        if (!store.upsert(record, store_error)) {
            if (impl_->owner_log) impl_->owner_log(0, "应用宿主", "授权写盘失败：" + store_error);
        } else {
            impl_->config.record = record;
        }
    }
    // Tell the running app (it may ignore it; the host enforces regardless).
    if (impl_->alive && impl_->channel.valid()) {
        appipc::Frame event;
        event.type = appipc::MsgType::event;
        std::string json = "{\"event\":\"grant_changed\"";
        appipc::append_bool(json, "granted", false);
        appipc::append_member(json, "cap", cap_name);
        json += '}';
        event.json = std::move(json);
        std::string send_error;
        (void)impl_->channel.send(event, send_error);
    }
    if (impl_->owner_log) {
        impl_->owner_log(0, "应用宿主", "应用[" + name_ + "] " + cap_name + " 已被撤销");
    }
    return true;
}

bool AppProcess::restore_capability(AppCapability cap, const std::string& detail) {
    const std::string cap_name = capability_name(cap);
    if (!authorizer_.restore(cap, detail)) return false;
    if (impl_->alive && impl_->channel.valid()) {
        appipc::Frame event;
        event.type = appipc::MsgType::event;
        std::string json = "{\"event\":\"grant_changed\"";
        appipc::append_bool(json, "granted", true);
        appipc::append_member(json, "cap", cap_name);
        json += '}';
        event.json = std::move(json);
        std::string send_error;
        (void)impl_->channel.send(event, send_error);
    }
    if (impl_->owner_log) {
        impl_->owner_log(0, "应用宿主", "应用[" + name_ + "] " + cap_name + " 已恢复");
    }
    return true;
}

const Authorizer& AppProcess::authorizer() const { return authorizer_; }

void AppProcess::note_crash() {
    // The process stopped answering a callback: it did not exit cleanly, it
    // never ran on_suspend, and it must not be counted as an eviction. Kill
    // it, so there is nothing half-alive left to call, and record the crash
    // (docs/app-host.md §7.1, §13).
    ++crashes_;
    last_error_ = impl_->last_error.empty() ? "the app stopped answering" : impl_->last_error;
    if (log_) log_(0, "应用宿主", name_ + "：崩溃（" + last_error_ + "）");
    impl_->alive = false;
    if (impl_->pid > 0) {
        ::kill(impl_->pid, SIGKILL);
        int status = 0;
        ::waitpid(impl_->pid, &status, 0);
        impl_->pid = -1;
    }
    impl_->channel.close();
    impl_->camera_ring.reset();
    impl_->backoff_ms = impl_->backoff_ms == 0 ? limits_.restart_backoff_ms
                                               : std::min(impl_->backoff_ms * 2,
                                                          limits_.restart_backoff_max_ms);
    // The kill is wall clock, outside the simulator's clock, so the backoff is
    // armed on the next tick that sees the app gone (restart_if_due) rather
    // than from a `now` this function does not have.
    impl_->backoff_pending = true;
    impl_->retry_at = 0;
}

}  // namespace agent::glasses
