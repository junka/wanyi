#pragma once

// An AR archery mini-game, as a demo of the glasses app SDK
// (docs/glasses-sim.md §4b). It uses only the public app API -- SocApp,
// SocContext, HeadInput, on_tick, show_card and the UI library -- so the same
// code builds as a plugin (.so) against the SDK; it is registered here as a
// sample app so scenarios and tests can drive it.
//
// How it plays:
//   - Start by saying "开始射箭" (or "打僵尸"); end with "结束" / "停止游戏",
//     when your health runs out, or after a time limit.
//   - Turn your head to look around: the view follows your yaw (HeadInput).
//   - Hold your head still to aim: a crosshair appears and the bow fires on a
//     fixed cadence while you are steady.
//   - Zombies come from all directions and close in; an arrow hits the one
//     nearest the crosshair. Each that reaches you costs health.
//
// The game state advances in on_tick (the SoC is awake while it runs; the app
// keeps itself awake). It reads the head with SocContext::head_input() every
// tick -- no triggers needed for turning, since yaw is polled continuously.

#include "app_api.hpp"

#include <cstdint>
#include <vector>

namespace agent::glasses {

// One zombie: a bearing around the wearer (degrees, 0 = ahead, + = left) and
// how far it is (metres). It closes in each tick; an arrow kills the one
// nearest the crosshair within range.
struct Zombie {
    float bearing_deg = 0;
    float distance_m = 0;
    int hp = 1;
};

class ArcheryGame final : public SocApp {
public:
    const char* name() const override { return "射箭"; }

    // Starts on a voice command about the game ("开始射箭", "打僵尸"); the game
    // itself runs from on_tick, not from triggers.
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::wake_word; }

    // Hosted by the app host: the game is the reference app for the process
    // model (docs/app-host.md). It is frozen when the user looks at something
    // else and comes back exactly as it was -- a half-finished run is the
    // reason freezing exists at all.
    bool wants_lifecycle() const override { return true; }
    // The launcher asks this before the game is brought forward by voice: a
    // frozen app is never asked anything else, so its launch words have to be
    // a separate, side-effect-free question.
    bool wants_utterance(const std::string& words) const override;
    // A run's state is not worth a state file: after an eviction the next run
    // is a new run (docs/app-host.md §4.7). The default already says that;
    // stated here because it is a decision, not an omission.
    bool on_suspend(SocStateWriter& out) override {
        (void)out;
        return false;
    }
    // Frozen and back: the run continues where it was. The host does not
    // replay the clock (docs/app-host.md §4.7), so the elapsed time that
    // passed while the game was frozen has to be re-anchored here -- see the
    // definition for what that means for dt, the time limit and the card.
    void on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) override;

    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override;

    // The game loop: advances zombies, aims and fires while the head is still,
    // redraws the card, and keeps the SoC awake while playing.
    void on_tick(SimTime now, SocContext& ctx) override;

    bool active() const { return active_; }
    // How many times on_tick has run (a test hook: confirms the loop advances).
    std::uint64_t ticks() const { return ticks_; }
    // When the current run began on the SoC's clock. A freeze pushes it
    // forward by the time spent frozen (on_resume), so the time limit counts
    // play time, not wall time -- a test checks exactly that.
    SimTime started_at() const { return started_at_; }
    // The largest step any on_tick has taken this run, in seconds. Normally
    // ~16 ms (the host ticks at 60 Hz); the one way it gets large is a resume
    // that failed to re-anchor (docs/app-host.md §4.7), which is what the
    // freeze test checks.
    float max_dt() const { return max_dt_; }

private:
    // The words that start a run ("开始射箭", "打僵尸", "僵尸"). Shared by the
    // trigger path and the host's launcher (wants_utterance), so the two can
    // never disagree about what launches the game.
    static bool is_start_word(const std::string& said);
    void start(SocContext& ctx);
    void end(SocContext& ctx, const char* why);
    void spawn(SocContext& ctx);
    void fire(SocContext& ctx);
    void draw(SocContext& ctx);

    bool active_ = false;
    std::uint64_t ticks_ = 0;  // on_tick calls (a test hook)
    // Redraw on the next tick instead of waiting for the kDrawMs cadence: set
    // by on_resume, when the host has just cleared the layer.
    bool redraw_now_ = false;
    SimTime started_at_ = 0;
    SimTime next_spawn_ = 0;
    SimTime next_fire_ = 0;
    SimTime last_tick_ = 0;  // the previous on_tick, for the real elapsed time
    float max_dt_ = 0;       // the largest step this run, for the freeze test
    SimTime last_draw_ = 0;  // the previous redraw, so the screen updates at a bounded rate
    int spawned_ = 0;        // how many have appeared, for the spawn pattern
    int score_ = 0;
    // Transient feedback, so firing is visible: the last shot's bearing and
    // when it was fired, and the last hit's bearing and when it landed. Both
    // fade over kEffectMs; -1 means nothing to show.
    float shot_bearing_ = -1.0f;
    SimTime shot_at_ = 0;
    float hit_bearing_ = -1.0f;
    float hit_distance_ = 0;  // where the hit target was, for the burst's height
    SimTime hit_at_ = 0;
    int health_ = 100;
    std::vector<Zombie> zombies_;
    // The last yaw seen, so the view can follow the head without jitter.
    float view_yaw_ = 0;
};

}  // namespace agent::glasses