#include "hud_ui.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cstdio>

namespace agent::glasses {
namespace {

Widget text(int x, int y, const std::string& s, int size, Rgb color, bool bold = false, std::uint8_t align = 0,
            int w = 0) {
    Widget t;
    t.type = WidgetType::text;
    t.x = static_cast<std::int16_t>(x);
    t.y = static_cast<std::int16_t>(y);
    t.w = static_cast<std::int16_t>(w);
    t.text = s;
    t.size = static_cast<std::uint8_t>(size);
    t.color = color;
    t.bold = bold;
    t.align = align;
    return t;
}

Widget box(WidgetType type, int x, int y, int w, int h, Rgb color, std::uint8_t value = 0) {
    Widget b;
    b.type = type;
    b.x = static_cast<std::int16_t>(x);
    b.y = static_cast<std::int16_t>(y);
    b.w = static_cast<std::int16_t>(w);
    b.h = static_cast<std::int16_t>(h);
    b.color = color;
    b.value = value;
    return b;
}

std::string hex(Rgb c) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", c.r, c.g, c.b);
    return buf;
}

std::string meters(int m) {
    char buf[32];
    if (m >= 1000) {
        std::snprintf(buf, sizeof(buf), "%.1f km", m / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%d m", m < 0 ? 0 : m);
    }
    return buf;
}

std::string yuan(int v) { return "¥" + std::to_string(v); }

}  // namespace

const char* turn_zh(Turn t) {
    switch (t) {
        case Turn::straight: return "直行";
        case Turn::left: return "左转";
        case Turn::right: return "右转";
        case Turn::slight_left: return "向左前方";
        case Turn::slight_right: return "向右前方";
        case Turn::u_turn: return "掉头";
        case Turn::arrive: return "到达";
    }
    return "";
}

const char* turn_id(Turn t) {
    switch (t) {
        case Turn::straight: return "straight";
        case Turn::left: return "left";
        case Turn::right: return "right";
        case Turn::slight_left: return "slight_left";
        case Turn::slight_right: return "slight_right";
        case Turn::u_turn: return "u_turn";
        case Turn::arrive: return "arrive";
    }
    return "straight";
}

bool parse_turn(const std::string& id, Turn& out) {
    for (int i = 0; i <= static_cast<int>(Turn::arrive); ++i) {
        if (id == turn_id(static_cast<Turn>(i))) {
            out = static_cast<Turn>(i);
            return true;
        }
    }
    return false;
}

std::string hud_json(const std::vector<const HudCard*>& visible) {
    namespace json = claude::json;
    std::string o = "{\"layers\":[";
    for (std::size_t i = 0; i < visible.size(); ++i) {
        if (i > 0) o += ',';
        json::append_string(o, visible[i]->name);
    }
    o += "],\"w\":[";
    bool first = true;
    static const char* const kTypes[] = {"text", "rect", "frame", "bar", "arrow"};
    for (const HudCard* card : visible) {
        for (const Widget& w : card->widgets) {
            o += first ? "{" : ",{";
            first = false;
            o += "\"t\":\"" + std::string(kTypes[static_cast<int>(w.type)]) + "\",\"x\":" + std::to_string(w.x) +
                 ",\"y\":" + std::to_string(w.y) + ",\"w\":" + std::to_string(w.w) + ",\"h\":" + std::to_string(w.h) +
                 ",\"c\":\"" + hex(w.color) + "\"";
            if (w.type == WidgetType::text) {
                o += ",\"s\":" + std::to_string(w.size) + ",\"b\":" + (w.bold ? "1" : "0") +
                     ",\"a\":" + std::to_string(w.align) + ",\"txt\":";
                json::append_string(o, w.text);
            } else {
                o += ",\"v\":" + std::to_string(w.value);
            }
            o += "}";
        }
    }
    return o + "]}";
}

// ------------------------------------------------------------------ screen

void HudScreen::set(HudLayer layer, HudCard card, SimTime now) {
    Slot& s = slots_[static_cast<std::size_t>(layer)];
    s.used = true;
    s.until = card.ttl_ms > 0 ? now + card.ttl_ms : 0;
    s.card = std::move(card);
    ++version_;
}

void HudScreen::clear(HudLayer layer) {
    Slot& s = slots_[static_cast<std::size_t>(layer)];
    if (!s.used) return;
    s = Slot{};
    ++version_;
}

bool HudScreen::tick(SimTime now) {
    bool changed = false;
    for (Slot& s : slots_) {
        if (s.used && s.until != 0 && now >= s.until) {
            s = Slot{};
            changed = true;
        }
    }
    if (changed) ++version_;
    return changed;
}

const HudCard* HudScreen::card(HudLayer layer) const {
    const Slot& s = slots_[static_cast<std::size_t>(layer)];
    return s.used ? &s.card : nullptr;
}

std::vector<const HudCard*> HudScreen::visible() const {
    std::vector<const HudCard*> out;
    const Slot& alert = slots_[static_cast<std::size_t>(HudLayer::alert)];
    if (alert.used && alert.card.full_screen) {
        out.push_back(&alert.card);  // a payment owns the screen
        return out;
    }
    const Slot& app = slots_[static_cast<std::size_t>(HudLayer::app)];
    const Slot& home = slots_[static_cast<std::size_t>(HudLayer::home)];
    if (app.used) {
        out.push_back(&app.card);
    } else if (home.used) {
        out.push_back(&home.card);
    }
    const Slot& toast = slots_[static_cast<std::size_t>(HudLayer::toast)];
    if (toast.used) out.push_back(&toast.card);
    if (alert.used) out.push_back(&alert.card);  // a call over the top half
    return out;
}

// --------------------------------------------------------------- templates

HudCard home_card(const HomeInfo& i) {
    HudCard c;
    c.name = "home";
    char clock[8];
    std::snprintf(clock, sizeof(clock), "%02d:%02d", (i.minute_of_day / 60) % 24, i.minute_of_day % 60);
    c.widgets.push_back(text(32, 76, clock, 56, palette::text, true));
    if (!i.weekday.empty()) c.widgets.push_back(text(36, 108, i.weekday, 20, palette::dim));
    // Status, top right.
    std::string status;
    if (i.phone) status += "手机 ";
    if (i.ble) status += "蓝牙 ";
    if (i.battery_percent >= 0) status += std::to_string(i.battery_percent) + "%";
    c.widgets.push_back(text(0, 44, status, 20, i.battery_percent >= 0 && i.battery_percent < 20 ? palette::warn : palette::dim,
                             false, 2, kHudWidth - 32));
    if (!i.activity.empty()) c.widgets.push_back(text(0, 72, i.activity, 20, palette::dim, false, 2, kHudWidth - 32));
    if (i.unread > 0) {
        c.widgets.push_back(box(WidgetType::rect, 32, 136, 132, 34, Rgb{40, 48, 64}));
        c.widgets.push_back(text(32, 160, std::to_string(i.unread) + " 条新通知", 18, palette::accent, false, 1, 132));
    }
    c.widgets.push_back(text(0, 380, "轻触 看一看 · 说“你好眼镜”", 16, Rgb{70, 76, 88}, false, 1, kHudWidth));
    return c;
}

Rgb app_color(const std::string& app) {
    if (app == "微信" || app == "WeChat") return palette::wechat;
    if (app == "支付宝") return palette::alipay;
    if (app == "信息" || app == "短信") return palette::ok;
    if (app == "电话") return palette::ok;
    if (app == "日历" || app == "提醒事项") return palette::bad;
    if (app == "邮件") return palette::accent;
    return palette::warn;
}

HudCard toast_card(const std::string& app, const std::string& title, const std::string& body, Rgb color,
                   SimTime ttl_ms) {
    HudCard c;
    c.name = "toast";
    c.ttl_ms = ttl_ms;
    // Down to the bottom edge, so hints under it do not show through.
    c.widgets.push_back(box(WidgetType::rect, 24, 272, kHudWidth - 48, 124, Rgb{18, 22, 30}));
    c.widgets.push_back(box(WidgetType::rect, 24, 272, 6, 124, color));
    c.widgets.push_back(text(44, 304, app, 18, color, true));
    c.widgets.push_back(text(44, 336, title, 24, palette::text, true, 0, kHudWidth - 92));
    c.widgets.push_back(text(44, 366, body, 20, palette::text, false, 0, kHudWidth - 92));
    return c;
}

HudCard line_card(const std::string& line, SimTime ttl_ms) {
    HudCard c;
    c.name = "line";
    c.ttl_ms = ttl_ms;
    c.widgets.push_back(box(WidgetType::rect, 24, 316, kHudWidth - 48, 80, Rgb{18, 22, 30}));
    c.widgets.push_back(text(44, 364, line, 24, palette::text, false, 0, kHudWidth - 88));
    return c;
}

HudCard call_card(const std::string& caller, const std::string& via, bool silenced) {
    // The top half: what was below (navigation, the watch face) stays in the
    // bottom half, so a call does not hide the way.
    HudCard c;
    c.name = "call";
    c.full_screen = false;
    c.widgets.push_back(box(WidgetType::rect, 16, 8, kHudWidth - 32, 184, Rgb{12, 26, 18}));
    c.widgets.push_back(box(WidgetType::rect, 16, 8, 8, 184, palette::ok));
    c.widgets.push_back(text(48, 52, via, 22, palette::ok, true));
    c.widgets.push_back(text(48, 122, caller, 56, palette::text, true, 0, kHudWidth - 96));
    c.widgets.push_back(text(48, 168, silenced ? "已静音 · 请在手机上接听" : "轻触静音 · 在手机上接听", 20,
                             silenced ? palette::dim : palette::text));
    return c;
}

HudCard nav_card(const NavView& v, bool compact) {
    HudCard c;
    c.name = "nav";
    if (compact) {
        c.widgets.push_back(box(WidgetType::arrow, 32, 214, 110, 110, palette::nav, static_cast<std::uint8_t>(v.turn)));
        c.widgets.push_back(text(168, 268, meters(v.step_meters), 48, palette::text, true));
        c.widgets.push_back(text(170, 308, std::string(turn_zh(v.turn)) + (v.street.empty() ? "" : " · " + v.street), 24,
                                 palette::nav, false, 0, kHudWidth - 200));
        c.widgets.push_back(text(40, 372, "剩余 " + meters(v.left_meters) + " · 约 " + std::to_string(std::max(1, v.minutes)) +
                                              " 分钟",
                                 20, palette::dim));
        c.widgets.push_back(text(0, 372, v.dest, 20, palette::dim, false, 2, kHudWidth - 40));
        return c;
    }
    c.widgets.push_back(box(WidgetType::arrow, 40, 70, 170, 170, palette::nav, static_cast<std::uint8_t>(v.turn)));
    c.widgets.push_back(text(240, 140, meters(v.step_meters), 64, palette::text, true));
    c.widgets.push_back(text(242, 190, std::string(turn_zh(v.turn)) + (v.street.empty() ? "" : " · " + v.street), 26,
                             palette::nav, false, 0, kHudWidth - 280));
    const int done = v.total_meters > 0 ? 100 - std::clamp(v.left_meters * 100 / v.total_meters, 0, 100) : 0;
    c.widgets.push_back(box(WidgetType::bar, 40, 300, kHudWidth - 80, 8, palette::nav, static_cast<std::uint8_t>(done)));
    c.widgets.push_back(text(40, 346, "剩余 " + meters(v.left_meters) + " · 约 " + std::to_string(std::max(1, v.minutes)) +
                                          " 分钟",
                             22, palette::text));
    c.widgets.push_back(text(0, 346, v.dest, 22, palette::dim, false, 2, kHudWidth - 40));
    return c;
}

int NavRoute::total_meters() const {
    int m = 0;
    for (const NavStep& s : steps) m += s.meters;
    return m;
}

NavRoute demo_route(const std::string& dest) {
    NavRoute r;
    r.dest = dest;
    r.steps = {{Turn::straight, 0, "南京东路"},
               {Turn::right, 120, "河南中路"},
               {Turn::left, 90, "福州路"},
               {Turn::slight_right, 150, "江西中路"},
               {Turn::arrive, 60, dest}};
    return r;
}

NavView nav_view(const NavRoute& route, double walked_m, double speed_kmh, bool& arrived) {
    NavView v;
    v.dest = route.dest;
    v.total_meters = std::max(1, route.total_meters());
    double before = 0;  // meters to the start of the current leg
    arrived = true;
    for (std::size_t i = 1; i < route.steps.size(); ++i) {
        const NavStep& next = route.steps[i];
        if (walked_m < before + next.meters) {
            v.turn = next.turn;
            v.step_meters = static_cast<int>(before + next.meters - walked_m + 0.5);
            v.street = next.street;
            arrived = false;
            break;
        }
        before += next.meters;
    }
    v.left_meters = std::max(0, static_cast<int>(v.total_meters - walked_m + 0.5));
    const double mps = std::max(0.5, speed_kmh / 3.6);
    v.minutes = static_cast<int>(v.left_meters / mps / 60.0 + 0.999);
    return v;
}

HudCard arrived_card(const std::string& dest) {
    HudCard c;
    c.name = "nav";
    c.ttl_ms = 5000;
    c.widgets.push_back(box(WidgetType::arrow, 235, 60, 170, 170, palette::ok, static_cast<std::uint8_t>(Turn::arrive)));
    c.widgets.push_back(text(0, 290, "已到达 " + dest, 34, palette::text, true, 1, kHudWidth));
    return c;
}

HudCard menu_card(const MenuView& v) {
    HudCard c;
    c.name = "menu";
    int count = 0, total = 0;
    for (const MenuItem& i : v.items) {
        count += i.count;
        total += i.count * i.price;
    }
    c.widgets.push_back(text(32, 44, v.shop + (v.table.empty() ? "" : " · " + v.table), 22, palette::text, true));
    c.widgets.push_back(text(0, 44, "已点 " + std::to_string(count) + " · " + yuan(total), 22, palette::warn, true, 2,
                             kHudWidth - 32));
    // Five rows around the cursor.
    const int n = static_cast<int>(v.items.size());
    const int first = std::clamp(v.cursor - 2, 0, std::max(0, n - 5));
    for (int row = 0; row < 5 && first + row < n; ++row) {
        const int i = first + row;
        const MenuItem& item = v.items[static_cast<std::size_t>(i)];
        const int y = 70 + row * 52;
        const bool on = i == v.cursor;
        if (on) c.widgets.push_back(box(WidgetType::rect, 24, y, kHudWidth - 48, 46, Rgb{28, 44, 72}));
        c.widgets.push_back(text(44, y + 32, item.name, 24, on ? palette::text : palette::dim, on, 0, 360));
        if (item.count > 0) c.widgets.push_back(text(420, y + 32, "×" + std::to_string(item.count), 22, palette::ok, true));
        c.widgets.push_back(text(0, y + 32, yuan(item.price), 22, on ? palette::text : palette::dim, false, 2,
                                 kHudWidth - 44));
    }
    c.widgets.push_back(text(0, 384, "前后滑动选择 · 轻触加一份 · 说“下单”", 16, Rgb{90, 96, 110}, false, 1, kHudWidth));
    return c;
}

HudCard order_card(const MenuView& v) {
    HudCard c;
    c.name = "order";
    c.widgets.push_back(text(32, 48, "确认下单 · " + v.shop + (v.table.empty() ? "" : " " + v.table), 24, palette::text,
                             true));
    int y = 90, total = 0;
    for (const MenuItem& i : v.items) {
        if (i.count == 0) continue;
        total += i.count * i.price;
        if (y > 280) continue;
        c.widgets.push_back(text(44, y, i.name + " ×" + std::to_string(i.count), 22, palette::text, false, 0, 420));
        c.widgets.push_back(text(0, y, yuan(i.count * i.price), 22, palette::dim, false, 2, kHudWidth - 44));
        y += 34;
    }
    c.widgets.push_back(box(WidgetType::rect, 32, 300, kHudWidth - 64, 2, palette::dim));
    c.widgets.push_back(text(0, 340, "合计 " + yuan(total), 30, palette::warn, true, 2, kHudWidth - 44));
    c.widgets.push_back(text(0, 384, "轻触或说“确认”下单 · 说“返回”继续点", 16, Rgb{90, 96, 110}, false, 1, kHudWidth));
    return c;
}

HudCard done_card(const std::string& title, const std::string& detail) {
    HudCard c;
    c.name = "done";
    c.ttl_ms = 4000;
    c.widgets.push_back(box(WidgetType::arrow, 270, 70, 100, 100, palette::ok, static_cast<std::uint8_t>(Turn::arrive)));
    c.widgets.push_back(text(0, 230, title, 32, palette::text, true, 1, kHudWidth));
    c.widgets.push_back(text(0, 272, detail, 20, palette::dim, false, 1, kHudWidth));
    return c;
}

HudCard pay_card(const PayView& v) {
    HudCard c;
    c.name = v.link ? "link" : "pay";
    c.ttl_ms = static_cast<SimTime>(std::max(1, v.seconds_left)) * 1000;
    const Rgb color = v.what.find("支付宝") != std::string::npos ? palette::alipay
                      : v.link                                   ? palette::accent
                                                                 : palette::wechat;
    c.widgets.push_back(box(WidgetType::frame, 100, 60, 440, 280, color));
    c.widgets.push_back(text(100, 116, v.link ? "打开链接" : "付款", 22, color, true, 1, 440));
    c.widgets.push_back(text(100, 176, v.what, 36, palette::text, true, 1, 440));
    c.widgets.push_back(text(100, 214, v.payee.empty() ? (v.link ? "将在手机上打开" : "金额在手机上输入") : v.payee, 20,
                             palette::dim, false, 1, 440));
    const int pct = v.seconds_total > 0 ? std::clamp(v.seconds_left * 100 / v.seconds_total, 0, 100) : 0;
    c.widgets.push_back(box(WidgetType::bar, 140, 252, 360, 6, color, static_cast<std::uint8_t>(pct)));
    c.widgets.push_back(text(100, 300, v.link ? "轻触或说“确认”在手机打开" : "轻触或说“确认”付款", 20, palette::text,
                             false, 1, 440));
    return c;
}

}  // namespace agent::glasses
