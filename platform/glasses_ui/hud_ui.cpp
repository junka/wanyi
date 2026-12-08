#include "hud_ui.hpp"

#include "hud_layout.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cmath>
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
    t.set_text(s);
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

const char* icon_name(Icon i) {
    static const char* const kNames[] = {"phone", "message", "mail", "bell", "battery", "bluetooth", "wifi", "signal",
                                         "location", "clock", "mic", "camera", "check", "cross", "warning", "heart",
                                         "music", "calendar", "person", "glasses", "navigation", "qr", "yuan", "home"};
    const auto k = static_cast<std::size_t>(i);
    return k < static_cast<std::size_t>(Icon::count) ? kNames[k] : "?";
}

const char* icon_zh(Icon i) {
    static const char* const kNames[] = {"电话", "消息", "邮件", "提醒", "电量", "蓝牙", "Wi-Fi", "信号",
                                         "位置", "时间", "麦克风", "相机", "完成", "关闭", "警告", "心率",
                                         "音乐", "日历", "联系人", "眼镜", "导航", "二维码", "付款", "主页"};
    const auto k = static_cast<std::size_t>(i);
    return k < static_cast<std::size_t>(Icon::count) ? kNames[k] : "?";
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
    static const char* const kTypes[] = {"text", "rect", "frame", "bar", "arrow", "circle",
                                         "ring", "line", "icon", "badge", "sparkline", "image"};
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
    s.since = now;
    s.until = card.ttl_ms > 0 ? now + card.ttl_ms : 0;
    s.animated = false;
    for (const Widget& w : card.widgets) s.animated = s.animated || w.anim != Anim::none;
    s.card = std::move(card);
    ++version_;
}

void HudScreen::clear(HudLayer layer) {
    Slot& s = slots_[static_cast<std::size_t>(layer)];
    if (!s.used) return;
    s = Slot{};
    ++version_;
}

void HudScreen::enqueue_toast(HudCard card, SimTime now) {
    const Slot& toast = slots_[static_cast<std::size_t>(HudLayer::toast)];
    if (!toast.used || (toast.until != 0 && now >= toast.until)) {
        set(HudLayer::toast, std::move(card), now);
        return;
    }
    if (queue_.size() == kMaxQueued) queue_.pop_front();
    queue_.push_back(std::move(card));
    ++version_;  // the "还有 N 条" badge
}

bool HudScreen::tick(SimTime now) {
    bool changed = false;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        Slot& s = slots_[i];
        if (s.used && s.until != 0 && now >= s.until) {
            s = Slot{};
            changed = true;
            if (i == static_cast<std::size_t>(HudLayer::toast) && !queue_.empty()) {
                HudCard next = std::move(queue_.front());
                queue_.pop_front();
                set(HudLayer::toast, std::move(next), now);
            }
        }
    }
    // Animations step 5 times a second (a redraw of what moves only).
    bool animated = false;
    for (const HudCard* c : visible()) {
        for (const Slot& s : slots_) animated = animated || (s.used && s.animated && &s.card == c);
    }
    const std::uint32_t step = static_cast<std::uint32_t>(now / 200);
    if (animated && step != anim_step_) {
        anim_step_ = step;
        changed = true;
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
    for (HudLayer l : {HudLayer::caption, HudLayer::toast}) {
        const Slot& s = slots_[static_cast<std::size_t>(l)];
        if (s.used) out.push_back(&s.card);
    }
    if (alert.used) out.push_back(&alert.card);  // a call over the top half
    return out;
}

std::vector<Widget> HudScreen::compose(SimTime now) const {
    std::vector<Widget> out;
    for (const HudCard* c : visible()) {
        const Slot* slot = nullptr;
        for (const Slot& s : slots_) {
            if (s.used && &s.card == c) slot = &s;
        }
        for (const Widget& w : c->widgets) {
            Widget x = w;
            switch (w.anim) {
                case Anim::countdown:
                    if (slot != nullptr && slot->until > slot->since) {
                        const double left = static_cast<double>(slot->until > now ? slot->until - now : 0) /
                                            static_cast<double>(slot->until - slot->since);
                        x.value = static_cast<std::uint8_t>(std::lround(std::clamp(left, 0.0, 1.0) * 100));
                    }
                    break;
                case Anim::level: {
                    // A speaking-like meter: each bar its own phase.
                    const double t = static_cast<double>(now) / 1000.0;
                    const double f = 0.35 + 0.65 * std::abs(std::sin(t * 5.3 + w.value * 1.7) * std::cos(t * 2.1 + w.value));
                    const int h = std::max<int>(4, static_cast<int>(w.h * f));
                    x.y = static_cast<std::int16_t>(w.y + (w.h - h) / 2);
                    x.h = static_cast<std::int16_t>(h);
                    break;
                }
                case Anim::blink:
                    if ((now / 400) % 2 == 1) continue;
                    break;
                case Anim::none:
                    break;
            }
            out.push_back(std::move(x));
        }
        // More notifications waiting: a badge on the current one.
        if (slot == &slots_[static_cast<std::size_t>(HudLayer::toast)] && !queue_.empty()) {
            Widget b;
            b.type = WidgetType::badge;
            b.set_text("还有 " + std::to_string(queue_.size()) + " 条");
            b.size = 14;
            b.w = 84;
            b.h = 24;
            b.x = static_cast<std::int16_t>(kHudWidth - 40 - b.w);
            b.y = 258;
            b.color = palette::accent;
            b.aux_color = Rgb{0, 0, 0};
            out.push_back(std::move(b));
        }
    }
    return out;
}

// --------------------------------------------------------------- templates

HudCard home_card(const HomeInfo& i) {
    using namespace ui;
    HudCard c;
    c.name = "home";
    char clock[8];
    std::snprintf(clock, sizeof(clock), "%02d:%02d", (i.minute_of_day / 60) % 24, i.minute_of_day % 60);
    std::vector<Node> status{spacer()};
    if (i.phone) status.push_back(icon(Icon::phone, 22, palette::dim));
    if (i.ble) status.push_back(icon(Icon::bluetooth, 22, palette::dim));
    if (i.battery_percent >= 0) {
        status.push_back(icon(Icon::battery, 32, palette::dim, i.battery_percent));
        status.push_back(text(std::to_string(i.battery_percent) + "%", 18,
                              i.battery_percent <= 20 ? palette::warn : palette::dim));
    }
    std::vector<Node> body{row(std::move(status), 8),
                           row({text(clock, 60, palette::text, true), spacer(),
                                text(i.activity, 20, palette::dim)},
                               12, Align::center)};
    if (!i.weekday.empty()) body.push_back(text(i.weekday, 20, palette::dim));
    if (i.unread > 0) {
        body.push_back(spacer(0, 6, 0));
        body.push_back(row({icon(Icon::bell, 24, palette::accent),
                            text(std::to_string(i.unread) + " 条新通知", 20, palette::accent)},
                           8));
    }
    layout(column(std::move(body), 6), 32, 20, kHudWidth - 64, 260, c.widgets);
    layout(text("轻触 看一看 · 说“你好眼镜”", 16, Rgb{70, 76, 88}, false, 1, 1), 0, 364, kHudWidth, 24, c.widgets);
    return c;
}

Icon app_icon(const std::string& app) {
    if (app == "微信" || app == "信息" || app == "短信" || app == "QQ") return Icon::message;
    if (app == "电话") return Icon::phone;
    if (app == "日历" || app == "提醒事项" || app == "时钟") return Icon::calendar;
    if (app == "邮件") return Icon::mail;
    if (app == "支付宝") return Icon::yuan;
    return Icon::bell;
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
    using namespace ui;
    HudCard c;
    c.name = "toast";
    c.ttl_ms = ttl_ms;
    // Down to the bottom edge, so hints under it do not show through.
    layout(box(row({icon(app_icon(app), 40, color),
                    flexible(column({text(app, 16, color, true), text(title, 24, palette::text, true),
                                     text(body, 20, palette::text, false, 2)},
                                    2))},
                   16, Align::start),
               BoxStyle().padding(18, 12).background(Rgb{18, 22, 30}, 14).accent_bar(color, 6)),
           20, 248, kHudWidth - 40, 148, c.widgets);
    // The time left, as a thin bar along the bottom edge.
    Widget bar;
    bar.type = WidgetType::bar;
    bar.x = 34, bar.y = 388, bar.w = kHudWidth - 68, bar.h = 3;
    bar.color = color;
    bar.value = 100;
    bar.anim = Anim::countdown;
    c.widgets.push_back(bar);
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
    using namespace ui;
    HudCard c;
    c.name = "call";
    c.full_screen = false;
    layout(box(row({stack({ring(100, 84, 4, palette::ok), icon(Icon::phone, 44, palette::ok)}),
                    flexible(column({text(via, 22, palette::ok, true), text(caller, 52, palette::text, true),
                                     text(silenced ? "已静音 · 请在手机上接听" : "轻触静音 · 在手机上接听", 20,
                                          silenced ? palette::dim : palette::text)},
                                    4))},
                   22, Align::center),
               BoxStyle().padding(24, 14).background(Rgb{12, 26, 18}, 16).accent_bar(palette::ok, 8)),
           16, 8, kHudWidth - 32, 184, c.widgets);
    return c;
}

HudCard listening_card(SimTime ttl_ms) {
    using namespace ui;
    HudCard c;
    c.name = "listening";
    c.ttl_ms = ttl_ms;
    c.full_screen = false;
    layout(box(row({icon(Icon::mic, 36, palette::accent), text("聆听中…", 24, palette::text, true), spacer()}, 14),
               BoxStyle().padding(20, 14).background(Rgb{18, 22, 30}, 14)),
           20, 12, kHudWidth - 40, 76, c.widgets);  // the top band: notifications keep the bottom
    // The level meter on the right: bars that move while the SoC listens.
    for (int i = 0; i < 7; ++i) {
        Widget bar;
        bar.type = WidgetType::rect;
        bar.x = static_cast<std::int16_t>(kHudWidth - 200 + i * 20);
        bar.y = 26;
        bar.w = 10;
        bar.h = 48;
        bar.radius = 5;
        bar.color = palette::accent;
        bar.value = static_cast<std::uint8_t>(i);
        bar.anim = Anim::level;
        c.widgets.push_back(bar);
    }
    return c;
}

HudCard hazard_card(const std::string& message, SimTime ttl_ms) {
    using namespace ui;
    HudCard c;
    c.name = "hazard";
    c.ttl_ms = ttl_ms;
    c.full_screen = false;
    Widget border;
    border.type = WidgetType::frame;
    border.x = 2, border.y = 2, border.w = kHudWidth - 4, border.h = kHudHeight - 4;
    border.color = palette::bad;
    border.stroke = 8;
    border.radius = 18;
    border.anim = Anim::blink;
    c.widgets.push_back(border);
    std::string what = message;
    if (what.rfind("⚠", 0) == 0) what = what.substr(std::string("⚠").size());
    while (!what.empty() && what.front() == ' ') what.erase(0, 1);
    layout(box(row({icon(Icon::warning, 40, palette::bad), text(what, 30, palette::text, true)}, 14),
               BoxStyle().padding(20, 10).background(Rgb{40, 12, 12}, 14)),
           60, 24, kHudWidth - 120, 64, c.widgets);
    return c;
}

// --- the component gallery --------------------------------------------------------

HudCard gallery_card(int page) {
    using namespace ui;
    HudCard c;
    c.name = "gallery";
    if (page <= 1) {  // every icon with its name
        std::vector<Node> rows{text("图标 · " + std::to_string(static_cast<int>(Icon::count)) + " 个", 22, palette::text, true)};
        const int per_row = 8;
        for (int r = 0; r * per_row < static_cast<int>(Icon::count); ++r) {
            std::vector<Node> cells;
            for (int k = r * per_row; k < std::min((r + 1) * per_row, static_cast<int>(Icon::count)); ++k) {
                const Icon id = static_cast<Icon>(k);
                const Rgb col = k % 4 == 0 ? palette::accent : k % 4 == 1 ? palette::ok : k % 4 == 2 ? palette::warn : palette::text;
                cells.push_back(box(column({icon(id, 40, col, 70), text(icon_zh(id), 14, palette::dim, false, 1, 1)}, 4,
                                           Align::center),
                                    BoxStyle().size(68, 72).aligned(Align::center)));
            }
            rows.push_back(row(std::move(cells), 4));
        }
        layout(column(std::move(rows), 10), 20, 12, kHudWidth - 40, 376, c.widgets);
        return c;
    }
    // Components: status bar, list items, progress, rings, stats, buttons, chips, wrapped text, image.
    auto qr = std::make_shared<std::vector<std::uint8_t>>(21 * 21 * 3, 0);
    for (int y = 0; y < 21; ++y) {
        for (int x = 0; x < 21; ++x) {
            const bool finder = (x < 7 && y < 7) || (x > 13 && y < 7) || (x < 7 && y > 13);
            const int fx = x > 13 ? x - 14 : x, fy = y > 13 ? y - 14 : y;
            const bool on = finder ? (fx == 0 || fx == 6 || fy == 0 || fy == 6 || (fx >= 2 && fx <= 4 && fy >= 2 && fy <= 4))
                                   : ((x * 7 + y * 13 + x * y) % 3 == 0);
            if (on) std::fill_n(qr->begin() + (y * 21 + x) * 3, 3, std::uint8_t{235});
        }
    }
    StatusInfo st;
    st.phone = st.ble = st.wifi = true;
    st.battery = 76;
    Node left = column({list_item(Icon::message, palette::wechat, "张三", "晚上一起吃饭吗", "3"),
                        list_item(Icon::calendar, palette::bad, "产品评审", "15:00 · 3 楼会议室", "10 分钟"),
                        box(column({text("下载中 62%", 16, palette::dim), progress(62, 10, palette::accent)}, 6),
                            BoxStyle().padding(14, 4)),
                        box(text("多行文字会按宽度自动换行，超出行数时末尾显示省略号，适合消息正文和翻译结果。", 18,
                                 palette::text, false, 2),
                            BoxStyle().padding(14, 4))},
                       6, Align::stretch);
    Node right = column({row({ring(76, 76, 8, palette::ok, "76%", 18), ring(40, 76, 8, palette::warn, "8s", 20)}, 12),
                         row({stat("72", "bpm", "心率", palette::bad),
                              sparkline({420, 460, 440, 520, 610, 580, 650, 700, 640, 690}, 110, 44, palette::bad)},
                             10, Align::end),
                         row({image(qr, 21, 21, 63, 63), column({chip("步行", palette::ok), chip("免打扰", palette::warn)}, 6)},
                             12)},
                        12, Align::start);
    layout(column({status_bar(st), divider(Rgb{38, 42, 51}),
                   row({flexible(left), box(right, BoxStyle().size(220, 0))}, 12, Align::start),
                   row({spacer(), button("取消", palette::dim), button("确认", palette::ok, true), badge("NEW", 14, palette::bad, palette::text)},
                       12)},
                  8, Align::stretch),
           20, 10, kHudWidth - 40, 380, c.widgets);
    return c;
}

// "剩余 1.2 km · 约 9 分钟"; parts the source did not give are left out.
static std::string remaining_text(const NavView& v) {
    if (v.left_meters < 0) return "";
    std::string out = "剩余 " + meters(v.left_meters);
    if (v.minutes >= 0) out += " · 约 " + std::to_string(std::max(1, v.minutes)) + " 分钟";
    return out;
}

HudCard nav_card(const NavView& v, bool compact) {
    HudCard c;
    c.name = "nav";
    const std::string step = v.step_meters >= 0 ? meters(v.step_meters) : std::string("--");
    if (compact) {
        c.widgets.push_back(box(WidgetType::arrow, 32, 214, 110, 110, palette::nav, static_cast<std::uint8_t>(v.turn)));
        c.widgets.push_back(text(168, 268, step, 48, palette::text, true));
        c.widgets.push_back(text(170, 308, std::string(turn_zh(v.turn)) + (v.street.empty() ? "" : " · " + v.street), 24,
                                 palette::nav, false, 0, kHudWidth - 200));
        if (v.left_meters >= 0) c.widgets.push_back(text(40, 372, remaining_text(v), 20, palette::dim));
        c.widgets.push_back(text(0, 372, v.dest, 20, palette::dim, false, 2, kHudWidth - 40));
        return c;
    }
    c.widgets.push_back(box(WidgetType::arrow, 40, 70, 170, 170, palette::nav, static_cast<std::uint8_t>(v.turn)));
    c.widgets.push_back(text(240, 140, step, 64, palette::text, true));
    c.widgets.push_back(text(242, 190, std::string(turn_zh(v.turn)) + (v.street.empty() ? "" : " · " + v.street), 26,
                             palette::nav, false, 0, kHudWidth - 280));
    if (v.left_meters >= 0) {
        const int done = v.total_meters > 0 ? 100 - std::clamp(v.left_meters * 100 / v.total_meters, 0, 100) : 0;
        c.widgets.push_back(box(WidgetType::bar, 40, 300, kHudWidth - 80, 8, palette::nav, static_cast<std::uint8_t>(done)));
        c.widgets.push_back(text(40, 346, remaining_text(v), 22, palette::text));
    }
    c.widgets.push_back(text(0, 346, v.dest, 22, palette::dim, false, 2, kHudWidth - 40));
    return c;
}

int NavRoute::total_meters() const {
    int m = 0;
    for (const NavStep& s : steps) m += s.meters;
    return m;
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

// The route chooser: one row per alternative (distance, time, the roads), the
// cursor row highlighted. Same interaction as the menu.
HudCard routes_card(const RoutesView& v) {
    HudCard c;
    c.name = "routes";
    c.widgets.push_back(text(32, 44, "到 " + v.dest + " 的路线", 22, palette::text, true));
    const int n = static_cast<int>(v.options.size());
    for (int i = 0; i < n && i < 4; ++i) {
        const RouteOption& opt = v.options[static_cast<std::size_t>(i)];
        const int y = 76 + i * 62;
        const bool on = i == v.cursor;
        if (on) c.widgets.push_back(box(WidgetType::rect, 24, y, kHudWidth - 48, 54, Rgb{22, 44, 66}));
        // The distance is the headline; the time (when the SDK gave one) and the
        // roads follow.
        const std::string distance = opt.meters >= 1000
                                         ? std::to_string(opt.meters / 1000) + "." + std::to_string((opt.meters % 1000) / 100) + " 公里"
                                         : std::to_string(opt.meters) + " 米";
        c.widgets.push_back(text(44, y + 30, distance, 26, on ? palette::text : palette::dim, true));
        if (opt.seconds >= 0) {
            const int mins = std::max(1, opt.seconds / 60);
            c.widgets.push_back(text(0, y + 30, "约 " + std::to_string(mins) + " 分钟", 22, palette::nav, false, 2,
                                     kHudWidth - 44));
        }
        if (!opt.via.empty()) {
            c.widgets.push_back(text(44, y + 50, "沿 " + opt.via, 16, Rgb{150, 158, 170}, false, 0, kHudWidth - 44));
        }
    }
    c.widgets.push_back(text(0, 384, "前后滑动选择 · 轻触开始导航", 16, Rgb{90, 96, 110}, false, 1, kHudWidth));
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

// Bounded elements (docs/ui-boundaries.md): text and points have compile-time
// caps. set_text clips on a UTF-8 boundary (never mid-character); push_point
// drops the overflow. Neither fails -- a clipped or thinned element still
// draws. The clip walks back from the cap over continuation bytes (10xxxxxx),
// so a multi-byte character straddling the cap is dropped whole.
void Widget::set_text(const std::string& s) {
    if (s.size() <= kWidgetTextCap) {
        text = s;
        return;
    }
    std::size_t n = kWidgetTextCap;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    text.assign(s, 0, n);
}

void Widget::push_point(std::int16_t v) {
    if (points.size() < kWidgetPointsCap) points.push_back(v);
}

}  // namespace agent::glasses
