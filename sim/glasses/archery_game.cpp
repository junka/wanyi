#include "archery_game.hpp"

#include "archery_assets.hpp"
#include "hud_layout.hpp"

#include <algorithm>
#include <cmath>
#include <memory>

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

// The zombie figure on screen. The baked sprite fills its canvas from the top
// of the hair to the soles of the boots, so `h` below is the figure's real
// height in card pixels (unlike the first sprite, whose figure sat in the
// lower half of the canvas and was effectively half as tall as its box).
//
// Size follows real perspective: a 1.75 m figure at `distance_m` subtends
// kZombieHeightM * focal / distance_m pixels (focal = half the view width for
// the 90-degree FOV), clamped to a legible minimum and to a maximum that
// keeps a close figure above the heading strip and HUD. Linear-in-distance
// scaling made a figure at 18 m and one at 5 m look nearly the same; true
// perspective makes the approach read (31 px at spawn, ~112 px at 5 m, 170 px
// from 3.3 m in).
//
// The view has no vertical aim -- the crosshair is fixed at the centre -- so
// the figure is placed with its chest (kAimFromFeet of the way up from the
// feet) on the crosshair line at every distance. A shot then lands on the
// torso rather than at the feet/legs, and a close figure stays fully above
// the HUD strip.
constexpr float kZombieHeightM = 1.75f;
constexpr float kFocalPx =
    static_cast<float>(kViewW) / 2.0f / std::tan(kFieldOfViewDeg * 0.5f * 3.14159265f / 180.0f);
constexpr float kFigureMinPx = 28.0f;   // smallest legible figure (far away)
constexpr float kFigureMaxPx = 170.0f;  // largest (arm's length; feet stay above the strip)
constexpr float kAimFromFeet = 0.70f;   // chest height as a fraction of the figure
struct FigureBox {
    int h = 0;     // figure height (card pixels)
    int w = 0;     // sprite width for that height
    int cx = 0;    // horizontal centre on screen
    int feet = 0;  // y of the soles
};
FigureBox figure_box(float x, float distance_m) {
    const float d = std::max(0.5f, distance_m);
    const float h =
        std::clamp(kZombieHeightM * kFocalPx / d, kFigureMinPx, kFigureMaxPx);
    FigureBox b;
    b.h = static_cast<int>(h);
    b.w = b.h * archery_assets::kSpriteW / archery_assets::kSpriteH;
    b.cx = static_cast<int>(x);
    b.feet = static_cast<int>(kViewH / 2.0f + kAimFromFeet * h);
    return b;
}

// The camera picture as the card's backdrop, centre-cropped to the view's
// aspect and dimmed a little so the overlays read on top of it.
//
// It is resampled to fit the bounded image budget (kWidgetImageCap = 65536
// RGB bytes, docs/ui-boundaries.md): the whole card at full rate would be
// 768000 bytes, ten times the cap, so the backdrop is box-filtered down to a
// small image the panel upscales. A defocused scene is what a see-through
// display shows anyway -- the eye reads the display's content, the world is
// context -- so this costs nothing visually and keeps the widget within the
// budget an MCU has to hold. 180 x 112 x 3 = 60480 bytes.
bool draw_scene_backdrop(const Frame& frame, HudCard& card) {
    constexpr int kW = 180, kH = 112;
    if (frame.width <= 0 || frame.height <= 0 ||
        frame.rgb.size() < static_cast<std::size_t>(frame.width) * frame.height * 3) {
        return false;
    }
    // Centre-crop to the view's aspect: the camera is 16:9, the card 8:5.
    const float want = static_cast<float>(kViewW) / static_cast<float>(kViewH);
    const float have = static_cast<float>(frame.width) / static_cast<float>(frame.height);
    int crop_w = frame.width, crop_h = frame.height;
    if (have > want) {
        crop_w = static_cast<int>(static_cast<float>(frame.height) * want);
    } else {
        crop_h = static_cast<int>(static_cast<float>(frame.width) / want);
    }
    const int cx0 = (frame.width - crop_w) / 2, cy0 = (frame.height - crop_h) / 2;
    auto rgb = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(kW) * kH * 3);
    // The world is the backdrop, not the subject: dim it so the crosshair, the
    // HUD and the sprites (all emissive on the panel) stay legible over it.
    constexpr float kDim = 0.62f;
    for (int y = 0; y < kH; ++y) {
        const int sy = cy0 + y * crop_h / kH;
        for (int x = 0; x < kW; ++x) {
            const int sx = cx0 + x * crop_w / kW;
            const std::size_t at = (static_cast<std::size_t>(sy) * frame.width + sx) * 3;
            for (int k = 0; k < 3; ++k) {
                (*rgb)[(static_cast<std::size_t>(y) * kW + x) * 3 + k] =
                    static_cast<std::uint8_t>(frame.rgb[at + k] * kDim);
            }
        }
    }
    using namespace ui;
    HudCard backdrop;
    layout(box(image(rgb, kW, kH, kViewW, kViewH), BoxStyle().padding(0, 0)), 0, 0, kViewW, kViewH,
           backdrop.widgets);
    card.widgets.insert(card.widgets.end(), backdrop.widgets.begin(), backdrop.widgets.end());
    return true;
}

}  // namespace

bool ArcheryGame::wants_utterance(const std::string& words) const { return is_start_word(words); }

void ArcheryGame::on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) {
    (void)in;
    // A frozen run continues: the world did not move while the game was away.
    if (why == ResumeReason::restored) {
        // No state worth keeping (on_suspend says so): a new run starts on the
        // next launch word, not half-way through the old one.
        active_ = false;
        return;
    }
    // The host does not rewind or replay the clock (docs/app-host.md §4.7):
    // on_tick's now kept running while the game did not, so everything that
    // measures elapsed time has to be re-anchored here. Without this the first
    // tick after a 30 s freeze computes dt = 30 s, and a zombie steps from
    // across the field to your face in one frame. `away_ms` is the one piece
    // of information the host does hand over, precisely for this.
    if (away_ms > 0) {
        started_at_ += away_ms;  // a freeze does not eat the run's time limit
        next_spawn_ += away_ms;
        next_fire_ += away_ms;
    }
    last_tick_ = 0;  // the next tick starts from the resume, not from the freeze
    // The card has to be redrawn because the host cleared the layer on the
    // way out.
    redraw_now_ = true;
}

bool ArcheryGame::is_start_word(const std::string& said) {
    return said.find("射箭") != std::string::npos || said.find("打僵尸") != std::string::npos ||
           said.find("僵尸") != std::string::npos;
}

void ArcheryGame::on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) {
    // Peek first: when the game is not running, only claim a command that
    // starts it, so an unrelated one ("你好") is left for the voice assistant.
    // The game is registered before the assistant, so when it claims, the
    // assistant sees it claimed and stays out of the way.
    const std::string said = ctx.utterance();
    if (said.empty()) return;
    const bool start_word = is_start_word(said);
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
    max_dt_ = 0;      // the freeze test looks at this run's steps
    last_draw_ = 0;   // and the first redraw happens at once
    redraw_now_ = false;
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
    // The run is over: hand the screen and the voice channel back. The score
    // card stays up (end() just drew it); the game stops being ticked, so a
    // frozen run cannot keep itself awake or grab the camera after it ended.
    ctx.release_focus();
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
    if (dt > max_dt_) max_dt_ = dt;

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
    // slow motion, and the panel never keeps up with the head. (A hosted app is
    // ticked at the host's rate, but the game keeps its own limit so it behaves
    // the same either way.)
    if (redraw_now_ || now - last_draw_ >= kDrawMs) {
        redraw_now_ = false;
        last_draw_ = now;
        draw(ctx);
    }
}

void ArcheryGame::draw(SocContext& ctx) {
    const HeadInput h = ctx.head_input();
    const bool aiming = h.still_ms >= kAimStillMs && h.rate < 0.3f;

    HudCard c;
    c.name = "archery";
    // The view: the camera's picture as the backdrop, the crosshair, enemies,
    // and a HUD strip. The panel emits only what is drawn on it -- it has no
    // world behind it -- so an AR app that wants the scene behind its content
    // paints it (video see-through). Without this the game sat on a black
    // field and the sprites had nothing to sit *in*.
    bool drew_scene = false;
    if (const FramePtr frame = ctx.camera_frame(); frame && !frame->rgb.empty()) {
        drew_scene = draw_scene_backdrop(*frame, c);
    }
    if (!drew_scene) {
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

    // Targets, drawn from the baked sprite (archery_assets.hpp, produced by
    // sim/tools/bake_sprite.cpp): a stylized anime zombie model rendered
    // offline at 12 yaw angles with an alpha plane. Closer = bigger and lower
    // (they come toward you); the angle shown is the one facing the camera, so
    // turning the head sees the figure turn. Two things make it sit in the scene rather than on top of
    // it: the sprite is tinted by the camera's ambient light, and a soft contact
    // shadow grounds it (an AR figure with no shadow floats).
    const float light = std::clamp(ctx.ambient_light(), 0.0f, 1.0f);
    for (const Zombie& z : zombies_) {
        const float x = bearing_to_x(z.bearing_deg, view_yaw_);
        if (x < -60 || x > kViewW + 60) continue;  // off the view
        const float closeness = 1.0f - std::clamp(z.distance_m / kSpawnDistanceM, 0.0f, 1.0f);
        const FigureBox fig = figure_box(x, z.distance_m);
        const int h = fig.h, w = fig.w, feet = fig.feet, cx = fig.cx;
        // The contact shadow: an ellipse on the ground under the feet, darker
        // and wider as the figure closes in.
        {
            const int sw = static_cast<int>(w * 0.85f), sh = std::max(4, h / 10);
            Widget shadow;
            shadow.type = WidgetType::circle;
            shadow.x = static_cast<std::int16_t>(cx - sw / 2);
            shadow.y = static_cast<std::int16_t>(feet - sh / 2);
            shadow.w = static_cast<std::int16_t>(sw);
            shadow.h = static_cast<std::int16_t>(sh);
            const int dark = static_cast<int>(34 + 40 * closeness);
            shadow.color = Rgb{static_cast<std::uint8_t>(std::min(255, dark)),
                               static_cast<std::uint8_t>(std::min(255, dark)),
                               static_cast<std::uint8_t>(std::min(255, dark))};
            c.widgets.push_back(shadow);
        }
        // Which baked angle faces the camera: the zombie's bearing relative to
        // the view, quantised to the baked steps.
        float rel = z.bearing_deg - view_yaw_;
        while (rel > 180.0f) rel -= 360.0f;
        while (rel < -180.0f) rel += 360.0f;
        const int step = archery_assets::kAngles;
        const int angle = static_cast<int>(std::lround(rel / (360.0f / step)));
        // The sprite's pixels, tinted by the scene light (a dim room darkens
        // the figure, bright sun lifts it) and, for a tougher one, warmed
        // toward the warning colour so it can be told apart.
        const std::uint8_t* src = archery_assets::rgb(angle);
        const std::size_t n = static_cast<std::size_t>(archery_assets::kSpriteW) * archery_assets::kSpriteH;
        auto rgb = std::make_shared<std::vector<std::uint8_t>>(n * 3);
        const float tint = 0.55f + 0.75f * light;  // 0.55 in the dark, 1.3 in sun
        const bool tough = z.hp > 1;
        for (std::size_t i = 0; i < n; ++i) {
            float r = static_cast<float>(src[i * 3]) * tint;
            const float g = static_cast<float>(src[i * 3 + 1]) * tint;
            float b = static_cast<float>(src[i * 3 + 2]) * tint;
            if (tough) {
                r = r * 1.25f + 40.0f;  // push toward amber
                b *= 0.65f;
            }
            (*rgb)[i * 3] = static_cast<std::uint8_t>(std::min(255.0f, r));
            (*rgb)[i * 3 + 1] = static_cast<std::uint8_t>(std::min(255.0f, g));
            (*rgb)[i * 3 + 2] = static_cast<std::uint8_t>(std::min(255.0f, b));
        }
        const std::uint8_t* asrc = archery_assets::alpha(angle);
        auto alpha_plane = std::make_shared<std::vector<std::uint8_t>>(asrc, asrc + n);
        HudCard sprite_card;
        {
            using namespace ui;
            layout(box(image(rgb, alpha_plane, archery_assets::kSpriteW, archery_assets::kSpriteH, w, h),
                       BoxStyle().padding(0, 0)),
                   cx - w / 2, feet - h, w, h, sprite_card.widgets);
        }
        c.widgets.insert(c.widgets.end(), sprite_card.widgets.begin(), sprite_card.widgets.end());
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
        const FigureBox fig = figure_box(x, hit_distance_);
        // The chest: where the crosshair and the arrow meet the figure.
        const int cy = fig.feet - static_cast<int>(kAimFromFeet * fig.h);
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