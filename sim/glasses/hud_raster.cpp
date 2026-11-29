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
#include "../third_party/stb/stb_truetype.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>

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

// A convex polygon, filled scanline by scanline (pixel centers).
void fill_convex(Framebuffer& fb, const std::vector<std::array<float, 2>>& pts, Rgb c) {
    if (pts.size() < 3) return;
    float ymin = pts[0][1], ymax = pts[0][1];
    for (const auto& p : pts) ymin = std::min(ymin, p[1]), ymax = std::max(ymax, p[1]);
    for (int y = std::max(0, static_cast<int>(std::floor(ymin))); y <= std::min(fb.height - 1, static_cast<int>(std::ceil(ymax)));
         ++y) {
        const float sy = static_cast<float>(y) + 0.5f;
        float xl = 1e9f, xr = -1e9f;
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const auto& a = pts[i];
            const auto& b = pts[(i + 1) % pts.size()];
            if ((a[1] <= sy && b[1] > sy) || (b[1] <= sy && a[1] > sy)) {
                const float x = a[0] + (sy - a[1]) / (b[1] - a[1]) * (b[0] - a[0]);
                xl = std::min(xl, x), xr = std::max(xr, x);
            }
        }
        for (int x = std::max(0, static_cast<int>(std::lround(xl))); x < std::min(fb.width, static_cast<int>(std::lround(xr)));
             ++x) {
            put(fb, x, y, c);
        }
    }
}

void thick_line(Framebuffer& fb, float x0, float y0, float x1, float y1, float width, Rgb c) {
    const float dx = x1 - x0, dy = y1 - y0, len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.01f) return;
    const float nx = -dy / len * width / 2, ny = dx / len * width / 2;
    fill_convex(fb, {{x0 + nx, y0 + ny}, {x1 + nx, y1 + ny}, {x1 - nx, y1 - ny}, {x0 - nx, y0 - ny}}, c);
    // Round joints: a small disc at each end.
    for (const auto& e : {std::array<float, 2>{x0, y0}, std::array<float, 2>{x1, y1}}) {
        const int r = static_cast<int>(width / 2);
        for (int yy = -r; yy <= r; ++yy) {
            for (int xx = -r; xx <= r; ++xx) {
                if (xx * xx + yy * yy <= r * r) put(fb, static_cast<int>(e[0]) + xx, static_cast<int>(e[1]) + yy, c);
            }
        }
    }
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
    fill_convex(fb, {{p[n - 1][0], p[n - 1][1]}, {ex + px, ey + py}, {ex - px, ey - py}}, w.color);
}

}  // namespace

struct HudRasterizer::Impl {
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

    void text(Framebuffer& fb, const Widget& w, int ox, int oy) {
        if (fonts.empty() || w.text.empty()) return;
        std::vector<std::uint32_t> cps = utf8_decode(w.text);
        const int size = w.size;
        // Too wide for the widget: cut and end with an ellipsis.
        if (w.w > 0 && width(cps, size) > w.w) {
            const float dots = glyph(0x2026, size).advance;
            while (!cps.empty() && width(cps, size) + dots > w.w) cps.pop_back();
            cps.push_back(0x2026);
        }
        const float tw = width(cps, size);
        float x = static_cast<float>(ox + w.x);
        if (w.align == 1) x += (w.w - tw) / 2;
        if (w.align == 2) x += w.w - tw;
        const int base = oy + w.y;
        for (std::uint32_t cp : cps) {
            const Glyph& g = glyph(cp, size);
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
};

HudRasterizer::HudRasterizer() : impl_(std::make_unique<Impl>()) {}
HudRasterizer::~HudRasterizer() = default;

bool HudRasterizer::load_fonts(const std::string& font, std::string& error) {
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

bool HudRasterizer::has_font() const { return !impl_->fonts.empty(); }

void HudRasterizer::render(const std::vector<Widget>& widgets, Framebuffer& fb, int ox, int oy) {
    fb.clear();
    for (const Widget& w : widgets) {
        switch (w.type) {
            case WidgetType::rect: fill_rect(fb, ox + w.x, oy + w.y, w.w, w.h, w.color); break;
            case WidgetType::frame:
                fill_rect(fb, ox + w.x, oy + w.y, w.w, 2, w.color);
                fill_rect(fb, ox + w.x, oy + w.y + w.h - 2, w.w, 2, w.color);
                fill_rect(fb, ox + w.x, oy + w.y, 2, w.h, w.color);
                fill_rect(fb, ox + w.x + w.w - 2, oy + w.y, 2, w.h, w.color);
                break;
            case WidgetType::bar: {
                const int h = std::max<int>(2, w.h);
                fill_rect(fb, ox + w.x, oy + w.y, w.w, h, Rgb{38, 42, 51});
                fill_rect(fb, ox + w.x, oy + w.y, w.w * w.value / 100, h, w.color);
                break;
            }
            case WidgetType::arrow: arrow(fb, w, ox, oy); break;
            case WidgetType::text: impl_->text(fb, w, ox, oy); break;
        }
    }
}

}  // namespace agent::glasses
