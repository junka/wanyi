#pragma once

// The glasses' color display (docs/hud-ui.md): a 640x400 full-color
// micro-OLED behind the waveguide. Black pixels are transparent to the
// wearer, so screens keep a black background and draw only what matters.
//
// A screen is a small list of widgets (text, filled / outlined rectangles,
// progress bars, direction arrows) grouped into cards. Cards are built from
// templates (home, notification, call, navigation, menu, order, payment) so
// only a template id and its fields cross from the SoC to the MCU, which
// renders them (LVGL-style) and keeps the home and call screens on its own.
//
// HudScreen stacks four layers, top wins: alert (a call, a payment) over a
// toast (a notification, a short reply) over the app (navigation, menu) over
// home (the watch face). A toast covers only the bottom band.

#include "sim_types.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

constexpr int kHudWidth = 640;
constexpr int kHudHeight = 400;

// Bounded elements (docs/ui-boundaries.md): a widget's text, points and image
// have compile-time caps, so a card's memory is budgetable on an MCU. The
// display layer may still use dynamic containers -- these are the ceilings,
// not a "no dynamic containers" rule (that one is the core's, see
// docs/ui-boundaries.md). Overflow is clipped / thinned, never a failure.
constexpr std::size_t kWidgetTextCap = 512;    // bytes of one widget's text
constexpr std::size_t kWidgetPointsCap = 256;  // int16 values (line / sparkline)
constexpr std::size_t kWidgetImageCap = 65536; // RGB bytes of one image widget

struct Rgb {
    std::uint8_t r = 255, g = 255, b = 255;
};

// The drawing primitives every screen is made of (hud_raster.cpp draws them;
// hud_layout.hpp composes them).
enum class WidgetType : std::uint8_t {
    text,       // one line, or wrapped to max_lines within w (y: first baseline)
    rect,       // filled, corner radius
    frame,      // outlined, stroke width, corner radius
    bar,        // progress: value percent of w (track drawn dim)
    arrow,      // navigation arrow: value = Turn
    circle,     // filled disc inside the box
    ring,       // circle outline; value < 100: a progress arc from the top, clockwise
    line,       // polyline through points (pairs, relative to x, y), stroke width
    icon,       // vector icon: value = Icon, aux = a level (battery, signal)
    badge,      // a pill with text: color = fill, aux_color = text
    sparkline,  // values (points, 0..1000) as a line across the box, last point marked
    image,      // RGB pixels (pw x ph) scaled to the box (a QR code, an avatar)
};

// The icon set (hud_raster.cpp draws each from a few shapes).
enum class Icon : std::uint8_t {
    phone, message, mail, bell, battery, bluetooth, wifi, signal, location, clock, mic, camera,
    check, cross, warning, heart, music, calendar, person, glasses, navigation, qr, yuan, home,
    count
};
const char* icon_name(Icon icon);  // "phone"
const char* icon_zh(Icon icon);    // "电话"
enum class Turn : std::uint8_t { straight, left, right, slight_left, slight_right, u_turn, arrive };
const char* turn_zh(Turn turn);      // "右转"
const char* turn_id(Turn turn);      // "right"
bool parse_turn(const std::string& id, Turn& out);

// Widgets that change with time without a new card (HudScreen::compose).
enum class Anim : std::uint8_t {
    none = 0,
    countdown = 1,  // bar: value = the card's remaining time, 100 -> 0
    level = 2,      // rect: height pulses (a listening meter); value = the bar's index
    blink = 3,      // drawn only every other 400 ms (a hazard border)
};

struct Widget {
    WidgetType type = WidgetType::text;
    std::int16_t x = 0, y = 0, w = 0, h = 0;  // text: y is the baseline; w clips (0: none)
    Rgb color;
    std::uint8_t size = 24;   // text pixel size
    bool bold = false;
    std::uint8_t align = 0;   // text: 0 left, 1 center (of x..x+w), 2 right (x+w)
    std::uint8_t value = 0;   // bar / ring: percent; arrow: Turn; icon: Icon
    // Bounded text: at most kWidgetTextCap bytes; set_text() clips on a UTF-8
    // boundary (never mid-character) rather than failing. The renderer also
    // clips / ellipsizes to the widget's width when it draws.
    std::string text;
    std::uint8_t radius = 0;     // rect / frame corners
    std::uint8_t stroke = 2;     // frame / ring / line / sparkline width
    std::uint8_t max_lines = 1;  // text: wrap up to this many lines
    std::uint8_t aux = 0;        // icon: level 0-100 (battery, signal)
    Rgb aux_color{0, 0, 0};      // badge text, ring track
    // Bounded point lists: line (x, y pairs) and sparkline (values 0..1000),
    // at most kWidgetPointsCap values. push_point() drops the overflow (a
    // polyline thins, it does not fail).
    std::vector<std::int16_t> points;
    // Bounded image: RGB pixels (pw x ph), at most kWidgetImageCap bytes. The
    // buffer is borrowed (the producer owns it and keeps it alive as long as
    // the widget), like the realtime channel's RealtimeMediaView -- media bytes
    // are not copied into the widget.
    std::shared_ptr<const std::vector<std::uint8_t>> pixels;
    // Optional alpha plane for the same image: pw * ph bytes, 0 = transparent,
    // 255 = opaque; null means fully opaque (as it always was). A baked 3D
    // sprite blends into the screen with it instead of covering it like a
    // rectangle -- and on the emissive waveguide a transparent pixel emits no
    // light, so the world shows through (docs/glasses-sim.md, the archery
    // game's sprite assets).
    std::shared_ptr<const std::vector<std::uint8_t>> alpha;
    std::int16_t pw = 0, ph = 0;
    Anim anim = Anim::none;

    // Sets text, clipped to kWidgetTextCap bytes on a UTF-8 boundary.
    void set_text(const std::string& s);
    // Appends one point (a line's x, y or a sparkline's value); a list already
    // at kWidgetPointsCap drops the new point.
    void push_point(std::int16_t v);
};

// Bottom to top. caption: the scrolling answer / translation text (hud_caption.hpp).
enum class HudLayer : std::uint8_t { home = 0, app = 1, caption = 2, toast = 3, alert = 4 };
constexpr std::size_t kHudLayers = 5;


struct HudCard {
    std::string name;       // "home", "nav", "menu", ...
    std::vector<Widget> widgets;
    SimTime ttl_ms = 0;     // 0: stays until replaced or cleared
    // An alert that covers the whole screen; false: it draws over what is
    // below (a call in the top half while navigation stays visible).
    bool full_screen = true;
};

// One JSON object per screen: {"layers":["home","toast"],"w":[{...},...]}.
std::string hud_json(const std::vector<const HudCard*>& visible);

class HudScreen {
public:
    void set(HudLayer layer, HudCard card, SimTime now);
    void clear(HudLayer layer);
    // Notifications queue: one toast at a time, the next when it ends (at
    // most kMaxQueued waiting; the oldest waiting one is dropped).
    static constexpr std::size_t kMaxQueued = 3;
    void enqueue_toast(HudCard card, SimTime now);
    std::size_t queued() const { return queue_.size(); }
    // Expires timed cards (the next queued toast takes over) and steps the
    // animations; true when the screen changed.
    bool tick(SimTime now);
    // The cards on screen, bottom first (a full-screen alert hides the rest).
    std::vector<const HudCard*> visible() const;
    // The widgets as they look at now: countdown bars, level meters and
    // blinking parts resolved, and a "还有 N 条" badge on a toast with more
    // waiting.
    std::vector<Widget> compose(SimTime now) const;
    const HudCard* card(HudLayer layer) const;
    std::uint32_t version() const { return version_; }

private:
    struct Slot {
        bool used = false;
        HudCard card;
        SimTime since = 0, until = 0;
        bool animated = false;
    };
    std::array<Slot, kHudLayers> slots_{};
    std::deque<HudCard> queue_;
    std::uint32_t version_ = 0;
    std::uint32_t anim_step_ = 0;
};

// ---------------------------------------------------------------- templates

namespace palette {
constexpr Rgb text{235, 238, 242}, dim{130, 138, 150}, accent{106, 168, 255}, ok{76, 217, 123},
    warn{255, 181, 71}, bad{255, 107, 107}, wechat{7, 193, 96}, alipay{22, 119, 255}, nav{0, 200, 255};
}

struct HomeInfo {
    int minute_of_day = 12 * 60;
    std::string weekday;       // "周五"
    int battery_percent = -1;
    bool phone = false;        // Wi-Fi link to the phone app
    bool ble = false;          // ANCS ready
    std::uint32_t unread = 0;  // notifications shown since the last look
    std::string activity;      // "步行"
};
HudCard home_card(const HomeInfo& info);

// A notification or a short message in the bottom band.
// Gone after ttl_ms (5 s), with a bar counting it down.
HudCard toast_card(const std::string& app, const std::string& title, const std::string& text, Rgb color,
                   SimTime ttl_ms = 5000);
// Any line the old text-only API showed (a reply, a hint).
HudCard line_card(const std::string& line, SimTime ttl_ms = 4000);
Rgb app_color(const std::string& app_name);

HudCard call_card(const std::string& caller, const std::string& via, bool silenced);
// Every icon (page 1) and every component (page 2), for checking the renderer.
HudCard gallery_card(int page);
// Listening after the wake word: a mic and a moving level meter (bottom band).
HudCard listening_card(SimTime ttl_ms = 4000);
// A hazard: a blinking red border and the warning on top, over whatever is up.
HudCard hazard_card(const std::string& text, SimTime ttl_ms = 3000);

struct NavView {
    std::string dest;
    Turn turn = Turn::straight;
    int step_meters = 0;     // to the next turn (-1: not known)
    std::string street;      // the street after the turn
    int left_meters = 0;     // to the destination (-1: not known, no progress bar)
    int total_meters = 1;
    int minutes = 0;         // -1: not known
};
// compact: the bottom half only (a call card is over the top half).
HudCard nav_card(const NavView& view, bool compact = false);

// A walking route (the phone's maps app computes it on a product; the
// simulator makes one up for any destination).
struct NavStep {
    Turn turn = Turn::straight;
    int meters = 0;      // to walk before this turn
    std::string street;  // the street after it
};
struct MapPoint {
    double x = 0, y = 0;  // meters east / north of the route's origin
};
struct NavRoute {
    std::string dest;
    std::vector<NavStep> steps;  // the last one is Turn::arrive
    std::vector<MapPoint> line;  // the route on the ground (hud_map.hpp); may be empty
    std::vector<std::pair<std::string, MapPoint>> pois;
    int total_meters() const;
};
NavView nav_view(const NavRoute& route, double walked_m, double speed_kmh, bool& arrived);
HudCard arrived_card(const std::string& dest);

struct MenuItem {
    std::string name;
    int price = 0;  // yuan
    int count = 0;
};
struct MenuView {
    std::string shop, table;
    std::vector<MenuItem> items;
    int cursor = 0;
};
HudCard menu_card(const MenuView& view);
HudCard order_card(const MenuView& view);  // the summary to confirm
HudCard done_card(const std::string& title, const std::string& detail);

// The route chooser (docs/hud-ui.md): when the phone offers more than one route
// to a destination, the wearer picks one before navigation starts. Same
// interaction as the menu (swipe to move, tap to start), one row per option.
struct RouteOption {
    int meters = 0;
    int seconds = -1;  // -1 unknown
    std::string via;   // "河南中路 · 南京东路"
};
struct RoutesView {
    std::string dest;
    std::vector<RouteOption> options;
    int cursor = 0;
};
HudCard routes_card(const RoutesView& view);

struct PayView {
    std::string what;        // "微信收款码"
    std::string payee;       // merchant, when known
    int seconds_left = 8;
    int seconds_total = 8;
    bool link = false;       // a link to open rather than a payment
};
HudCard pay_card(const PayView& view);

}  // namespace agent::glasses
