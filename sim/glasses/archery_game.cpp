#include "archery_game.hpp"

#include "hud_layout.hpp"

#include <algorithm>
#include <cmath>

namespace agent::glasses {
namespace {

// Game tuning. The cadence and the aim threshold are the feel of the game; the
// rest is difficulty. Range and speed are picked so a hit is possible: an
// arrow reaches as far as the view draws a target legibly, and enemies close
// at a pace that leaves time to turn to them.
constexpr SimTime kSpawnMs = 1400;        // a new zombie every this long
constexpr SimTime kFireMs = 450;          // auto-fire cadence while aiming
constexpr SimTime kAimStillMs = 350;      // head this still this long -> aiming
constexpr SimTime kTimeLimitMs = 60000;   // the run ends after this
// The screen redraws at this rate, not every tick: a card rebuild is a full
// raster + panel diff, and on_tick runs every simulated millisecond.
constexpr SimTime kDrawMs = 50;
constexpr float kApproachMps = 1.2f;      // how fast a zombie closes (m/s)
constexpr float kSpawnDistanceM = 18.0f;  // where they appear (in arrow range)
constexpr float kHitRangeM = 20.0f;       // an arrow reaches this far
constexpr float kCrosshairDeg = 12.0f;    // an enemy within this of the crosshair is hit
constexpr int kMaxZombies = 8;
constexpr int kStartHealth = 100;
// A shot's arrow and a hit's burst stay on screen this long, so the auto-fire
// cadence is visible; without it the bow fires and nothing on screen changes.
constexpr SimTime kEffectMs = 260;

// The view: a 640x400 card. The crosshair is at the centre; an enemy is drawn
// at a horizontal position from its bearing relative to where the head points,
// and its size from how close it is.
constexpr int kViewW = 640, kViewH = 400;
constexpr float kFieldOfViewDeg = 90.0f;  // what the view shows across its width

float bearing_to_x(float bearing_deg, float view_yaw_deg) {
    // Relative bearing to a horizontal position across the view.
    float rel = bearing_deg - view_yaw_deg;
    while (rel > 180.0f) rel -= 360.0f;
    while (rel < -180.0f) rel += 360.0f;
    return kViewW / 2.0f + (rel / kFieldOfViewDeg) * kViewW;
}

}  // namespace

void ArcheryGame::on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) {
    // Peek first: when the game is not running, only claim a command that
    // starts it, so an unrelated one ("你好") is left for the voice assistant.
    // The game is registered before the assistant, so when it claims, the
    // assistant sees it claimed and stays out of the way.
    const std::string said = ctx.utterance();
    if (said.empty()) return;
    const bool start_word = said.find("射箭") != std::string::npos ||
                            said.find("打僵尸") != std::string::npos ||
                            said.find("僵尸") != std::string::npos;
    const bool end_word = said.find("结束") != std::string::npos ||
                          said.find("停止") != std::string::npos ||
                          said.find("不玩") != std::string::npos;
    if (!active_ && !start_word) return;  // not a game command: leave it alone
    // While playing the game owns the voice channel: it claims every utterance.
    // Letting one fall through to the voice assistant is worse than ignoring it
    // -- in a session with no phone and no network the assistant can only
    // answer "这个问题需要手机或网络", spoken over the running game.
    if (ctx.claim_utterance().empty()) return;  // another app got there first
    if (!active_) {
        start(ctx);
    } else if (end_word) {
        end(ctx, "已结束");
    } else if (start_word) {
        ctx.speak("正在射箭，转动头部瞄准，说“结束”退出");
    } else {
        // A command the game does not understand, said over a game: say so
        // rather than let another app answer with something irrelevant.
        ctx.speak("正在射箭，说“结束”退出");
    }
}

void ArcheryGame::start(SocContext& ctx) {
    active_ = true;
    started_at_ = ctx.now();
    next_spawn_ = started_at_;
    next_fire_ = started_at_;
    last_tick_ = 0;   // the first on_tick measures from here
    last_draw_ = 0;   // and the first redraw happens at once
    spawned_ = 0;
    shot_bearing_ = -1.0f;
    hit_bearing_ = -1.0f;
    score_ = 0;
    health_ = kStartHealth;
    zombies_.clear();
    view_yaw_ = ctx.head_input().yaw_deg;
    ctx.speak("射箭开始，转动头部瞄准，保持静止射击");
    ctx.keep_awake(kTimeLimitMs);
    draw(ctx);
}

void ArcheryGame::end(SocContext& ctx, const char* why) {
    if (!active_) return;
    active_ = false;
    ctx.log(std::string("射箭：") + why + "，得分 " + std::to_string(score_));
    ctx.show_card(HudLayer::app, [&] {
        HudCard c;
        using namespace ui;
        layout(column({text(why, 40, palette::text, true),
                       text("得分 " + std::to_string(score_), 28, palette::accent, true),
                       text("说“开始射箭”再来一局", 20, palette::dim)},
                      12, Align::center),
               0, 0, kViewW, kViewH, c.widgets);
        return c;
    }());
    ctx.speak(std::string(why) + "，得分 " + std::to_string(score_));
}

void ArcheryGame::spawn(SocContext& ctx) {
    if (static_cast<int>(zombies_.size()) >= kMaxZombies) return;
    Zombie z;
    // A deterministic spread from the instance's own count (not a function
    // static: that would be shared by every game and every run): alternate
    // sides, varying distance, so a short run still sees several directions.
    const int n = spawned_++;
    z.bearing_deg = static_cast<float>((n * 67) % 360) - 180.0f;  // -180..180
    z.distance_m = kSpawnDistanceM - static_cast<float>((n * 3) % 10);
    z.hp = 1 + (n % 3 == 2 ? 1 : 0);  // every third is tougher
    zombies_.push_back(z);
    ctx.log("射箭：僵尸从 " + std::to_string(static_cast<int>(z.bearing_deg)) + "° 接近");
}

void ArcheryGame::fire(SocContext& ctx) {
    // Every shot is visible: an arrow flies to where the crosshair points,
    // whether or not anything is there to hit.
    const HeadInput h = ctx.head_input();
    shot_bearing_ = h.yaw_deg;
    shot_at_ = ctx.now();
    // Hit the zombie nearest the crosshair within range.
    int best = -1;
    float best_off = kCrosshairDeg + 1.0f;
    for (int i = 0; i < static_cast<int>(zombies_.size()); ++i) {
        const Zombie& z = zombies_[static_cast<std::size_t>(i)];
        if (z.distance_m > kHitRangeM) continue;
        float rel = z.bearing_deg - h.yaw_deg;
        while (rel > 180.0f) rel -= 360.0f;
        while (rel < -180.0f) rel += 360.0f;
        const float off = std::fabs(rel);
        if (off <= kCrosshairDeg && off < best_off) {
            best_off = off;
            best = i;
        }
    }
    if (best < 0) return;
    Zombie& z = zombies_[static_cast<std::size_t>(best)];
    hit_bearing_ = z.bearing_deg;
    hit_distance_ = z.distance_m;
    hit_at_ = ctx.now();
    if (--z.hp <= 0) {
        zombies_.erase(zombies_.begin() + best);
        score_ += 10;
        ctx.log("射箭：命中，得分 " + std::to_string(score_));
    }
}

void ArcheryGame::on_tick(SimTime now, SocContext& ctx) {
    if (!active_) return;
    ++ticks_;
    // Keep the SoC awake while playing.
    ctx.keep_awake(2000);

    // The real elapsed time since the last tick (the sim ticks every millisecond
    // while awake, so a hardcoded step would run the game far too fast).
    const float dt = last_tick_ != 0 ? static_cast<float>(now - last_tick_) / 1000.0f : 0.0f;
    last_tick_ = now;

    // Time limit.
    if (now - started_at_ >= kTimeLimitMs) {
        end(ctx, "时间到");
        return;
    }

    const HeadInput h = ctx.head_input();
    // The view follows the head (smoothed a little so it does not jitter).
    view_yaw_ += (h.yaw_deg - view_yaw_) * 0.3f;

    // Spawn.
    if (now >= next_spawn_) {
        spawn(ctx);
        next_spawn_ = now + kSpawnMs;
    }

    // Close in; one that reaches the wearer costs health.
    for (auto it = zombies_.begin(); it != zombies_.end();) {
        it->distance_m -= kApproachMps * dt;
        if (it->distance_m <= 0.5f) {
            it = zombies_.erase(it);
            health_ -= 10;
            ctx.log("射箭：被击中，生命 " + std::to_string(std::max(0, health_)));
            if (health_ <= 0) {
                end(ctx, "被攻破了");
                return;
            }
        } else {
            ++it;
        }
    }

    // Aim and fire while the head is still.
    const bool aiming = h.still_ms >= kAimStillMs && h.rate < 0.3f;
    if (aiming && now >= next_fire_) {
        fire(ctx);
        next_fire_ = now + kFireMs;
    }

    // Redraw at a bounded rate. The game state advances every tick, but a card
    // rebuild costs a full-screen raster and a panel diff, so at 1 kHz it would
    // starve the simulator: an app that redraws per tick runs the whole run in
    // slow motion, and the panel never keeps up with the head.
    if (now - last_draw_ >= kDrawMs) {
        last_draw_ = now;
        draw(ctx);
    }
}

void ArcheryGame::draw(SocContext& ctx) {
    const HeadInput h = ctx.head_input();
    const bool aiming = h.still_ms >= kAimStillMs && h.rate < 0.3f;

    HudCard c;
    c.name = "archery";
    // The view: a dark field, the crosshair, enemies, and a HUD strip.
    {
        Widget bg;
        bg.type = WidgetType::rect;
        bg.x = 0;
        bg.y = 0;
        bg.w = kViewW;
        bg.h = kViewH;
        bg.color = Rgb{8, 10, 14};
        bg.radius = 0;
        c.widgets.push_back(bg);
    }

    // Enemies: a figure -- head, body, arms -- sized by how close it is and
    // placed by its bearing relative to where the head points. A bare ring
    // reads as a UI decoration; a head over a body reads as a creature.
    for (const Zombie& z : zombies_) {
        const float x = bearing_to_x(z.bearing_deg, view_yaw_);
        if (x < -40 || x > kViewW + 40) continue;  // off the view
        // Closer = bigger and lower (they come toward you). At spawn they are
        // small figures near the horizon; at arm's length they fill the view.
        const float closeness = 1.0f - std::clamp(z.distance_m / kSpawnDistanceM, 0.0f, 1.0f);
        const int h = static_cast<int>(24 + closeness * 190);  // figure height
        const int head_r = std::max(3, h / 6);
        const int y = static_cast<int>(kViewH * 0.42f + closeness * kViewH * 0.34f);  // feet
        const Rgb col = z.hp > 1 ? palette::warn : palette::bad;
        const int cx = static_cast<int>(x);
        const auto add = [&](WidgetType type, int wx, int wy, int ww, int wh, float stroke) {
            Widget w;
            w.type = type;
            w.x = static_cast<std::int16_t>(wx);
            w.y = static_cast<std::int16_t>(wy);
            w.w = static_cast<std::int16_t>(ww);
            w.h = static_cast<std::int16_t>(wh);
            w.color = col;
            w.stroke = stroke;
            w.value = 100;
            c.widgets.push_back(w);
        };
        const int body_w = std::max(6, h / 3);
        const int body_h = std::max(8, h / 2);
        const int head_cy = y - body_h - head_r - 2;  // a short neck
        // Head: a disc with a ring around it, so it reads at any size.
        add(WidgetType::circle, cx - head_r, head_cy - head_r, head_r * 2, head_r * 2, 1);
        add(WidgetType::ring, cx - head_r, head_cy - head_r, head_r * 2, head_r * 2,
            std::max<float>(1, head_r / 3.0f));
        // Body.
        add(WidgetType::rect, cx - body_w / 2, y - body_h, body_w, body_h, 1);
        // Arms, angled out from the shoulders; shorter arms at a distance so a
        // small figure stays legible rather than a blob.
        const int arm = std::max(4, body_h / 2);
        Widget arms;
        arms.type = WidgetType::line;
        arms.color = col;
        arms.stroke = std::max<float>(1, h / 60.0f);
        arms.push_point(static_cast<std::int16_t>(cx - body_w / 2));
        arms.push_point(static_cast<std::int16_t>(y - body_h + 2));
        arms.push_point(static_cast<std::int16_t>(cx - body_w / 2 - arm));
        arms.push_point(static_cast<std::int16_t>(y - body_h + 2 - arm / 2));
        arms.push_point(static_cast<std::int16_t>(cx + body_w / 2));
        arms.push_point(static_cast<std::int16_t>(y - body_h + 2));
        arms.push_point(static_cast<std::int16_t>(cx + body_w / 2 + arm));
        arms.push_point(static_cast<std::int16_t>(y - body_h + 2 - arm / 2));
        c.widgets.push_back(arms);
        // Legs.
        Widget legs;
        legs.type = WidgetType::line;
        legs.color = col;
        legs.stroke = std::max<float>(1, h / 60.0f);
        legs.push_point(static_cast<std::int16_t>(cx - body_w / 4));
        legs.push_point(static_cast<std::int16_t>(y - body_h));
        legs.push_point(static_cast<std::int16_t>(cx - body_w / 3));
        legs.push_point(static_cast<std::int16_t>(y));
        legs.push_point(static_cast<std::int16_t>(cx + body_w / 4));
        legs.push_point(static_cast<std::int16_t>(y - body_h));
        legs.push_point(static_cast<std::int16_t>(cx + body_w / 3));
        legs.push_point(static_cast<std::int16_t>(y));
        c.widgets.push_back(legs);
        // Two eyes, only once the head is big enough to hold them.
        if (head_r >= 6) {
            const int er = std::max(1, head_r / 4);
            const int ey = head_cy - head_r / 3;
            add(WidgetType::circle, cx - head_r / 2 - er, ey - er, er * 2, er * 2, 1);
            add(WidgetType::circle, cx + head_r / 2 - er, ey - er, er * 2, er * 2, 1);
        }
        // A tougher one gets a thicker outline, so it can be told apart.
        if (z.hp > 1) {
            add(WidgetType::frame, cx - body_w / 2 - 3, head_cy - head_r - 3, body_w + 6,
                y - (head_cy - head_r) + 3, std::max(2.0f, h / 40.0f));
        }
    }

    // A shot: an arrow flying from the bottom of the view up to the aim point,
    // arriving at the crosshair as the effect ends. Firing used to change
    // nothing on screen, so the auto-fire cadence was invisible.
    if (shot_bearing_ >= -180.0f && ctx.now() - shot_at_ < kEffectMs) {
        const float age = static_cast<float>(ctx.now() - shot_at_) / static_cast<float>(kEffectMs);
        const int x = std::clamp<int>(static_cast<int>(bearing_to_x(shot_bearing_, view_yaw_)), 0, kViewW);
        const int y_from = kViewH - 60, y_to = kViewH / 2;
        const int y_at = static_cast<int>(y_from + (y_to - y_from) * age);
        Widget arrow;
        arrow.type = WidgetType::line;
        arrow.color = Rgb{220, 230, 255};
        arrow.stroke = 3;
        arrow.push_point(static_cast<std::int16_t>(x));
        arrow.push_point(static_cast<std::int16_t>(y_at + 22));
        arrow.push_point(static_cast<std::int16_t>(x));
        arrow.push_point(static_cast<std::int16_t>(y_at));
        c.widgets.push_back(arrow);
    }
    // A hit: an expanding ring at where the target was, fading out.
    if (hit_bearing_ >= -180.0f && ctx.now() - hit_at_ < kEffectMs) {
        const float age = static_cast<float>(ctx.now() - hit_at_) / static_cast<float>(kEffectMs);
        const float x = bearing_to_x(hit_bearing_, view_yaw_);
        const float closeness = 1.0f - std::clamp(hit_distance_ / kSpawnDistanceM, 0.0f, 1.0f);
        const int cy = static_cast<int>(kViewH * 0.42f + closeness * kViewH * 0.34f)
                       - static_cast<int>(24 + closeness * 190) / 2;
        const int r = static_cast<int>(10 + age * 34);
        Widget burst;
        burst.type = WidgetType::ring;
        burst.x = static_cast<std::int16_t>(x - r);
        burst.y = static_cast<std::int16_t>(cy - r);
        burst.w = static_cast<std::int16_t>(r * 2);
        burst.h = static_cast<std::int16_t>(r * 2);
        burst.color = palette::ok;
        burst.stroke = std::max(1.0f, 4.0f - age * 3.0f);
        burst.value = 100;
        c.widgets.push_back(burst);
    }

    // The crosshair: centre, brighter when aiming.
    {
        const Rgb col = aiming ? palette::ok : palette::dim;
        const int cx = kViewW / 2, cy = kViewH / 2, g = aiming ? 18 : 12;
        Widget hline;
        hline.type = WidgetType::line;
        hline.color = col;
        hline.stroke = 2;
        hline.push_point(static_cast<std::int16_t>(cx - g - 10));
        hline.push_point(static_cast<std::int16_t>(cy));
        hline.push_point(static_cast<std::int16_t>(cx - g));
        hline.push_point(static_cast<std::int16_t>(cy));
        hline.push_point(static_cast<std::int16_t>(cx + g));
        hline.push_point(static_cast<std::int16_t>(cy));
        hline.push_point(static_cast<std::int16_t>(cx + g + 10));
        hline.push_point(static_cast<std::int16_t>(cy));
        c.widgets.push_back(hline);
        Widget vline;
        vline.type = WidgetType::line;
        vline.color = col;
        vline.stroke = 2;
        vline.push_point(static_cast<std::int16_t>(cx));
        vline.push_point(static_cast<std::int16_t>(cy - g - 10));
        vline.push_point(static_cast<std::int16_t>(cx));
        vline.push_point(static_cast<std::int16_t>(cy - g));
        vline.push_point(static_cast<std::int16_t>(cx));
        vline.push_point(static_cast<std::int16_t>(cy + g));
        vline.push_point(static_cast<std::int16_t>(cx));
        vline.push_point(static_cast<std::int16_t>(cy + g + 10));
        c.widgets.push_back(vline);
        Widget dot;
        dot.type = WidgetType::circle;
        dot.x = static_cast<std::int16_t>(cx - 2);
        dot.y = static_cast<std::int16_t>(cy - 2);
        dot.w = 4;
        dot.h = 4;
        dot.color = col;
        c.widgets.push_back(dot);
    }

    // HUD strip: score, health, aiming state. Placed low (the top band is
    // covered by the "聆听中" card for its first few seconds, and by
    // notifications), so the game stays readable from the first frame.
    {
        using namespace ui;
        HudCard hud;
        layout(row({text("得分 " + std::to_string(score_), 22, palette::accent, true),
                    spacer(),
                    text(aiming ? "瞄准中" : "转动瞄准", 22, aiming ? palette::ok : palette::dim, true),
                    spacer(),
                    text("生命 " + std::to_string(std::max(0, health_)), 22,
                         health_ > 30 ? palette::text : palette::bad, true)}),
               16, kViewH - 44, kViewW - 32, 32, hud.widgets);
        c.widgets.insert(c.widgets.end(), hud.widgets.begin(), hud.widgets.end());
    }

    // A heading strip above the HUD: which way the head points, so turning is
    // visible even when no zombie is in view. A tick per 30 degrees across the
    // width, the centre tick is where the head points; zombies are marked on it
    // by bearing, so you see what is around you before you turn to it.
    {
        const int y = kViewH - 70;
        const float half = kFieldOfViewDeg / 2.0f;
        Widget strip;
        strip.type = WidgetType::line;
        strip.color = Rgb{40, 46, 58};
        strip.stroke = 2;
        strip.push_point(static_cast<std::int16_t>(20));
        strip.push_point(static_cast<std::int16_t>(y));
        strip.push_point(static_cast<std::int16_t>(kViewW - 20));
        strip.push_point(static_cast<std::int16_t>(y));
        c.widgets.push_back(strip);
        // Ticks every 30 degrees of the field of view.
        for (int deg = -90; deg <= 90; deg += 30) {
            const int x = kViewW / 2 + static_cast<int>(deg / half * (kViewW / 2 - 20));
            Widget tick;
            tick.type = WidgetType::line;
            tick.color = deg == 0 ? palette::accent : Rgb{70, 78, 92};
            tick.stroke = deg == 0 ? 3 : 2;
            tick.push_point(static_cast<std::int16_t>(x));
            tick.push_point(static_cast<std::int16_t>(y - 6));
            tick.push_point(static_cast<std::int16_t>(x));
            tick.push_point(static_cast<std::int16_t>(y + 6));
            c.widgets.push_back(tick);
        }
        // Each zombie as a mark on the strip at its bearing relative to the head.
        for (const Zombie& z : zombies_) {
            float rel = z.bearing_deg - view_yaw_;
            while (rel > 180.0f) rel -= 360.0f;
            while (rel < -180.0f) rel += 360.0f;
            if (rel < -half || rel > half) continue;  // behind you: not on the strip
            const int x = kViewW / 2 + static_cast<int>(rel / half * (kViewW / 2 - 20));
            Widget mark;
            mark.type = WidgetType::circle;
            mark.x = static_cast<std::int16_t>(x - 3);
            mark.y = static_cast<std::int16_t>(y - 3);
            mark.w = 6;
            mark.h = 6;
            mark.color = z.hp > 1 ? palette::warn : palette::bad;
            c.widgets.push_back(mark);
        }
    }

    ctx.show_card(HudLayer::app, std::move(c));
}

}  // namespace agent::glasses