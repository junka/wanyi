#include "microled_panel.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

constexpr std::size_t kTraceDepth = 12;
// DSI packet overhead per long packet (header + checksum) and the
// command-mode efficiency (LP/HS switching, blanking) — rough.
constexpr std::size_t kPacketOverhead = 6;
constexpr double kLinkEfficiency = 0.8;

std::string hex4(int v) {
    char b[8];
    std::snprintf(b, sizeof(b), "%04X", v & 0xFFFF);
    return b;
}

}  // namespace

MicroLedPanel::MicroLedPanel(MicroLedSpec spec) : spec_(std::move(spec)), gram_(spec_.width, spec_.height) {}

void MicroLedPanel::dcs(std::uint8_t cmd, const std::string& args, std::size_t bytes) {
    char head[8];
    std::snprintf(head, sizeof(head), "0x%02X", cmd);
    trace_.push_back(std::string(head) + (args.empty() ? "" : " " + args));
    if (trace_.size() > kTraceDepth) trace_.pop_front();
    const std::size_t on_wire = 1 + bytes + kPacketOverhead;
    stats_.bytes += on_wire;
    stats_.link_ms += static_cast<double>(on_wire) * 8.0 /
                      (spec_.dsi_lanes * spec_.lane_mbps * 1e6 * kLinkEfficiency) * 1000.0;
}

void MicroLedPanel::init(SimTime) {
    dcs(0x11, "", 0);                                  // exit_sleep_mode (120 ms before display on)
    dcs(0x3A, "77", 1);                                // set_pixel_format: 24 bpp
    dcs(0x51, hex4(brightness_).substr(2), 1);         // set_display_brightness
    initialized_ = true;
    on_ = false;  // display on with the first non-black frame
}

void MicroLedPanel::set_brightness(std::uint8_t level, SimTime) {
    if (level == brightness_) return;
    brightness_ = level;
    dcs(0x51, hex4(level).substr(2), 1);
}

void MicroLedPanel::write_window(const Framebuffer& f, int x0, int y0, int x1, int y1) {
    dcs(0x2A, hex4(x0) + " " + hex4(x1), 4);           // set_column_address
    dcs(0x2B, hex4(y0) + " " + hex4(y1), 4);           // set_page_address
    const int w = x1 - x0 + 1, h = y1 - y0 + 1;
    dcs(0x2C, std::to_string(w) + "×" + std::to_string(h) + " RGB888", static_cast<std::size_t>(w) * h * 3);
    for (int y = y0; y <= y1; ++y) {
        const std::size_t at = (static_cast<std::size_t>(y) * spec_.width + x0) * 3;
        std::memcpy(&gram_.rgb[at], &f.rgb[at], static_cast<std::size_t>(w) * 3);
    }
    ++stats_.windows;
    if (w == spec_.width && h == spec_.height) ++stats_.full;
    stats_.last_x = x0, stats_.last_y = y0, stats_.last_w = w, stats_.last_h = h;
}

void MicroLedPanel::present(const Framebuffer& f, SimTime now) {
    if (!initialized_) init(now);
    if (f.width != spec_.width || f.height != spec_.height) return;
    const int W = spec_.width, H = spec_.height;
    // Changed span per row, and the light emitted.
    std::vector<int> lo(static_cast<std::size_t>(H), W), hi(static_cast<std::size_t>(H), -1);
    double light = 0;
    bool any_lit = false;
    for (int y = 0; y < H; ++y) {
        const std::uint8_t* a = &f.rgb[static_cast<std::size_t>(y) * W * 3];
        const std::uint8_t* b = &gram_.rgb[static_cast<std::size_t>(y) * W * 3];
        for (int x = 0; x < W; ++x) {
            const std::uint8_t* p = a + x * 3;
            if (p[0] | p[1] | p[2]) {
                any_lit = true;
                light += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            }
            if (p[0] != b[x * 3] || p[1] != b[x * 3 + 1] || p[2] != b[x * 3 + 2]) {
                lo[static_cast<std::size_t>(y)] = std::min(lo[static_cast<std::size_t>(y)], x);
                hi[static_cast<std::size_t>(y)] = x;
            }
        }
    }
    apl_ = light / (255.0 * W * H);
    // Bands of changed rows (a gap of up to 8 unchanged rows is cheaper to
    // resend than a new window), each written as one window.
    bool changed = false;
    for (int y = 0; y < H;) {
        if (hi[static_cast<std::size_t>(y)] < 0) {
            ++y;
            continue;
        }
        int y1 = y, x0 = lo[static_cast<std::size_t>(y)], x1 = hi[static_cast<std::size_t>(y)];
        for (int k = y + 1; k < H && k <= y1 + 8; ++k) {
            if (hi[static_cast<std::size_t>(k)] >= 0) {
                y1 = k;
                x0 = std::min(x0, lo[static_cast<std::size_t>(k)]);
                x1 = std::max(x1, hi[static_cast<std::size_t>(k)]);
            }
        }
        write_window(f, x0, y, x1, y1);
        changed = true;
        y = y1 + 1;
    }
    if (changed) {
        ++stats_.presents;
        ++stats_.version;
    }
    // Emissive: an all-black frame turns the panel off, content turns it on.
    if (any_lit && !on_) {
        dcs(0x29, "", 0);  // set_display_on
        on_ = true;
        ++stats_.version;
    } else if (!any_lit && on_) {
        dcs(0x28, "", 0);  // set_display_off
        on_ = false;
        ++stats_.version;
    }
}

double MicroLedPanel::power_mw() const {
    if (!on_) return spec_.off_mw;
    return spec_.static_mw + spec_.full_white_mw * apl_ * (brightness_ / 255.0);
}

std::unique_ptr<IPanel> make_panel(MicroLedSpec spec) {
    return std::make_unique<MicroLedPanel>(std::move(spec));
}

bool parse_panel_json(const std::string& text, MicroLedSpec& spec, std::string& error) {
    json::Value root;
    if (!json::parse(text, root, error)) {
        error = "显示屏 JSON：" + error;
        return false;
    }
    const json::Value* panel = root.kind == json::Value::Kind::object ? root.get("panel") : &root;
    if (panel == nullptr) return true;  // no "panel": keep the default part
    if (panel->kind != json::Value::Kind::object) {
        error = "显示屏 JSON：panel 必须是对象";
        return false;
    }
    const auto number = [panel](const char* key, double& out) {
        if (const json::Value* v = panel->get(key)) {
            if (v->kind != json::Value::Kind::number) return false;
            out = v->number;
            return true;
        }
        return true;
    };
    const auto integer = [panel](const char* key, int& out) {
        if (const json::Value* v = panel->get(key)) {
            if (v->kind != json::Value::Kind::number || v->number < 1) return false;
            out = static_cast<int>(v->number);
            return true;
        }
        return true;
    };
    if (const json::Value* name = panel->get("name")) spec.name = name->str();
    bool ok = integer("width", spec.width) && integer("height", spec.height) &&
              integer("bits_per_color", spec.bits_per_color) && integer("dsi_lanes", spec.dsi_lanes);
    double lane = spec.lane_mbps, stat = spec.static_mw, white = spec.full_white_mw, off = spec.off_mw;
    ok = ok && number("lane_mbps", lane) && number("static_mw", stat) && number("full_white_mw", white) &&
         number("off_mw", off);
    if (!ok) {
        error = "显示屏 JSON：width/height/dsi_lanes 为正整数，功耗为数字（" + spec.name + "）";
        return false;
    }
    if (spec.width > 4096 || spec.height > 4096) {
        error = "显示屏 JSON：分辨率过大（" + std::to_string(spec.width) + "×" + std::to_string(spec.height) + "）";
        return false;
    }
    spec.lane_mbps = lane;
    spec.static_mw = stat;
    spec.full_white_mw = white;
    spec.off_mw = off;
    return true;
}

bool load_panel_json(const std::string& path, MicroLedSpec& spec, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_panel_json(buffer.str(), spec, error);
}

}  // namespace agent::glasses
