#pragma once

// The host's side of the process boundary (docs/app-host.md §12, step 2): a
// SocApp that runs in its own process, reached only through app_ipc.hpp.
//
// The host still treats it as a SocApp -- AppHost's focus, freeze, capacity and
// pressure logic is unchanged -- but every callback is now a message, and the
// app's SocContext is served from here. Its pair is app_client.cpp, inside the
// child; the two share only the wire format.
//
// What is real here:
//
//   - The process is real: fork/exec, its own address space, and the sender's
//     pid checked per message against the child the host forked (SO_PASSCRED +
//     SCM_CREDENTIALS -- SO_PEERCRED would only name the pair's creator), so an
//     app cannot claim to be another (docs/app-host.md §5.1).
//   - The camera is a memfd ring, written only while the app is in front: a
//     frozen app's ring stops advancing and reads as no frame (§4.6).
//   - Killing is real: an app that stops answering a callback is SIGKILLed
//     (§7.1), and a crash is counted as a crash, not as an eviction (§13).
//   - State crosses as bytes the app wrote: on_suspend's payload goes back
//     verbatim on a restore, and the host never interprets it.
//
// Two things are deliberately not done yet: the app is not sandboxed (step 3:
// seccomp/Landlock), and the card rides in the message's binary tail rather
// than a second ring (§5.4) -- same bytes, same 1 MiB cap, one copy more.
//
// A process-mode app cannot be asked anything at load time beyond what it
// volunteers: it is (or becomes) SIGSTOPped, and a frozen process answers
// nothing. So the app **declares** at startup what it wants -- trigger reasons,
// labels and launch words -- in SocApp::describe(), and the host answers
// wants() / wants_utterance() from that cache. That is a consequence of the
// process model, not a shortcut: it is the same reason the in-process launcher
// asks a frozen app a side-effect-free question before bringing it forward.

#include "app_api.hpp"
#include "app_ipc.hpp"
#include "app_permissions.hpp"
#include "devices.hpp"  // LogSink

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

// The development override of the effective grant (docs/app-host.md §6.5).
// Production apps derive their grant from manifest ∩ policy ∩ GrantRecord; a
// test or the CLI's `--app` without a manifest uses this directly. `ask` is off
// by default: asking the agent can leave the device (phone/cloud).
struct AppGrant {
    bool camera = false;
    std::uint32_t camera_w = 160;
    std::uint32_t camera_h = 90;
    std::uint32_t camera_slots = 2;
    std::uint32_t tick_hz = 60;
    SimTime keep_awake_max_ms = 60000;
    bool speak = false;
    bool ask = false;
    bool handoff = false;
    std::vector<std::string> handoff_kinds{"pay", "open_link", "order"};
    bool toast = false;
    // The app card layer is the ordinary UI surface of a dev app; the voice
    // and link-status capabilities are opt-in even in dev mode.
    bool app_layer = true;
    bool voice_hear = false;
    bool link_status = false;
    std::vector<std::string> sensors;
};

// Per-app limits the host enforces (docs/app-host.md §7).
struct AppLimits {
    // Wall clock for one callback, then SIGKILL. Wall clock and not virtual
    // time on purpose: the point is to catch a process that stopped making
    // progress, and a separate process does not share the simulator's clock.
    SimTime callback_ms = 200;
    SimTime handshake_ms = 5000;
    // A crashed app is not restarted for this long, doubling to the cap.
    SimTime restart_backoff_ms = 1000;
    SimTime restart_backoff_max_ms = 30000;
};

class AppProcess final : public SocApp {
public:
    // The host's devices, as the app's SocContext needs them. SocNode fills
    // these in (it owns the devices); an unset hook answers as "denied"/"no".
    struct Host {
        std::function<void(const std::string&)> show;
        std::function<void(const std::string&)> speak;
        std::function<std::uint32_t(const std::string&, Escalation)> ask;
        std::function<void(const std::string&)> log;
        // Whether the app may see the camera right now (focus, §4.6).
        std::function<bool()> camera_granted;
        std::function<bool()> foreground;
        std::function<void(SimTime)> keep_awake;
        std::function<std::string(bool claim)> utterance;
        std::function<bool()> phone_connected;
        std::function<bool(VlmTask)> can_see_locally;
        std::function<bool(VlmTask)> can_see_in_cloud;
        std::function<VisionSide(VlmTask)> vision_side;
        std::function<bool(const std::string&, const std::string&)> hand_off;
        std::function<void(HudLayer, HudCard)> show_card;
        std::function<void(HudLayer)> clear_card;
        std::function<void()> release_focus;
        std::function<const SensorReading*(const std::string&)> sensor;
        std::function<SimTime()> now;
        std::function<HeadInput()> head_input;
    };

    struct Config {
        std::string executable;  // the app program (an absolute path)
        std::string name;        // for logs before the app gives its own name
        // Dev override used when `use_manifest` is false.
        AppGrant grant;
        // Production mode (docs/app-host.md §6.5): the grant is derived from
        // manifest ∩ policy ∩ record. `record` absent/mismatched grants nothing.
        bool use_manifest = false;
        AppManifest manifest;
        Policy policy;
        bool has_record = false;
        GrantRecord record;
        // When set, a runtime revocation is also written to this GrantStore
        // (upsert of the record with the capability's decision set false).
        std::string grant_store_path;
        AppLimits limits;
        LogSink log;
        // The child's environment, "KEY=VALUE" each. Empty by default: a
        // process app gets nothing it was not handed, the same discipline as
        // the fds it inherits.
        std::vector<std::string> env;
    };

    explicit AppProcess(Config config);
    ~AppProcess() override;

    void set_host(Host host);

    // fork/exec the app, hand it fd 3 (channel) and fd 4 (camera ring), and
    // wait for `ready`. False with `error` set; nothing is left running.
    bool start(std::string& error);
    // Say bye and reap (SIGKILL after a short grace period). Idempotent.
    void stop();
    // After a crash: start again once the backoff has elapsed. Called from
    // on_tick while the app is down; does nothing while it is alive.
    void restart_if_due(SimTime now);

    bool running() const;
    // The child's pid, or -1 once it has been reaped. Exposed so a test can
    // tell "marked dead" from "actually gone": a host that only flipped a flag
    // would still leave the process there (and the pid would still be > 0).
    long pid() const;
    std::uint32_t crashes() const;
    std::uint32_t restarts() const;
    // The last transport/protocol failure, for the log and the tests.
    const std::string& last_error() const;

    // Feed the camera ring (called by SocNode per frame while the app is in
    // front). A no-op when it is not running or the camera is not granted.
    void push_camera_frame(const Frame& frame);
    // The camera capability is granted (manifest/policy/record, not focus).
    bool camera_allowed() const;
    // Focus was lost: stop exposing frames by zeroing the ring (docs §4.6).
    void clear_camera_ring();
    // True when the camera ring currently holds a published frame (tests can
    // observe clear_camera_ring's effect without the child).
    bool camera_ring_has_frame() const;

    // Runtime revocation/restore (docs §6.5). The process is not killed; the
    // next call is denied and the app gets an event:grant_changed.
    bool revoke_capability(AppCapability cap, const std::string& detail = {});
    bool restore_capability(AppCapability cap, const std::string& detail = {});
    const Authorizer& authorizer() const;

    // --- SocApp ------------------------------------------------------------
    const char* name() const override;
    bool wants(const Trigger& trigger) const override;
    bool wants_lifecycle() const override { return true; }
    bool wants_utterance(const std::string& words) const override;
    bool on_suspend(SocStateWriter& out) override;
    void on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) override;
    void on_trigger(const Trigger& trigger, const SceneResult* scene, SocContext& ctx) override;
    void on_tick(SimTime now, SocContext& ctx) override;
    bool on_reply(const AgentResponse& response, Escalation answered_by, SocContext& ctx) override;

private:
    struct Impl;
    void note_crash();
    std::unique_ptr<Impl> impl_;
    std::string name_;
    AppGrant dev_grant_;
    Authorizer authorizer_;
    SimTime keep_awake_max_ms_ = 60000;
    std::uint32_t tick_hz_ = 60;
    AppLimits limits_;
    LogSink log_;
    Host host_;
    // What the app declared in `ready`, cached because a frozen process cannot
    // be asked (see the top of this file).
    std::vector<TriggerReason> reasons_;
    std::vector<Label> labels_;
    std::vector<std::string> launch_words_;
    std::uint32_t crashes_ = 0;
    std::uint32_t restarts_ = 0;
    std::string last_error_;
};

}  // namespace agent::glasses
