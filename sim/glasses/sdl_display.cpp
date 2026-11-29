#include "sdl_display.hpp"

#include "jpeg.hpp"
#include "person_detector.hpp"

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>
#include <deque>
#include <map>

namespace agent::glasses {
namespace {

struct Color {
    std::uint8_t r, g, b, a;
};

constexpr Color kText{230, 232, 236, 255};
constexpr Color kDim{138, 144, 156, 255};
constexpr Color kHud{125, 255, 176, 255};
constexpr Color kHudDim{61, 138, 93, 255};
constexpr Color kOk{76, 217, 123, 255};
constexpr Color kWarn{255, 181, 71, 255};
constexpr Color kAccent{106, 168, 255, 255};
constexpr Color kPanel{23, 26, 33, 255};
constexpr Color kLine{38, 42, 51, 255};
constexpr Color kBg{15, 17, 21, 255};

const char* kFontCandidates[] = {
    "/System/Library/Fonts/Hiragino Sans GB.ttc",
    "/System/Library/Fonts/STHeiti Medium.ttc",
    "/System/Library/Fonts/PingFang.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
};

// Glyphs the CJK font lacks (⚠, ●, …) come from these.
const char* kFallbackFonts[] = {
    "/System/Library/Fonts/Apple Symbols.ttf",
    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
};

const char* soc_label(SocPower power) {
    switch (power) {
        case SocPower::off: return "关机";
        case SocPower::booting: return "启动中";
        case SocPower::active: return "清醒";
        case SocPower::sleeping: return "休眠";
    }
    return "?";
}

}  // namespace

struct SdlDisplay::Impl {
    enum Size { small = 0, normal = 1, large = 2 };
    struct TextTexture {
        SDL_Texture* texture = nullptr;
        float w = 0;
        float h = 0;
    };
    struct Image {
        SDL_Texture* texture = nullptr;
        int w = 0;
        int h = 0;
        FramePtr pending;
        bool thumbnail = false;
    };

    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    TTF_Font* fonts[3] = {nullptr, nullptr, nullptr};
    std::vector<TTF_Font*> fallbacks;
    float density = 1.0f;
    int width = 0;
    int height = 0;
    std::map<std::string, TextTexture> cache;
    Image camera, mcu, soc;
    std::deque<ShownLine> lines;
    std::deque<std::string> log;
    std::string speech;
    SimTime speech_t = 0;
    SimSnapshot status;
    PerceptionResult perception;
    std::string link = "未开启";
    std::string source = "合成画面";
    bool typing = false;
    std::string shot_path;
    std::string input;
    std::chrono::steady_clock::time_point last_draw{};

    // --- Drawing helpers ------------------------------------------------

    void color(Color c) { SDL_SetRenderDrawColor(renderer, c.r, c.g, c.b, c.a); }

    void fill(float x, float y, float w, float h, Color c) {
        color(c);
        const SDL_FRect rect{x, y, w, h};
        SDL_RenderFillRect(renderer, &rect);
    }

    void outline(float x, float y, float w, float h, Color c) {
        color(c);
        const SDL_FRect rect{x, y, w, h};
        SDL_RenderRect(renderer, &rect);
    }

    // A thick segment as two triangles (SDL has no line width).
    void thick_line(float x0, float y0, float x1, float y1, float width, Color c) {
        const float dx = x1 - x0, dy = y1 - y0;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.01f) return;
        const float nx = -dy / len * width / 2, ny = dx / len * width / 2;
        const SDL_FColor fc{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
        const SDL_Vertex v[4] = {{{x0 + nx, y0 + ny}, fc, {0, 0}}, {{x0 - nx, y0 - ny}, fc, {0, 0}},
                                 {{x1 - nx, y1 - ny}, fc, {0, 0}}, {{x1 + nx, y1 + ny}, fc, {0, 0}}};
        const int idx[6] = {0, 1, 2, 0, 2, 3};
        SDL_RenderGeometry(renderer, nullptr, v, 4, idx, 6);
    }

    void triangle(SDL_FPoint a, SDL_FPoint b, SDL_FPoint c, Color col) {
        const SDL_FColor fc{col.r / 255.0f, col.g / 255.0f, col.b / 255.0f, col.a / 255.0f};
        const SDL_Vertex v[3] = {{a, fc, {0, 0}}, {b, fc, {0, 0}}, {c, fc, {0, 0}}};
        SDL_RenderGeometry(renderer, nullptr, v, 3, nullptr, 0);
    }

    void hud_arrow(const Widget& w, float ox, float oy, float k) {
        const Color c{w.color.r, w.color.g, w.color.b, 255};
        const float x = ox + w.x * k, y = oy + w.y * k, size = w.w * k;
        const float lw = std::max(3.0f, size * 0.11f);
        std::vector<std::array<float, 2>> pts;
        switch (static_cast<Turn>(w.value)) {
            case Turn::left: pts = {{0.62f, 0.95f}, {0.62f, 0.45f}, {0.18f, 0.45f}}; break;
            case Turn::right: pts = {{0.38f, 0.95f}, {0.38f, 0.45f}, {0.82f, 0.45f}}; break;
            case Turn::slight_left: pts = {{0.6f, 0.95f}, {0.6f, 0.55f}, {0.25f, 0.2f}}; break;
            case Turn::slight_right: pts = {{0.4f, 0.95f}, {0.4f, 0.55f}, {0.75f, 0.2f}}; break;
            case Turn::u_turn: pts = {{0.68f, 0.95f}, {0.68f, 0.35f}, {0.5f, 0.2f}, {0.32f, 0.35f}, {0.32f, 0.72f}}; break;
            case Turn::arrive:  // a check mark
                thick_line(x + size * 0.25f, y + size * 0.52f, x + size * 0.43f, y + size * 0.7f, lw, c);
                thick_line(x + size * 0.43f, y + size * 0.7f, x + size * 0.78f, y + size * 0.3f, lw, c);
                return;
            default: pts = {{0.5f, 0.95f}, {0.5f, 0.12f}}; break;
        }
        for (auto& p : pts) p = {x + p[0] * size, y + p[1] * size};
        const std::size_t n = pts.size();
        const float ang = std::atan2(pts[n - 1][1] - pts[n - 2][1], pts[n - 1][0] - pts[n - 2][0]);
        const float head = lw * 2.2f;
        const float ex = pts[n - 1][0] - std::cos(ang) * head * 0.8f, ey = pts[n - 1][1] - std::sin(ang) * head * 0.8f;
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const bool last = i + 2 == n;
            thick_line(pts[i][0], pts[i][1], last ? ex : pts[i + 1][0], last ? ey : pts[i + 1][1], lw, c);
        }
        const float px = std::cos(ang + 1.5708f) * head, py = std::sin(ang + 1.5708f) * head;
        triangle({pts[n - 1][0], pts[n - 1][1]}, {ex + px, ey + py}, {ex - px, ey - py}, c);
    }

    // The color display (hud_ui.hpp), scaled from 640x400 into w.
    float draw_hud(float x, float y, float w) {
        const float k = w / static_cast<float>(kHudWidth);
        const float h = static_cast<float>(kHudHeight) * k;
        fill(x, y, w, h, Color{0, 0, 0, 255});
        for (const Widget& wd : status.hud) {
            const Color c{wd.color.r, wd.color.g, wd.color.b, 255};
            const float wx = x + wd.x * k, wy = y + wd.y * k, ww = wd.w * k, wh = wd.h * k;
            switch (wd.type) {
                case WidgetType::rect: fill(wx, wy, ww, wh, c); break;
                case WidgetType::frame: outline(wx, wy, ww, wh, c); break;
                case WidgetType::bar:
                    fill(wx, wy, ww, std::max(2.0f, wh), Color{38, 42, 51, 255});
                    fill(wx, wy, ww * wd.value / 100.0f, std::max(2.0f, wh), c);
                    break;
                case WidgetType::arrow: hud_arrow(wd, x, y, k); break;
                case WidgetType::text: {
                    const float px = wd.size * k;
                    const Size size = px < 15 ? small : px < 19 ? normal : large;
                    const TextTexture* t = text_texture(wd.text, size, c, 0);
                    if (t == nullptr) break;
                    float tx = wx;
                    if (wd.align == 1) tx = wx + (ww - t->w) / 2;
                    if (wd.align == 2) tx = wx + ww - t->w;
                    const float top = wy - t->h * 0.8f;  // y is the baseline
                    // Logical coordinates: the render scale applies to the clip too.
                    SDL_Rect clip{static_cast<int>(x), static_cast<int>(y), static_cast<int>(w), static_cast<int>(h)};
                    if (ww > 0 && wd.align == 0) clip.w = static_cast<int>(wx + ww - x);
                    SDL_SetRenderClipRect(renderer, &clip);
                    const SDL_FRect dst{tx, top, t->w, t->h};
                    SDL_RenderTexture(renderer, t->texture, nullptr, &dst);
                    SDL_SetRenderClipRect(renderer, nullptr);
                    break;
                }
            }
        }
        return h;
    }

    // Phone notifications: the ANCS link, counts, the last one.
    float draw_notify(float x, float y) {
        const bool ready = std::strcmp(status.ancs, "ready") == 0;
        std::string line = std::string("蓝牙 ANCS ") + (ready ? "已就绪" : status.ancs) +
                           fmt(" · 通知 %u / 显示 %u · 唤醒 SoC %u 次", status.notices, status.notices_shown,
                               status.bt_wakes);
        if (status.ringing) line += " · 来电提醒中";
        draw_text(line, x, y, small, status.ringing ? kWarn : ready ? kOk : kDim);
        y += 18;
        if (!status.last_notice.empty()) {
            draw_text("最近：" + status.last_notice, x, y, small, kDim);
            y += 18;
        }
        return y + 2;
    }

    // The IMU strip: activity, features, and the last seconds of the
    // accelerometer (three axes and |a|) as a plot.
    float draw_imu(float x, float y, float w) {
        if (!status.imu) return y;
        const MotionState& m = status.motion;
        const MotionFeatures& f = status.motion_features;
        std::string head = std::string("IMU 运动：") + activity_zh(m.activity);
        if (m.confidence > 0) head += fmt(" %u%%", m.confidence);
        if (status.gps_kmh >= 0) head += fmt(" · GPS %.0f km/h", static_cast<double>(status.gps_kmh));
        draw_text(head, x, y, small, m.activity == Activity::unknown ? kDim : kOk);
        y += 18;
        std::string sensors = std::string(status.worn ? "戴着" : "摘下") + " · 环境声 " + ambient_zh(status.ambient);
        const bool heard = status.last_sound.type != SoundType::none;
        const bool fresh = heard && status.t - status.last_sound.t < 5000;
        if (heard) {
            sensors += std::string(" · ") + sound_dir_zh(status.last_sound.dir) + sound_type_zh(status.last_sound.type) +
                       fmt(" %.0f s 前", static_cast<double>(status.t - status.last_sound.t) / 1000.0);
        }
        draw_text(sensors, x, y, small, !status.worn || fresh ? kWarn : kText);
        y += 18;
        draw_text(fmt("头部 %.2f rad/s%s · 静止 %.0f s · 低头 %.0f° · 模糊 %u · 注视 %u",
                      static_cast<double>(status.head.rate), status.head.rate > kBlurGyroRate ? "（模糊）" : "",
                      static_cast<double>(status.head.still_ms) / 1000.0, static_cast<double>(status.head.pitch_deg),
                      status.blurred, status.gazes),
                  x, y, small, kDim);
        y += 18;
        draw_text(fmt("波动 %.2f  振动 %.2f  步频周期性 %.2f%s", static_cast<double>(f.variation),
                      static_cast<double>(f.vibration), static_cast<double>(f.periodicity),
                      f.periodicity > 0.5f ? fmt(" @ %.1f Hz", static_cast<double>(f.cadence_hz)).c_str() : ""),
                  x, y, small, kDim);
        y += 20;
        const float h = 58;
        std::string range;
        fill(x, y, w, h, Color{11, 13, 17, 255});
        const std::vector<ImuSample>& s = status.imu_recent;
        if (s.size() >= 2) {
            float lo = 1e9f, hi = -1e9f;
            std::vector<std::array<float, 4>> v(s.size());
            for (std::size_t i = 0; i < s.size(); ++i) {
                v[i] = {s[i].ax, s[i].ay, s[i].az, std::sqrt(s[i].ax * s[i].ax + s[i].ay * s[i].ay + s[i].az * s[i].az)};
                for (float c : v[i]) { lo = std::min(lo, c); hi = std::max(hi, c); }
            }
            if (hi - lo < 4) { const float mid = (hi + lo) / 2; lo = mid - 2; hi = mid + 2; }
            const auto px = [&](SimTime t) {
                return x + w - static_cast<float>(status.t - t) / static_cast<float>(kImuHistoryMs) * w;
            };
            const auto py = [&](float val) { return y + h - 3 - (val - lo) / (hi - lo) * (h - 6); };
            const Color colors[4] = {Color{255, 107, 107, 255}, kOk, kAccent, kWarn};
            std::vector<SDL_FPoint> pts(s.size());
            // |a| first and doubled, the axes over it (ay and |a| overlap at rest).
            for (int k : {3, 0, 1, 2}) {
                const float dy = k == 3 ? 1.0f : 0.0f;
                for (float off : {0.0f, dy}) {
                    for (std::size_t i = 0; i < s.size(); ++i) {
                        pts[i] = {px(s[i].t), py(v[i][static_cast<std::size_t>(k)]) + off};
                    }
                    color(colors[k]);
                    SDL_RenderLines(renderer, pts.data(), static_cast<int>(pts.size()));
                    if (dy == 0.0f) break;
                }
            }
            range = fmt(" · %.0f…%.0f m/s²", static_cast<double>(lo), static_cast<double>(hi));
        }
        outline(x, y, w, h, kLine);
        y += h + 4;
        draw_text("ax 红  ay 绿  az 蓝  |a| 橙 · 最近 4 s" + range, x, y, small, kDim);
        return y + 22;
    }

    const TextTexture* text_texture(const std::string& text, Size size, Color c, int wrap) {
        if (text.empty()) {
            return nullptr;
        }
        char key_prefix[48];
        std::snprintf(key_prefix, sizeof(key_prefix), "%d|%02x%02x%02x%02x|%d|", size, c.r, c.g, c.b,
                      c.a, wrap);
        const std::string key = key_prefix + text;
        auto it = cache.find(key);
        if (it != cache.end()) {
            return &it->second;
        }
        if (cache.size() > 400) {
            for (auto& entry : cache) SDL_DestroyTexture(entry.second.texture);
            cache.clear();
        }
        const SDL_Color fg{c.r, c.g, c.b, c.a};
        SDL_Surface* surface =
            wrap > 0 ? TTF_RenderText_Blended_Wrapped(fonts[size], text.c_str(), 0, fg,
                                                      static_cast<int>(static_cast<float>(wrap) * density))
                     : TTF_RenderText_Blended(fonts[size], text.c_str(), 0, fg);
        if (surface == nullptr) {
            return nullptr;
        }
        TextTexture t;
        t.texture = SDL_CreateTextureFromSurface(renderer, surface);
        t.w = static_cast<float>(surface->w) / density;
        t.h = static_cast<float>(surface->h) / density;
        SDL_DestroySurface(surface);
        if (t.texture == nullptr) {
            return nullptr;
        }
        return &cache.emplace(key, t).first->second;
    }

    // Draws text at (x, y); returns its height. alpha scales the color.
    float draw_text(const std::string& text, float x, float y, Size size, Color c, int wrap = 0,
                    float alpha = 1.0f) {
        const TextTexture* t = text_texture(text, size, c, wrap);
        if (t == nullptr) {
            return 0;
        }
        SDL_SetTextureAlphaModFloat(t->texture, alpha);
        const SDL_FRect dst{x, y, t->w, t->h};
        SDL_RenderTexture(renderer, t->texture, nullptr, &dst);
        return t->h;
    }

    float text_width(const std::string& text, Size size) {
        const TextTexture* t = text_texture(text, size, kText, 0);
        return t != nullptr ? t->w : 0;
    }

    void upload(Image& image) {
        if (!image.pending) {
            return;
        }
        const Frame& f = *image.pending;
        const bool nn = image.thumbnail && f.nn_size > 0 && !f.nn.empty();
        const int w = nn ? f.nn_size : image.thumbnail ? Frame::kThumbW : f.width;
        const int h = nn ? f.nn_size : image.thumbnail ? Frame::kThumbH : f.height;
        if (image.texture == nullptr || image.w != w || image.h != h) {
            if (image.texture != nullptr) SDL_DestroyTexture(image.texture);
            image.texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24,
                                              SDL_TEXTUREACCESS_STREAMING, w, h);
            if (image.texture == nullptr) {
                image.pending.reset();
                return;
            }
            SDL_SetTextureScaleMode(image.texture, image.thumbnail ? SDL_SCALEMODE_NEAREST
                                                                   : SDL_SCALEMODE_LINEAR);
            image.w = w;
            image.h = h;
        }
        if (nn) {
            SDL_UpdateTexture(image.texture, nullptr, f.nn.data(), w * 3);
        } else if (image.thumbnail) {
            std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * h * 3);
            for (std::size_t i = 0; i < f.thumb.size(); ++i) {
                rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = f.thumb[i];
            }
            SDL_UpdateTexture(image.texture, nullptr, rgb.data(), w * 3);
        } else {
            SDL_UpdateTexture(image.texture, nullptr, f.rgb.data(), w * 3);
        }
        image.pending.reset();
    }

    // Fits the image into the box (letterboxed); returns the drawn rect.
    SDL_FRect draw_image(Image& image, float x, float y, float w, float h) {
        fill(x, y, w, h, Color{0, 0, 0, 255});
        if (image.texture == nullptr) {
            return SDL_FRect{x, y, w, h};
        }
        const float scale = std::min(w / static_cast<float>(image.w), h / static_cast<float>(image.h));
        const float dw = static_cast<float>(image.w) * scale;
        const float dh = static_cast<float>(image.h) * scale;
        const SDL_FRect dst{x + (w - dw) / 2, y + (h - dh) / 2, dw, dh};
        SDL_RenderTexture(renderer, image.texture, nullptr, &dst);
        return dst;
    }

    // --- Layout -------------------------------------------------------------

    void draw() {
        upload(camera);
        upload(mcu);
        upload(soc);
        color(kBg);
        SDL_RenderClear(renderer);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

        const float margin = 16;
        const float right_w = 360;
        const float left_w = static_cast<float>(width) - right_w - margin * 3;
        const float cam_h = left_w * 9.0f / 16.0f;
        draw_view(margin, margin, left_w, cam_h);
        draw_log(margin, margin * 2 + cam_h, left_w, static_cast<float>(height) - cam_h - margin * 3);
        draw_side(margin * 2 + left_w, margin, right_w);
        if (!shot_path.empty()) {
            save_shot();
        }
        SDL_RenderPresent(renderer);
    }

    // Reads the back buffer before it is presented.
    void save_shot() {
        SDL_Surface* raw = SDL_RenderReadPixels(renderer, nullptr);
        SDL_Surface* rgb = raw != nullptr ? SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGB24) : nullptr;
        if (rgb != nullptr) {
            std::vector<std::uint8_t> packed(static_cast<std::size_t>(rgb->w) * rgb->h * 3);
            for (int y = 0; y < rgb->h; ++y) {
                std::memcpy(&packed[static_cast<std::size_t>(y) * rgb->w * 3],
                            static_cast<const std::uint8_t*>(rgb->pixels) + static_cast<std::size_t>(y) * rgb->pitch,
                            static_cast<std::size_t>(rgb->w) * 3);
            }
            const std::string jpeg = encode_jpeg(packed.data(), rgb->w, rgb->h, 85);
            if (std::FILE* file = std::fopen(shot_path.c_str(), "wb")) {
                std::fwrite(jpeg.data(), 1, jpeg.size(), file);
                std::fclose(file);
                std::printf("截图已保存：%s\n", shot_path.c_str());
            }
        }
        if (rgb != nullptr) SDL_DestroySurface(rgb);
        if (raw != nullptr) SDL_DestroySurface(raw);
        shot_path.clear();
    }

    // Detection boxes (thousandths of the frame) over an image rect.
    void draw_boxes(const SDL_FRect& r, bool labels) {
        if (perception.box_count == 0 || status.t > perception.t + 1600) {
            return;
        }
        for (std::size_t i = 0; i < perception.box_count; ++i) {
            const PerceptionBox& b = perception.boxes[i];
            const float bx = r.x + r.w * static_cast<float>(b.x0) / 1000.0f;
            const float by = r.y + r.h * static_cast<float>(b.y0) / 1000.0f;
            const float bw = r.w * static_cast<float>(b.x1 - b.x0) / 1000.0f;
            const float bh = r.h * static_cast<float>(b.y1 - b.y0) / 1000.0f;
            const Color yellow = b.label == Label::hazard ? Color{255, 107, 107, 255}
                                                          : Color{255, 216, 77, 255};
            outline(bx, by, bw, bh, yellow);
            outline(bx + 1, by + 1, bw - 2, bh - 2, yellow);
            if (labels) {
                const std::string name = b.label == Label::person ? "人" : coco_class_zh(b.class_id);
                const std::string tag = (b.label == Label::hazard ? "危险·" : "") + name + " " +
                                        std::to_string(b.score) + "%";
                fill(bx, by - 16, text_width(tag, small) + 8, 16, yellow);
                draw_text(tag, bx + 4, by - 15, small, Color{0, 0, 0, 255});
            }
        }
    }

    void draw_view(float x, float y, float w, float h) {
        const SDL_FRect view = draw_image(camera, x, y, w, h);
        draw_boxes(view, true);
        // Camera badge.
        char badge[96];
        std::snprintf(badge, sizeof(badge), "相机 %u fps · %s", status.fps, source.c_str());
        const float bw = text_width(badge, small) + 12;
        fill(view.x + 8, view.y + 8, bw, 22, Color{0, 0, 0, 150});
        draw_text(badge, view.x + 14, view.y + 11, small, kText);

        // The lens: the waveguide display region, top right of the view.
        const SimTime now = status.t;
        std::vector<const ShownLine*> visible;
        for (const ShownLine& line : lines) {
            if (now >= line.t ? now - line.t < 7000 : line.t - now < 500) {
                visible.push_back(&line);
            }
        }
        if (visible.size() > 3) {
            visible.erase(visible.begin(), visible.end() - 3);
        }
        std::string icons;
        if (status.soc == SocPower::active) icons += "● SoC  ";
        if (link == "已连接") icons += "手机  ";
        const bool listening = !visible.empty() && visible.back()->text.find("聆听") != std::string::npos;
        if (listening) icons += "聆听";
        if (!visible.empty() || !icons.empty()) {
            const float lx = view.x + view.w * 0.54f;
            const float ly = view.y + view.h * 0.06f;
            const float lw = view.w * 0.42f;
            float content = 0;
            const int wrap = static_cast<int>(lw - 28);
            for (const ShownLine* line : visible) {
                const TextTexture* t = text_texture(line->text, large, kHud, wrap);
                content += t != nullptr ? t->h + 4 : 0;
            }
            const float lh = content + 40;
            fill(lx, ly, lw, lh, Color{0, 30, 12, 80});
            outline(lx, ly, lw, lh, Color{125, 255, 176, 70});
            if (!icons.empty()) {
                draw_text(icons, lx + lw - text_width(icons, small) - 12, ly + 6, small, kHud);
            }
            float cy = ly + 26;
            for (const ShownLine* line : visible) {
                const SimTime age = now >= line->t ? now - line->t : 0;
                const float alpha = age > 5500 ? 0.3f : 1.0f;
                const char* src = line->source == Core::mcu ? "MCU" : "SoC";
                draw_text(src, lx + 12, cy + 6, small, kHudDim, 0, alpha);
                cy += draw_text(line->text, lx + 46, cy, large, kHud, wrap - 34, alpha) + 4;
            }
        }
        // Speech caption.
        if (!speech.empty() && now >= speech_t && now - speech_t < 5000) {
            const std::string caption = "扬声器：" + speech;
            const TextTexture* t = text_texture(caption, normal, kText, static_cast<int>(view.w * 0.8f));
            if (t != nullptr) {
                const float cx = view.x + (view.w - t->w) / 2;
                const float cy = view.y + view.h - t->h - 28;
                fill(cx - 12, cy - 6, t->w + 24, t->h + 12, Color{0, 0, 0, 170});
                draw_text(caption, cx, cy, normal, kText, static_cast<int>(view.w * 0.8f));
            }
        }
    }

    void draw_log(float x, float y, float w, float h) {
        fill(x, y, w, h, kPanel);
        outline(x, y, w, h, kLine);
        draw_text("日志", x + 12, y + 8, small, kDim);
        const float line_h = 17;
        const std::size_t rows = static_cast<std::size_t>((h - 34) / line_h);
        // Long lines are cut at the panel edge (logical -> output pixels).
        const SDL_Rect clip{static_cast<int>(x), static_cast<int>(y), static_cast<int>(w - 8),
                            static_cast<int>(h)};
        SDL_SetRenderClipRect(renderer, &clip);
        const std::size_t start = log.size() > rows ? log.size() - rows : 0;
        float cy = y + 30;
        for (std::size_t i = start; i < log.size(); ++i) {
            draw_text(log[i], x + 12, cy, small,
                      log[i].find(" MCU") != std::string::npos   ? kWarn
                      : log[i].find(" SoC") != std::string::npos ? kOk
                                                                 : kDim);
            cy += line_h;
        }
        SDL_SetRenderClipRect(renderer, nullptr);
    }

    void draw_side(float x, float y, float w) {
        // Two taps.
        const float tap_w = (w - 12) / 2;
        const float tap_h = tap_w * 3 / 4;
        draw_text("两个核各自收到的画面（MIPI 分路）", x, y, small, kDim);
        y += 22;
        draw_boxes(draw_image(mcu, x, y, tap_w, tap_h), false);
        draw_image(soc, x + tap_w + 12, y, tap_w, tap_h);
        if (status.soc != SocPower::active) {
            fill(x + tap_w + 12, y, tap_w, tap_h, Color{10, 12, 16, 215});
            const std::string shade = std::string("SoC ") + soc_label(status.soc) + " · CSI 关闭";
            draw_text(shade, x + tap_w + 12 + (tap_w - text_width(shade, small)) / 2, y + tap_h / 2 - 8,
                      small, kDim);
        }
        y += tap_h + 4;
        char line[160];
        std::snprintf(line, sizeof(line), "MCU %u fps · %s", status.mcu_fps,
                      mcu.w > 64 ? (std::to_string(mcu.w) + "² RGB").c_str() : "64×48");
        draw_text(line, x, y, small, kDim);
        std::snprintf(line, sizeof(line), "SoC %u fps · %u 帧", status.soc_fps, status.soc_frames);
        draw_text(line, x + tap_w + 12, y, small, kDim);
        y += 26;

        // The micro-display.
        draw_text("眼镜显示屏", x, y, small, kDim);
        y += 20;
        y += draw_hud(x, y, w) + 14;

        // State.
        const std::string scene =
            std::string(label_name(status.scene.label)) +
            (status.scene.detail.empty() ? "" : " " + status.scene.detail);
        const struct {
            const char* key;
            std::string value;
            Color color;
        } rows[] = {
            {"时间", fmt("%.1f s", static_cast<double>(status.t) / 1000.0), kText},
            {"SoC", soc_label(status.soc), status.soc == SocPower::active ? kOk : kText},
            {"Agent", to_string(status.agent), kText},
            {"手机", link, link == "已连接" ? kOk : kText},
            {"画面", scene, kText},
            {"MCU 推理 / CPU", fmt("%u / %.1f%%", status.inferences, status.mcu_cpu_pct), kText},
            {"触发 / 清醒", fmt("%u / %.0f%%", status.triggers, status.awake_pct), kText},
            {"本地 / 手机 / 云 / 离线",
             fmt("%u / %u / %u / %u", status.tiers[1], status.tiers[2], status.tiers[3], status.tiers[0]),
             kText},
            {"平均功耗", fmt("%.0f mW · 续航 %.1f h", status.avg_mw, status.battery_h), kText},
        };
        for (const auto& row : rows) {
            draw_text(row.key, x, y, small, kDim);
            draw_text(row.value, x + 150, y, small, row.color);
            y += 20;
        }
        y += 8;
        y = draw_notify(x, y);
        y = draw_imu(x, y, w);

        // Input / help.
        if (typing) {
            fill(x, y, w, 30, Color{15, 18, 24, 255});
            outline(x, y, w, 30, kAccent);
            draw_text("说：" + input + "_", x + 8, y + 6, normal, kText);
            y += 38;
            draw_text("回车发送（/开头为命令），Esc 取消", x, y, small, kDim);
        } else {
            draw_text("W 唤醒词  T 轻触  F 跌倒  S 截图  回车 说话", x, y, small, kAccent);
            y += 20;
            draw_text("0 无  1 人  2 文字  3 危险  4 手势  5 物体  Esc 退出", x, y, small, kAccent);
        }
    }

    __attribute__((format(printf, 1, 2))) static std::string fmt(const char* format, ...) {
        char buffer[160];
        va_list args;
        va_start(args, format);
        std::vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        return buffer;
    }
};

SdlDisplay::SdlDisplay() : impl_(std::make_unique<Impl>()) {}

SdlDisplay::~SdlDisplay() { close(); }

bool SdlDisplay::open(const SdlDisplayOptions& options, std::string& error) {
    Impl& d = *impl_;
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        error = std::string("SDL_Init: ") + SDL_GetError();
        return false;
    }
    if (!TTF_Init()) {
        error = std::string("TTF_Init: ") + SDL_GetError();
        return false;
    }
    if (!SDL_CreateWindowAndRenderer(options.title.c_str(), options.width, options.height,
                                     SDL_WINDOW_HIGH_PIXEL_DENSITY, &d.window, &d.renderer)) {
        error = std::string("SDL_CreateWindowAndRenderer: ") + SDL_GetError();
        return false;
    }
    d.width = options.width;
    d.height = options.height;
    int out_w = 0;
    int out_h = 0;
    SDL_GetRenderOutputSize(d.renderer, &out_w, &out_h);
    d.density = out_w > 0 ? static_cast<float>(out_w) / static_cast<float>(options.width) : 1.0f;
    SDL_SetRenderScale(d.renderer, d.density, d.density);
    SDL_SetRenderVSync(d.renderer, 0);

    std::vector<std::string> candidates;
    if (!options.font.empty()) candidates.push_back(options.font);
    for (const char* path : kFontCandidates) candidates.push_back(path);
    const float sizes[3] = {13, 16, 22};
    for (const std::string& path : candidates) {
        bool ok = true;
        for (int i = 0; i < 3 && ok; ++i) {
            d.fonts[i] = TTF_OpenFont(path.c_str(), sizes[i] * d.density);
            ok = d.fonts[i] != nullptr;
        }
        if (ok) break;
        for (TTF_Font*& font : d.fonts) {
            if (font != nullptr) TTF_CloseFont(font);
            font = nullptr;
        }
    }
    if (d.fonts[0] == nullptr) {
        error = "找不到中文字体，请用 --font 指定一个 .ttf/.ttc";
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        for (const char* path : kFallbackFonts) {
            if (TTF_Font* fallback = TTF_OpenFont(path, sizes[i] * d.density)) {
                TTF_AddFallbackFont(d.fonts[i], fallback);
                d.fallbacks.push_back(fallback);
            }
        }
    }
    return true;
}

void SdlDisplay::close() {
    Impl& d = *impl_;
    for (auto& entry : d.cache) SDL_DestroyTexture(entry.second.texture);
    d.cache.clear();
    for (Impl::Image* image : {&d.camera, &d.mcu, &d.soc}) {
        if (image->texture != nullptr) SDL_DestroyTexture(image->texture);
        image->texture = nullptr;
    }
    for (TTF_Font*& font : d.fonts) {
        if (font != nullptr) TTF_CloseFont(font);
        font = nullptr;
    }
    for (TTF_Font* font : d.fallbacks) TTF_CloseFont(font);
    d.fallbacks.clear();
    if (d.renderer != nullptr) SDL_DestroyRenderer(d.renderer);
    if (d.window != nullptr) SDL_DestroyWindow(d.window);
    if (d.window != nullptr || d.renderer != nullptr) {
        TTF_Quit();
        SDL_Quit();
    }
    d.renderer = nullptr;
    d.window = nullptr;
}

void SdlDisplay::set_frame(CameraTap tap, const FramePtr& frame) {
    Impl::Image& image = tap == CameraTap::sensor ? impl_->camera
                         : tap == CameraTap::mcu  ? impl_->mcu
                                                  : impl_->soc;
    image.pending = frame;  // Only the newest is uploaded.
    image.thumbnail = tap == CameraTap::mcu;
}

void SdlDisplay::set_perception(const PerceptionResult& result) { impl_->perception = result; }

void SdlDisplay::add_line(const ShownLine& line) {
    impl_->lines.push_back(line);
    while (impl_->lines.size() > 32) impl_->lines.pop_front();
}

void SdlDisplay::set_speech(SimTime t, const std::string& text) {
    impl_->speech = text;
    impl_->speech_t = t;
}

void SdlDisplay::add_log(SimTime t, const std::string& tag, const std::string& text) {
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%8.3fs ", static_cast<double>(t) / 1000.0);
    impl_->log.push_back(stamp + tag + "  " + text);
    while (impl_->log.size() > 300) impl_->log.pop_front();
}

void SdlDisplay::set_status(const SimSnapshot& snapshot, const std::string& link,
                            const std::string& source) {
    impl_->status = snapshot;
    impl_->link = link;
    impl_->source = source;
}

void SdlDisplay::request_shot(const std::string& path) { impl_->shot_path = path; }

bool SdlDisplay::pump(std::vector<std::string>& commands) {
    Impl& d = *impl_;
    if (d.window == nullptr) {
        return false;
    }
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                return false;
            case SDL_EVENT_TEXT_INPUT:
                if (d.typing) d.input += event.text.text;
                break;
            case SDL_EVENT_KEY_DOWN: {
                const SDL_Keycode key = event.key.key;
                if (d.typing) {
                    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                        if (!d.input.empty()) commands.push_back(d.input);
                        d.input.clear();
                        d.typing = false;
                        SDL_StopTextInput(d.window);
                    } else if (key == SDLK_ESCAPE) {
                        d.input.clear();
                        d.typing = false;
                        SDL_StopTextInput(d.window);
                    } else if (key == SDLK_BACKSPACE && !d.input.empty()) {
                        // Remove one UTF-8 character.
                        std::size_t cut = d.input.size() - 1;
                        while (cut > 0 && (static_cast<unsigned char>(d.input[cut]) & 0xC0) == 0x80) --cut;
                        d.input.erase(cut);
                    }
                    break;
                }
                static const char* kScenes[] = {"none", "person", "text", "hazard", "hand_gesture",
                                                "object"};
                if (key == SDLK_ESCAPE) return false;
                if (key == SDLK_W) commands.push_back("/wake");
                if (key == SDLK_T) commands.push_back("/tap");
                if (key == SDLK_F) commands.push_back("/fall");
                if (key == SDLK_S) {
                    char name[64];
                    std::snprintf(name, sizeof(name), "glasses-%.1fs.jpg",
                                  static_cast<double>(d.status.t) / 1000.0);
                    d.shot_path = name;
                }
                if (key >= SDLK_0 && key <= SDLK_5) {
                    commands.push_back(std::string("/scene ") + kScenes[key - SDLK_0]);
                }
                if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    d.typing = true;
                    SDL_StartTextInput(d.window);
                }
                break;
            }
            default:
                break;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - d.last_draw >= std::chrono::milliseconds(33)) {
        d.last_draw = now;
        d.draw();
    }
    return true;
}

}  // namespace agent::glasses
