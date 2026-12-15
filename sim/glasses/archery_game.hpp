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

    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override;

    // The game loop: advances zombies, aims and fires while the head is still,
    // redraws the card, and keeps the SoC awake while playing.
    void on_tick(SimTime now, SocContext& ctx) override;

    bool active() const { return active_; }
    // How many times on_tick has run (a test hook: confirms the loop advances).
    std::uint64_t ticks() const { return ticks_; }

private:
    void start(SocContext& ctx);
    void end(SocContext& ctx, const char* why);
    void spawn(SocContext& ctx);
    void fire(SocContext& ctx);
    void draw(SocContext& ctx);

    bool active_ = false;
    std::uint64_t ticks_ = 0;  // on_tick calls (a test hook)
    SimTime started_at_ = 0;
    SimTime next_spawn_ = 0;
    SimTime next_fire_ = 0;
    SimTime last_tick_ = 0;  // the previous on_tick, for the real elapsed time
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