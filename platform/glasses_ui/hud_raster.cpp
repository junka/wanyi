#include "hud_raster.hpp"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "sim/third_party/stb/stb_truetype.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>

namespace agent::glasses {
namespace {

const char* const kFonts[] = {
    "/System/Library/Fonts/Hiragino Sans GB.ttc",
    "/System/Library/Fonts/STHeiti Medium.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
};
const char* const kFallbacks[] = {
    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
    "/System/Library/Fonts/Apple Symbols.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
};

std::vector<std::uint32_t> utf8_decode(const std::string& s) {
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::uint32_t cp = c;
        std::size_t n = 1;
        if (c >= 0xF0) cp = c & 0x07, n = 4;
        else if (c >= 0xE0) cp = c & 0x0F, n = 3;
        else if (c >= 0xC0) cp = c & 0x1F, n = 2;
        if (i + n > s.size()) break;
        for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}

struct Font {
    std::vector<unsigned char> data;
    stbtt_fontinfo info{};
};

bool open_font(const std::string& path, Font& f) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    f.data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    const int offset = stbtt_GetFontOffsetForIndex(f.data.data(), 0);
    return offset >= 0 && stbtt_InitFont(&f.info, f.data.data(), offset) != 0;
}

struct Glyph {
    std::vector<unsigned char> alpha;
    int w = 0, h = 0, xoff = 0, yoff = 0;
    float advance = 0;
};

void put(Framebuffer& fb, int x, int y, Rgb c, int a = 255) {
    if (x < 0 || y < 0 || x >= fb.width || y >= fb.height || a <= 0) return;
    std::uint8_t* p = &fb.rgb[(static_cast<std::size_t>(y) * fb.width + x) * 3];
    if (a >= 255) {
        p[0] = c.r, p[1] = c.g, p[2] = c.b;
        return;
    }
    p[0] = static_cast<std::uint8_t>((c.r * a + p[0] * (255 - a)) / 255);
    p[1] = static_cast<std::uint8_t>((c.g * a + p[1] * (255 - a)) / 255);
    p[2] = static_cast<std::uint8_t>((c.b * a + p[2] * (255 - a)) / 255);
}

void fill_rect(Framebuffer& fb, int x, int y, int w, int h, Rgb c) {
    const int x0 = std::max(0, x), y0 = std::max(0, y);
    const int x1 = std::min(fb.width, x + w), y1 = std::min(fb.height, y + h);
    for (int yy = y0; yy < y1; ++yy) {
        for (int xx = x0; xx < x1; ++xx) put(fb, xx, yy, c);
    }
}

// Any simple polygon (even-odd), filled scanline by scanline at pixel centers.
void fill_poly(Framebuffer& fb, const std::vector<std::array<float, 2>>& pts, Rgb c) {
    if (pts.size() < 3) return;
    float ymin = pts[0][1], ymax = pts[0][1];
    for (const auto& p : pts) ymin = std::min(ymin, p[1]), ymax = std::max(ymax, p[1]);
    std::vector<float> xs;
    for (int y = std::max(0, static_cast<int>(std::floor(ymin))); y <= std::min(fb.height - 1, static_cast<int>(std::ceil(ymax)));
         ++y) {
        const float sy = static_cast<float>(y) + 0.5f;
        xs.clear();
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const auto& a = pts[i];
            const auto& b = pts[(i + 1) % pts.size()];
            if ((a[1] <= sy && b[1] > sy) || (b[1] <= sy && a[1] > sy)) {
                xs.push_back(a[0] + (sy - a[1]) / (b[1] - a[1]) * (b[0] - a[0]));
            }
        }
        std::sort(xs.begin(), xs.end());
        for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
            for (int x = std::max(0, static_cast<int>(std::lround(xs[k])));
                 x < std::min(fb.width, static_cast<int>(std::lround(xs[k + 1]))); ++x) {
                put(fb, x, y, c);
            }
        }
    }
}

// Anti-aliased disc / annulus / arc by pixel distance from the center.
// a0, a1: degrees clockwise from 12 o'clock (a1 - a0 >= 360: the whole ring).
void ring_arc(Framebuffer& fb, float cx, float cy, float r_out, float r_in, float a0, float a1, Rgb c) {
    const bool whole = a1 - a0 >= 359.9f;
    const int x0 = static_cast<int>(std::floor(cx - r_out - 1)), x1 = static_cast<int>(std::ceil(cx + r_out + 1));
    const int y0 = static_cast<int>(std::floor(cy - r_out - 1)), y1 = static_cast<int>(std::ceil(cy + r_out + 1));
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - cx, dy = static_cast<float>(y) + 0.5f - cy;
            const float d = std::sqrt(dx * dx + dy * dy);
            float cover = std::clamp(r_out + 0.5f - d, 0.0f, 1.0f);
            if (r_in > 0) cover = std::min(cover, std::clamp(d - r_in + 0.5f, 0.0f, 1.0f));
            if (cover <= 0) continue;
            if (!whole) {
                float ang = std::atan2(dx, -dy) * 57.29578f;  // 0 at the top, clockwise
                if (ang < 0) ang += 360.0f;
                float s0 = std::fmod(a0, 360.0f);
                if (s0 < 0) s0 += 360.0f;
                float rel = ang - s0;
                if (rel < 0) rel += 360.0f;
                if (rel > a1 - a0) continue;
            }
            put(fb, x, y, c, static_cast<int>(cover * 255));
        }
    }
}

void disc(Framebuffer& fb, float cx, float cy, float r, Rgb c) { ring_arc(fb, cx, cy, r, 0, 0, 360, c); }

void fill_round(Framebuffer& fb, int x, int y, int w, int h, int r, Rgb c) {
    r = std::min({r, w / 2, h / 2});
    if (r <= 0) {
        fill_rect(fb, x, y, w, h, c);
        return;
    }
    fill_rect(fb, x + r, y, w - 2 * r, h, c);
    fill_rect(fb, x, y + r, r, h - 2 * r, c);
    fill_rect(fb, x + w - r, y + r, r, h - 2 * r, c);
    const float fr = static_cast<float>(r);
    ring_arc(fb, x + fr, y + fr, fr, 0, 270, 360, c);
    ring_arc(fb, x + w - fr, y + fr, fr, 0, 0, 90, c);
    ring_arc(fb, x + w - fr, y + h - fr, fr, 0, 90, 180, c);
    ring_arc(fb, x + fr, y + h - fr, fr, 0, 180, 270, c);
}

void stroke_round(Framebuffer& fb, int x, int y, int w, int h, int r, int t, Rgb c) {
    r = std::min({r, w / 2, h / 2});
    t = std::max(1, t);
    fill_rect(fb, x + r, y, w - 2 * r, t, c);
    fill_rect(fb, x + r, y + h - t, w - 2 * r, t, c);
    fill_rect(fb, x, y + r, t, h - 2 * r, c);
    fill_rect(fb, x + w - t, y + r, t, h - 2 * r, c);
    if (r > 0) {
        const float fr = static_cast<float>(r), in = std::max(0.0f, fr - static_cast<float>(t));
        ring_arc(fb, x + fr, y + fr, fr, in, 270, 360, c);
        ring_arc(fb, x + w - fr, y + fr, fr, in, 0, 90, c);
        ring_arc(fb, x + w - fr, y + h - fr, fr, in, 90, 180, c);
        ring_arc(fb, x + fr, y + h - fr, fr, in, 180, 270, c);
    }
}

void thick_line(Framebuffer& fb, float x0, float y0, float x1, float y1, float width, Rgb c) {
    const float dx = x1 - x0, dy = y1 - y0, len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.01f) return;
    const float nx = -dy / len * width / 2, ny = dx / len * width / 2;
    fill_poly(fb, {{x0 + nx, y0 + ny}, {x1 + nx, y1 + ny}, {x1 - nx, y1 - ny}, {x0 - nx, y0 - ny}}, c);
    disc(fb, x0, y0, width / 2, c);  // round caps and joints
    disc(fb, x1, y1, width / 2, c);
}

void arrow(Framebuffer& fb, const Widget& w, int ox, int oy) {
    const float x = static_cast<float>(ox + w.x), y = static_cast<float>(oy + w.y), s = static_cast<float>(w.w);
    const float lw = std::max(4.0f, s * 0.11f);
    std::vector<std::array<float, 2>> p;
    switch (static_cast<Turn>(w.value)) {
        case Turn::left: p = {{0.62f, 0.95f}, {0.62f, 0.45f}, {0.18f, 0.45f}}; break;
        case Turn::right: p = {{0.38f, 0.95f}, {0.38f, 0.45f}, {0.82f, 0.45f}}; break;
        case Turn::slight_left: p = {{0.6f, 0.95f}, {0.6f, 0.55f}, {0.25f, 0.2f}}; break;
        case Turn::slight_right: p = {{0.4f, 0.95f}, {0.4f, 0.55f}, {0.75f, 0.2f}}; break;
        case Turn::u_turn: p = {{0.68f, 0.95f}, {0.68f, 0.35f}, {0.5f, 0.2f}, {0.32f, 0.35f}, {0.32f, 0.72f}}; break;
        case Turn::arrive:
            thick_line(fb, x + s * 0.25f, y + s * 0.52f, x + s * 0.43f, y + s * 0.7f, lw, w.color);
            thick_line(fb, x + s * 0.43f, y + s * 0.7f, x + s * 0.78f, y + s * 0.3f, lw, w.color);
            return;
        default: p = {{0.5f, 0.95f}, {0.5f, 0.12f}}; break;
    }
    for (auto& q : p) q = {x + q[0] * s, y + q[1] * s};
    const std::size_t n = p.size();
    const float ang = std::atan2(p[n - 1][1] - p[n - 2][1], p[n - 1][0] - p[n - 2][0]);
    const float head = lw * 2.2f;
    const float ex = p[n - 1][0] - std::cos(ang) * head * 0.8f, ey = p[n - 1][1] - std::sin(ang) * head * 0.8f;
    for (std::size_t i = 0; i + 1 < n; ++i) {
        const bool last = i + 2 == n;
        thick_line(fb, p[i][0], p[i][1], last ? ex : p[i + 1][0], last ? ey : p[i + 1][1], lw, w.color);
    }
    const float px = std::cos(ang + 1.5708f) * head, py = std::sin(ang + 1.5708f) * head;
    fill_poly(fb, {{p[n - 1][0], p[n - 1][1]}, {ex + px, ey + py}, {ex - px, ey - py}}, w.color);
}

// --- icons: each from a few shapes in a unit box ---------------------------------

struct Pen {
    Framebuffer& fb;
    float x, y, s;  // box origin and size
    Rgb c;
    float X(float u) const { return x + u * s; }
    float Y(float v) const { return y + v * s; }
    void line(float u0, float v0, float u1, float v1, float w) const { thick_line(fb, X(u0), Y(v0), X(u1), Y(v1), w * s, c); }
    void poly(std::initializer_list<std::array<float, 2>> pts, Rgb col) const {
        std::vector<std::array<float, 2>> p;
        for (const auto& q : pts) p.push_back({X(q[0]), Y(q[1])});
        fill_poly(fb, p, col);
    }
    void poly(std::initializer_list<std::array<float, 2>> pts) const { poly(pts, c); }
    void dot(float u, float v, float r, Rgb col) const { disc(fb, X(u), Y(v), r * s, col); }
    void dot(float u, float v, float r) const { dot(u, v, r, c); }
    void ring(float u, float v, float r, float w, float a0 = 0, float a1 = 360) const {
        ring_arc(fb, X(u), Y(v), r * s, (r - w) * s, a0, a1, c);
    }
    void rect(float u, float v, float w, float h, float r, Rgb col) const {
        fill_round(fb, static_cast<int>(X(u)), static_cast<int>(Y(v)), static_cast<int>(w * s), static_cast<int>(h * s),
                   static_cast<int>(r * s), col);
    }
    void rect(float u, float v, float w, float h, float r) const { rect(u, v, w, h, r, c); }
    void frame(float u, float v, float w, float h, float r, float t) const {
        stroke_round(fb, static_cast<int>(X(u)), static_cast<int>(Y(v)), static_cast<int>(w * s), static_cast<int>(h * s),
                     static_cast<int>(r * s), std::max(1, static_cast<int>(t * s)), c);
    }
};

void draw_icon(Framebuffer& fb, const Widget& w, int ox, int oy) {
    const float size = static_cast<float>(std::min(w.w, w.h));
    const Pen p{fb, static_cast<float>(ox + w.x) + (w.w - size) / 2, static_cast<float>(oy + w.y) + (w.h - size) / 2,
                size, w.color};
    const Rgb hole{0, 0, 0};  // cut-outs are black: transparent on the waveguide
    const float t = 0.09f;    // stroke
    switch (static_cast<Icon>(w.value)) {
        case Icon::phone:  // a handset on its side: ear piece top left, mouth piece bottom right
            p.ring(0.8f, 0.2f, 0.62f, 0.2f, 180, 270);
            p.poly({{0.06f, 0.2f}, {0.3f, 0.06f}, {0.42f, 0.28f}, {0.2f, 0.42f}});
            p.poly({{0.58f, 0.8f}, {0.8f, 0.58f}, {0.94f, 0.8f}, {0.8f, 0.94f}});
            break;
        case Icon::message:
            p.rect(0.08f, 0.14f, 0.84f, 0.56f, 0.14f);
            p.poly({{0.24f, 0.66f}, {0.46f, 0.66f}, {0.2f, 0.9f}});
            for (float u : {0.32f, 0.5f, 0.68f}) p.dot(u, 0.42f, 0.055f, hole);
            break;
        case Icon::mail:
            p.frame(0.08f, 0.2f, 0.84f, 0.6f, 0.06f, t);
            p.line(0.12f, 0.26f, 0.5f, 0.56f, t);
            p.line(0.88f, 0.26f, 0.5f, 0.56f, t);
            break;
        case Icon::bell:
            p.ring(0.5f, 0.46f, 0.3f, 0.3f, 270, 450);  // dome
            p.rect(0.2f, 0.44f, 0.6f, 0.26f, 0.0f);
            p.rect(0.1f, 0.68f, 0.8f, 0.08f, 0.04f);
            p.dot(0.5f, 0.86f, 0.08f);
            p.dot(0.5f, 0.13f, 0.05f);
            break;
        case Icon::battery: {
            p.frame(0.04f, 0.3f, 0.82f, 0.4f, 0.06f, 0.07f);
            p.rect(0.88f, 0.42f, 0.08f, 0.16f, 0.02f);
            const float level = std::clamp(w.aux / 100.0f, 0.0f, 1.0f);
            const Rgb fill = w.aux <= 20 ? Rgb{255, 107, 107} : w.color;
            if (level > 0) p.rect(0.12f, 0.38f, 0.66f * level, 0.24f, 0.03f, fill);
            break;
        }
        case Icon::bluetooth:
            p.line(0.3f, 0.3f, 0.7f, 0.68f, t);
            p.line(0.7f, 0.68f, 0.5f, 0.86f, t);
            p.line(0.5f, 0.86f, 0.5f, 0.14f, t);
            p.line(0.5f, 0.14f, 0.7f, 0.32f, t);
            p.line(0.7f, 0.32f, 0.3f, 0.7f, t);
            break;
        case Icon::wifi:
            for (float r : {0.66f, 0.46f, 0.26f}) p.ring(0.5f, 0.84f, r, 0.1f, 315, 405);
            p.dot(0.5f, 0.8f, 0.07f);
            break;
        case Icon::signal: {
            const int bars = w.aux == 0 ? 4 : std::clamp((w.aux + 24) / 25, 0, 4);
            for (int i = 0; i < 4; ++i) {
                const float h = 0.2f + 0.2f * i;
                const Rgb col = i < bars ? w.color : Rgb{60, 66, 78};
                p.rect(0.1f + 0.22f * i, 0.88f - h, 0.14f, h, 0.02f, col);
            }
            break;
        }
        case Icon::location:
            p.dot(0.5f, 0.38f, 0.3f);
            p.poly({{0.25f, 0.5f}, {0.75f, 0.5f}, {0.5f, 0.94f}});
            p.dot(0.5f, 0.38f, 0.11f, hole);
            break;
        case Icon::clock:
            p.ring(0.5f, 0.5f, 0.42f, t);
            p.line(0.5f, 0.5f, 0.5f, 0.24f, t);
            p.line(0.5f, 0.5f, 0.7f, 0.6f, t);
            break;
        case Icon::mic:
            p.rect(0.36f, 0.08f, 0.28f, 0.5f, 0.14f);
            p.ring(0.5f, 0.42f, 0.28f, t, 90, 270);
            p.line(0.5f, 0.7f, 0.5f, 0.86f, t);
            p.line(0.32f, 0.88f, 0.68f, 0.88f, t);
            break;
        case Icon::camera:
            p.rect(0.08f, 0.28f, 0.84f, 0.56f, 0.1f);
            p.rect(0.3f, 0.18f, 0.24f, 0.14f, 0.04f);
            p.dot(0.5f, 0.56f, 0.18f, hole);
            p.dot(0.5f, 0.56f, 0.1f);
            break;
        case Icon::check:
            p.line(0.18f, 0.52f, 0.4f, 0.74f, 0.12f);
            p.line(0.4f, 0.74f, 0.84f, 0.28f, 0.12f);
            break;
        case Icon::cross:
            p.line(0.22f, 0.22f, 0.78f, 0.78f, 0.12f);
            p.line(0.78f, 0.22f, 0.22f, 0.78f, 0.12f);
            break;
        case Icon::warning:
            p.poly({{0.5f, 0.08f}, {0.95f, 0.88f}, {0.05f, 0.88f}});
            p.rect(0.45f, 0.34f, 0.1f, 0.3f, 0.04f, hole);
            p.dot(0.5f, 0.75f, 0.06f, hole);
            break;
        case Icon::heart:
            p.dot(0.32f, 0.36f, 0.22f);
            p.dot(0.68f, 0.36f, 0.22f);
            p.poly({{0.11f, 0.44f}, {0.89f, 0.44f}, {0.5f, 0.88f}});
            break;
        case Icon::music:
            p.dot(0.32f, 0.74f, 0.14f);
            p.line(0.44f, 0.72f, 0.44f, 0.14f, t);
            p.line(0.44f, 0.14f, 0.78f, 0.26f, 0.12f);
            break;
        case Icon::calendar:
            p.frame(0.08f, 0.18f, 0.84f, 0.72f, 0.08f, 0.07f);
            p.rect(0.08f, 0.18f, 0.84f, 0.18f, 0.06f);
            p.line(0.3f, 0.08f, 0.3f, 0.24f, t);
            p.line(0.7f, 0.08f, 0.7f, 0.24f, t);
            for (float u : {0.3f, 0.5f, 0.7f}) p.dot(u, 0.62f, 0.05f);
            break;
        case Icon::person:
            p.dot(0.5f, 0.3f, 0.18f);
            p.ring(0.5f, 0.96f, 0.4f, 0.4f, 270, 450);
            break;
        case Icon::glasses:
            p.ring(0.27f, 0.56f, 0.2f, t);
            p.ring(0.73f, 0.56f, 0.2f, t);
            p.line(0.45f, 0.5f, 0.55f, 0.5f, t);
            p.line(0.08f, 0.5f, 0.02f, 0.3f, t);
            p.line(0.92f, 0.5f, 0.98f, 0.3f, t);
            break;
        case Icon::navigation:
            p.poly({{0.5f, 0.06f}, {0.88f, 0.92f}, {0.5f, 0.72f}, {0.12f, 0.92f}});
            break;
        case Icon::qr:
            for (const auto& q : {std::array<float, 2>{0.08f, 0.08f}, {0.6f, 0.08f}, {0.08f, 0.6f}}) {
                p.frame(q[0], q[1], 0.32f, 0.32f, 0.04f, 0.07f);
                p.rect(q[0] + 0.1f, q[1] + 0.1f, 0.12f, 0.12f, 0.0f);
            }
            for (const auto& q : {std::array<float, 2>{0.62f, 0.62f}, {0.8f, 0.62f}, {0.62f, 0.8f}, {0.8f, 0.8f}, {0.71f, 0.71f}})
                p.rect(q[0], q[1], 0.1f, 0.1f, 0.0f);
            break;
        case Icon::yuan:
            p.ring(0.5f, 0.5f, 0.44f, 0.08f);
            p.line(0.34f, 0.26f, 0.5f, 0.5f, 0.07f);
            p.line(0.66f, 0.26f, 0.5f, 0.5f, 0.07f);
            p.line(0.5f, 0.5f, 0.5f, 0.78f, 0.07f);
            p.line(0.36f, 0.54f, 0.64f, 0.54f, 0.06f);
            p.line(0.36f, 0.66f, 0.64f, 0.66f, 0.06f);
            break;
        case Icon::home:
            p.poly({{0.5f, 0.1f}, {0.92f, 0.48f}, {0.08f, 0.48f}});
            p.rect(0.2f, 0.46f, 0.6f, 0.44f, 0.02f);
            p.rect(0.42f, 0.62f, 0.16f, 0.28f, 0.02f, hole);
            break;
        case Icon::count:
            break;
    }
}

}  // namespace

struct StbRasterizer::Impl {
    std::vector<std::unique_ptr<Font>> fonts;  // [0] CJK, then fallbacks
    std::map<std::uint64_t, Glyph> cache;

    // The font that has this codepoint, and its glyph index.
    const Font* font_for(std::uint32_t cp, int& glyph) const {
        for (const auto& f : fonts) {
            glyph = stbtt_FindGlyphIndex(&f->info, static_cast<int>(cp));
            if (glyph != 0) return f.get();
        }
        glyph = 0;
        return fonts.empty() ? nullptr : fonts.front().get();
    }

    const Glyph& glyph(std::uint32_t cp, int size) {
        const std::uint64_t key = (static_cast<std::uint64_t>(cp) << 8) | static_cast<std::uint64_t>(size & 0xFF);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
        if (cache.size() > 4000) cache.clear();
        Glyph g;
        int index = 0;
        if (const Font* f = font_for(cp, index)) {
            const float scale = stbtt_ScaleForMappingEmToPixels(&f->info, static_cast<float>(size));
            int adv = 0, lsb = 0;
            stbtt_GetGlyphHMetrics(&f->info, index, &adv, &lsb);
            g.advance = static_cast<float>(adv) * scale;
            unsigned char* bmp = stbtt_GetGlyphBitmap(&f->info, scale, scale, index, &g.w, &g.h, &g.xoff, &g.yoff);
            if (bmp != nullptr) {
                g.alpha.assign(bmp, bmp + static_cast<std::size_t>(g.w) * g.h);
                stbtt_FreeBitmap(bmp, nullptr);
            }
        }
        return cache.emplace(key, std::move(g)).first->second;
    }

    float width(const std::vector<std::uint32_t>& cps, int size) {
        float w = 0;
        for (std::uint32_t cp : cps) w += glyph(cp, size).advance;
        return w;
    }

    // One line of codepoints from x at baseline y.
    void draw_line(Framebuffer& fb, const std::vector<std::uint32_t>& cps, float x, int base, const Widget& w) {
        for (std::uint32_t cp : cps) {
            const Glyph& g = glyph(cp, w.size);
            const int gx = static_cast<int>(std::lround(x)) + g.xoff, gy = base + g.yoff;
            for (int yy = 0; yy < g.h; ++yy) {
                for (int xx = 0; xx < g.w; ++xx) {
                    const int a = g.alpha[static_cast<std::size_t>(yy) * g.w + xx];
                    put(fb, gx + xx, gy + yy, w.color, a);
                    if (w.bold) put(fb, gx + xx + 1, gy + yy, w.color, a);  // faux bold
                }
            }
            x += g.advance;
        }
    }

    // Cut to fit max width, ending with an ellipsis.
    void ellipsize(std::vector<std::uint32_t>& cps, int size, int max_w) {
        if (max_w <= 0 || width(cps, size) <= max_w) return;
        const float dots = glyph(0x2026, size).advance;
        while (!cps.empty() && width(cps, size) + dots > max_w) cps.pop_back();
        cps.push_back(0x2026);
    }

    void text(Framebuffer& fb, const Widget& w, int ox, int oy) {
        if (fonts.empty() || w.text.empty()) return;
        const std::vector<std::uint32_t> all = utf8_decode(w.text);
        const int size = w.size;
        // Lines: break at newlines and wherever the next character would pass w
        // (per character: right for CJK, good enough for short Latin words).
        std::vector<std::vector<std::uint32_t>> lines(1);
        float x = 0;
        for (std::uint32_t cp : all) {
            if (cp == '\n') {
                lines.emplace_back();
                x = 0;
                continue;
            }
            const float adv = glyph(cp, size).advance;
            if (w.max_lines > 1 && w.w > 0 && x + adv > w.w && !lines.back().empty()) {
                lines.emplace_back();
                x = 0;
            }
            lines.back().push_back(cp);
            x += adv;
        }
        const std::size_t max_lines = std::max<std::size_t>(1, w.max_lines);
        if (lines.size() > max_lines) {
            lines.resize(max_lines);
            lines.back().push_back(0x2026);  // more text than room
        }
        const int line_h = static_cast<int>(std::lround(size * 1.32));
        for (std::size_t k = 0; k < lines.size(); ++k) {
            std::vector<std::uint32_t>& cps = lines[k];
            ellipsize(cps, size, w.w);
            const float tw = width(cps, size);
            float lx = static_cast<float>(ox + w.x);
            if (w.align == 1) lx += (w.w - tw) / 2;
            if (w.align == 2) lx += w.w - tw;
            draw_line(fb, cps, lx, oy + w.y + static_cast<int>(k) * line_h, w);
        }
    }

    // A pill with its text centered.
    void badge(Framebuffer& fb, const Widget& w, int ox, int oy) {
        fill_round(fb, ox + w.x, oy + w.y, w.w, w.h, w.h / 2, w.color);
        Widget t = w;
        t.type = WidgetType::text;
        t.color = w.aux_color;
        t.align = 1;
        t.max_lines = 1;
        t.y = static_cast<std::int16_t>(w.y + (w.h + w.size * 0.72) / 2);
        text(fb, t, ox, oy);
    }
};

StbRasterizer::StbRasterizer() : impl_(std::make_unique<Impl>()) {}
StbRasterizer::~StbRasterizer() = default;

bool StbRasterizer::load_fonts(const std::string& font, std::string& error) {
    impl_->fonts.clear();
    impl_->cache.clear();
    std::vector<std::string> candidates;
    if (!font.empty()) candidates.push_back(font);
    candidates.insert(candidates.end(), std::begin(kFonts), std::end(kFonts));
    for (const std::string& path : candidates) {
        auto f = std::make_unique<Font>();
        if (open_font(path, *f)) {
            impl_->fonts.push_back(std::move(f));
            break;
        }
    }
    if (impl_->fonts.empty()) {
        error = "没有找到中文字体，显示屏只画图形";
        return false;
    }
    for (const char* path : kFallbacks) {
        auto f = std::make_unique<Font>();
        if (open_font(path, *f)) impl_->fonts.push_back(std::move(f));
    }
    return true;
}

bool StbRasterizer::has_font() const { return !impl_->fonts.empty(); }

void StbRasterizer::render(const std::vector<Widget>& widgets, Framebuffer& fb, int ox, int oy) {
    fb.clear();
    for (const Widget& w : widgets) {
        const int x = ox + w.x, y = oy + w.y;
        switch (w.type) {
            case WidgetType::rect: fill_round(fb, x, y, w.w, w.h, w.radius, w.color); break;
            case WidgetType::frame: stroke_round(fb, x, y, w.w, w.h, w.radius, w.stroke, w.color); break;
            case WidgetType::bar: {
                const int h = std::max<int>(2, w.h);
                const int r = w.radius;
                fill_round(fb, x, y, w.w, h, r, Rgb{38, 42, 51});
                if (w.value > 0) fill_round(fb, x, y, std::max(h, w.w * w.value / 100), h, r, w.color);
                break;
            }
            case WidgetType::arrow: arrow(fb, w, ox, oy); break;
            case WidgetType::circle: {
                const float r = std::min(w.w, w.h) / 2.0f;
                disc(fb, x + w.w / 2.0f, y + w.h / 2.0f, r, w.color);
                break;
            }
            case WidgetType::ring: {
                const float r = std::min(w.w, w.h) / 2.0f, t = std::max<float>(1, w.stroke);
                const float cx = x + w.w / 2.0f, cy = y + w.h / 2.0f;
                if (w.value < 100) {
                    const Rgb track = w.aux_color.r | w.aux_color.g | w.aux_color.b ? w.aux_color : Rgb{38, 42, 51};
                    ring_arc(fb, cx, cy, r, r - t, 0, 360, track);
                    if (w.value > 0) ring_arc(fb, cx, cy, r, r - t, 0, w.value * 3.6f, w.color);
                } else {
                    ring_arc(fb, cx, cy, r, r - t, 0, 360, w.color);
                }
                break;
            }
            case WidgetType::line:
                for (std::size_t k = 0; k + 3 < w.points.size(); k += 2) {
                    thick_line(fb, static_cast<float>(x + w.points[k]), static_cast<float>(y + w.points[k + 1]),
                               static_cast<float>(x + w.points[k + 2]), static_cast<float>(y + w.points[k + 3]),
                               std::max<float>(1, w.stroke), w.color);
                }
                break;
            case WidgetType::icon: draw_icon(fb, w, ox, oy); break;
            case WidgetType::badge: impl_->badge(fb, w, ox, oy); break;
            case WidgetType::sparkline: {
                const std::size_t n = w.points.size();
                if (n < 2) break;
                const auto px = [&](std::size_t i) { return x + static_cast<float>(i) * (w.w - 1) / (n - 1); };
                const auto py = [&](std::size_t i) {
                    return y + w.h - 1 - std::clamp<int>(w.points[i], 0, 1000) * (w.h - 1) / 1000.0f;
                };
                for (std::size_t i = 0; i + 1 < n; ++i) {
                    thick_line(fb, px(i), py(i), px(i + 1), py(i + 1), std::max<float>(1, w.stroke), w.color);
                }
                disc(fb, px(n - 1), py(n - 1), std::max<float>(3, w.stroke * 1.6f), w.color);
                break;
            }
            case WidgetType::image: {
                if (!w.pixels || w.pw <= 0 || w.ph <= 0) break;
                const std::vector<std::uint8_t>& px = *w.pixels;
                // The optional alpha plane (one byte per pixel, same size as
                // the RGB buffer); absent means fully opaque. A transparent
                // pixel writes nothing -- the emissive panel keeps its black
                // there, so on the waveguide the world stays visible.
                const std::vector<std::uint8_t>* a = w.alpha ? w.alpha.get() : nullptr;
                if (a != nullptr && a->size() < static_cast<std::size_t>(w.pw) * w.ph) a = nullptr;
                for (int yy = 0; yy < w.h; ++yy) {
                    const int sy = yy * w.ph / std::max<int>(1, w.h);
                    for (int xx = 0; xx < w.w; ++xx) {
                        const int sx = xx * w.pw / std::max<int>(1, w.w);
                        const std::size_t at = (static_cast<std::size_t>(sy) * w.pw + sx) * 3;
                        if (at + 2 >= px.size()) continue;
                        const int alpha = a != nullptr ? (*a)[static_cast<std::size_t>(sy) * w.pw + sx] : 255;
                        if (alpha <= 0) continue;
                        put(fb, x + xx, y + yy, Rgb{px[at], px[at + 1], px[at + 2]}, alpha);
                    }
                }
                break;
            }
            case WidgetType::text: impl_->text(fb, w, ox, oy); break;
        }
    }
}

// The host renderer, behind the interface (hud_raster.hpp). A port that wants a
// different renderer (LVGL on an MCU) returns its own IRasterizer here instead.
std::unique_ptr<IRasterizer> make_rasterizer() { return std::make_unique<StbRasterizer>(); }

}  // namespace agent::glasses
