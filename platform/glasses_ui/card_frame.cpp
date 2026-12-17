#include "card_frame.hpp"

#include <cstring>

namespace agent::glasses {
namespace {

// The wire layout (docs/app-host.md §6), little-endian, no padding:
//
//   u8 magic 'W' | u8 version | u16 reserved
//   u8 layer | u8 flags (bit0 full_screen) | u16 name_len | u32 ttl_ms
//   u16 count
//   char name[name_len]
//   count x Widget record (fixed width)
//   u32 text_bytes   | text
//   u32 point_count  | i16 points
//   u32 image_bytes  | rgb
//   u32 alpha_bytes  | alpha
//
// A record's text / points / image / alpha are (offset, length) pairs into
// those sections, so a decoder never trusts a pointer: each pair is checked
// against its section before use. Sections come after the records because
// their offsets are only known once every record has been counted.
constexpr std::uint8_t kMagic = 'W';
constexpr std::uint8_t kFormatVersion = 1;
// magic, version, reserved, layer, flags, name_len, ttl, count
constexpr std::size_t kHeaderBytes = 1 + 1 + 2 + 1 + 1 + 2 + 4 + 2;
// type, 4 x i16 geometry, rgb, size, bold, align, value, radius, stroke,
// max_lines, aux, aux_rgb, anim, pw, ph, 4 x (offset u32, length u32)
constexpr std::size_t kWidgetRecordBytes =
    1 + (2 * 4) + 3 + (1 * 8) + 3 + 1 + (2 * 2) + (4 * 2 * 4);

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }
void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}
void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}
void put_i16(std::vector<std::uint8_t>& out, std::int16_t v) {
    put_u16(out, static_cast<std::uint16_t>(v));
}
void put_rgb(std::vector<std::uint8_t>& out, Rgb c) {
    out.push_back(c.r);
    out.push_back(c.g);
    out.push_back(c.b);
}

struct Reader {
    const std::uint8_t* data;
    std::size_t size;
    std::size_t at = 0;
    bool bad = false;

    Reader(const std::uint8_t* d, std::size_t n) : data(d), size(n) {}

    bool need(std::size_t n) {
        if (bad || n > size - at) {
            bad = true;
            return false;
        }
        return true;
    }
    std::uint8_t u8() {
        if (!need(1)) return 0;
        return data[at++];
    }
    std::uint16_t u16() {
        if (!need(2)) return 0;
        const auto v = static_cast<std::uint16_t>(data[at] | (data[at + 1] << 8));
        at += 2;
        return v;
    }
    std::uint32_t u32() {
        if (!need(4)) return 0;
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(data[at + i]) << (8 * i);
        at += 4;
        return v;
    }
    std::int16_t i16() { return static_cast<std::int16_t>(u16()); }
    Rgb rgb() {
        if (!need(3)) return {};
        const Rgb c{data[at], data[at + 1], data[at + 2]};
        at += 3;
        return c;
    }
};

const char* type_name(WidgetType t) {
    switch (t) {
        case WidgetType::text: return "text";
        case WidgetType::rect: return "rect";
        case WidgetType::frame: return "frame";
        case WidgetType::bar: return "bar";
        case WidgetType::arrow: return "arrow";
        case WidgetType::circle: return "circle";
        case WidgetType::ring: return "ring";
        case WidgetType::line: return "line";
        case WidgetType::icon: return "icon";
        case WidgetType::badge: return "badge";
        case WidgetType::sparkline: return "sparkline";
        case WidgetType::image: return "image";
    }
    return "?";
}

bool check_widget(const Widget& w, std::size_t index, std::string& error) {
    const std::string where = "widget " + std::to_string(index) + " (" + type_name(w.type) + ")";
    if (w.text.size() > kWidgetTextCap) {
        error = where + ": text is " + std::to_string(w.text.size()) + " bytes, cap " +
                std::to_string(kWidgetTextCap);
        return false;
    }
    if (w.points.size() > kWidgetPointsCap) {
        error = where + ": " + std::to_string(w.points.size()) + " points, cap " +
                std::to_string(kWidgetPointsCap);
        return false;
    }
    if (w.pixels && !w.pixels->empty()) {
        if (w.pw <= 0 || w.ph <= 0) {
            error = where + ": has pixels but no pw/ph";
            return false;
        }
        if (w.pixels->size() > kWidgetImageCap) {
            error = where + ": image is " + std::to_string(w.pixels->size()) + " bytes, cap " +
                    std::to_string(kWidgetImageCap);
            return false;
        }
        if (w.pixels->size() < static_cast<std::size_t>(w.pw) * static_cast<std::size_t>(w.ph) * 3) {
            error = where + ": image is shorter than pw * ph * 3";
            return false;
        }
        if (w.alpha && !w.alpha->empty() &&
            w.alpha->size() != static_cast<std::size_t>(w.pw) * static_cast<std::size_t>(w.ph)) {
            error = where + ": alpha plane is not exactly pw * ph bytes";
            return false;
        }
    }
    return true;
}

}  // namespace

bool encode_card_frame(const CardFrame& frame, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    const HudCard& card = frame.card;
    if (card.widgets.size() > kCardWidgetCap) {
        error = "card '" + card.name + "': " + std::to_string(card.widgets.size()) + " widgets, cap " +
                std::to_string(kCardWidgetCap);
        return false;
    }
    if (card.name.size() > kCardNameCap) {
        error = "card name is " + std::to_string(card.name.size()) + " bytes, cap " +
                std::to_string(kCardNameCap);
        return false;
    }
    for (std::size_t i = 0; i < card.widgets.size(); ++i) {
        if (!check_widget(card.widgets[i], i, error)) return false;
    }

    // The sections, in one pass before the records (they carry the offsets).
    std::vector<std::uint8_t> text;
    std::vector<std::uint8_t> points;  // i16, little-endian
    std::vector<std::uint8_t> image;
    std::vector<std::uint8_t> alpha;
    for (const Widget& w : card.widgets) {
        text.insert(text.end(), w.text.begin(), w.text.end());
        for (std::int16_t v : w.points) put_i16(points, v);
        if (w.pixels) image.insert(image.end(), w.pixels->begin(), w.pixels->end());
        if (w.alpha) alpha.insert(alpha.end(), w.alpha->begin(), w.alpha->end());
    }
    if (text.size() > 0xFFFFFFFFu || points.size() > 0xFFFFFFFFu || image.size() > 0xFFFFFFFFu ||
        alpha.size() > 0xFFFFFFFFu) {
        error = "card '" + card.name + "': a section exceeds the 32-bit length field";
        return false;
    }
    const std::size_t total = kHeaderBytes + card.name.size() +
                              card.widgets.size() * kWidgetRecordBytes + 4 * 4 + text.size() +
                              points.size() + image.size() + alpha.size();
    if (total > kCardFrameCap) {
        error = "card '" + card.name + "': encoded frame is " + std::to_string(total) +
                " bytes, cap " + std::to_string(kCardFrameCap);
        return false;
    }

    out.reserve(total);
    put_u8(out, kMagic);
    put_u8(out, kFormatVersion);
    put_u16(out, 0);  // reserved
    put_u8(out, static_cast<std::uint8_t>(frame.layer));
    put_u8(out, card.full_screen ? 1u : 0u);
    put_u16(out, static_cast<std::uint16_t>(card.name.size()));
    put_u32(out, static_cast<std::uint32_t>(card.ttl_ms));
    put_u16(out, static_cast<std::uint16_t>(card.widgets.size()));
    out.insert(out.end(), card.name.begin(), card.name.end());

    std::size_t text_at = 0, point_at = 0, image_at = 0, alpha_at = 0;
    for (const Widget& w : card.widgets) {
        put_u8(out, static_cast<std::uint8_t>(w.type));
        put_i16(out, w.x);
        put_i16(out, w.y);
        put_i16(out, w.w);
        put_i16(out, w.h);
        put_rgb(out, w.color);
        put_u8(out, w.size);
        put_u8(out, w.bold ? 1u : 0u);
        put_u8(out, w.align);
        put_u8(out, w.value);
        put_u8(out, w.radius);
        put_u8(out, w.stroke);
        put_u8(out, w.max_lines);
        put_u8(out, w.aux);
        put_rgb(out, w.aux_color);
        put_u8(out, static_cast<std::uint8_t>(w.anim));
        put_i16(out, w.pw);
        put_i16(out, w.ph);
        put_u32(out, static_cast<std::uint32_t>(text_at));
        put_u32(out, static_cast<std::uint32_t>(w.text.size()));
        put_u32(out, static_cast<std::uint32_t>(point_at / 2));  // in i16 units
        put_u32(out, static_cast<std::uint32_t>(w.points.size()));
        put_u32(out, static_cast<std::uint32_t>(image_at));
        put_u32(out, static_cast<std::uint32_t>(w.pixels ? w.pixels->size() : 0));
        put_u32(out, static_cast<std::uint32_t>(alpha_at));
        put_u32(out, static_cast<std::uint32_t>(w.alpha ? w.alpha->size() : 0));
        text_at += w.text.size();
        point_at += w.points.size() * 2;
        image_at += w.pixels ? w.pixels->size() : 0;
        alpha_at += w.alpha ? w.alpha->size() : 0;
    }
    put_u32(out, static_cast<std::uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    put_u32(out, static_cast<std::uint32_t>(points.size() / 2));
    out.insert(out.end(), points.begin(), points.end());
    put_u32(out, static_cast<std::uint32_t>(image.size()));
    out.insert(out.end(), image.begin(), image.end());
    put_u32(out, static_cast<std::uint32_t>(alpha.size()));
    out.insert(out.end(), alpha.begin(), alpha.end());
    return true;
}

bool decode_card_frame(const std::uint8_t* data, std::size_t size, CardFrame& frame,
                       std::string& error) {
    frame = CardFrame{};
    if (data == nullptr || size < kHeaderBytes) {
        error = "card frame is shorter than its header";
        return false;
    }
    if (size > kCardFrameCap) {
        error = "card frame is " + std::to_string(size) + " bytes, cap " + std::to_string(kCardFrameCap);
        return false;
    }
    Reader r(data, size);
    if (r.u8() != kMagic) {
        error = "card frame has no magic";
        return false;
    }
    const std::uint8_t version = r.u8();
    if (version != kFormatVersion) {
        error = "card frame is version " + std::to_string(version) + ", this build reads " +
                std::to_string(kFormatVersion);
        return false;
    }
    (void)r.u16();  // reserved
    frame.layer = static_cast<HudLayer>(r.u8());
    const std::uint8_t flags = r.u8();
    const std::uint16_t name_len = r.u16();
    const std::uint32_t ttl = r.u32();
    const std::uint16_t count = r.u16();
    if (r.bad) {
        error = "card frame ends inside its header";
        return false;
    }
    if (frame.layer > HudLayer::alert) {
        error = "card frame has layer " + std::to_string(static_cast<int>(frame.layer));
        return false;
    }
    if (count > kCardWidgetCap) {
        error = "card frame has " + std::to_string(count) + " widgets, cap " +
                std::to_string(kCardWidgetCap);
        return false;
    }
    if (name_len > kCardNameCap || !r.need(name_len)) {
        error = "card frame has a bad name length";
        return false;
    }
    frame.card.name.assign(reinterpret_cast<const char*>(data + r.at), name_len);
    r.at += name_len;
    frame.card.ttl_ms = ttl;
    frame.card.full_screen = (flags & 1u) != 0;
    frame.card.widgets.assign(count, Widget{});

    // The records only carry offsets; the section bounds are needed to check
    // them, so read the records first and the sections after.
    struct Span {
        std::uint32_t text_at, text_len;
        std::uint32_t point_at, point_len;
        std::uint32_t image_at, image_len;
        std::uint32_t alpha_at, alpha_len;
    };
    std::vector<Span> spans(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        Widget& w = frame.card.widgets[i];
        const std::uint8_t type = r.u8();
        if (type > static_cast<std::uint8_t>(WidgetType::image)) {
            error = "widget " + std::to_string(i) + " has unknown type " + std::to_string(type);
            return false;
        }
        w.type = static_cast<WidgetType>(type);
        w.x = r.i16();
        w.y = r.i16();
        w.w = r.i16();
        w.h = r.i16();
        w.color = r.rgb();
        w.size = r.u8();
        w.bold = r.u8() != 0;
        w.align = r.u8();
        w.value = r.u8();
        w.radius = r.u8();
        w.stroke = r.u8();
        w.max_lines = r.u8();
        w.aux = r.u8();
        w.aux_color = r.rgb();
        const std::uint8_t anim = r.u8();
        if (anim > static_cast<std::uint8_t>(Anim::blink)) {
            error = "widget " + std::to_string(i) + " has unknown anim " + std::to_string(anim);
            return false;
        }
        w.anim = static_cast<Anim>(anim);
        w.pw = r.i16();
        w.ph = r.i16();
        spans[i].text_at = r.u32();
        spans[i].text_len = r.u32();
        spans[i].point_at = r.u32();
        spans[i].point_len = r.u32();
        spans[i].image_at = r.u32();
        spans[i].image_len = r.u32();
        spans[i].alpha_at = r.u32();
        spans[i].alpha_len = r.u32();
        if (r.bad) {
            error = "card frame ends inside widget " + std::to_string(i);
            return false;
        }
    }
    // The sections, each length-prefixed and checked against the frame.
    std::uint32_t text_bytes = 0, point_count = 0, image_bytes = 0, alpha_bytes = 0;
    const std::size_t text_at = r.at + 4;
    text_bytes = r.u32();
    if (!r.need(text_bytes)) {
        error = "card frame text section runs past the frame";
        return false;
    }
    r.at += text_bytes;
    const std::size_t points_at = r.at + 4;
    point_count = r.u32();
    if (point_count > 0xFFFFFFFFu / 2 || !r.need(static_cast<std::size_t>(point_count) * 2)) {
        error = "card frame points section runs past the frame";
        return false;
    }
    r.at += static_cast<std::size_t>(point_count) * 2;
    const std::size_t image_at0 = r.at + 4;
    image_bytes = r.u32();
    if (!r.need(image_bytes)) {
        error = "card frame image section runs past the frame";
        return false;
    }
    r.at += image_bytes;
    const std::size_t alpha_at0 = r.at + 4;
    alpha_bytes = r.u32();
    if (!r.need(alpha_bytes)) {
        error = "card frame alpha section runs past the frame";
        return false;
    }
    r.at += alpha_bytes;
    if (r.at != size) {
        error = "card frame has " + std::to_string(size - r.at) + " trailing bytes";
        return false;
    }

    // Resolve the spans: every (offset, length) must sit inside its section and
    // inside the per-widget cap, so a hostile frame cannot make a widget bigger
    // than one the UI would ever build.
    for (std::uint16_t i = 0; i < count; ++i) {
        const Span& s = spans[i];
        Widget& w = frame.card.widgets[i];
        if (s.text_len > 0) {
            if (s.text_len > kWidgetTextCap) {
                error = "widget " + std::to_string(i) + " text is over the cap";
                return false;
            }
            if (s.text_at > text_bytes || s.text_len > text_bytes - s.text_at) {
                error = "widget " + std::to_string(i) + " text span is outside the text section";
                return false;
            }
            w.text.assign(reinterpret_cast<const char*>(data + text_at + s.text_at), s.text_len);
        }
        if (s.point_len > 0) {
            if (s.point_len > kWidgetPointsCap) {
                error = "widget " + std::to_string(i) + " has more points than the cap";
                return false;
            }
            if (s.point_at > point_count || s.point_len > point_count - s.point_at) {
                error = "widget " + std::to_string(i) + " point span is outside the points section";
                return false;
            }
            w.points.reserve(s.point_len);
            const std::uint8_t* base = data + points_at + static_cast<std::size_t>(s.point_at) * 2;
            for (std::uint32_t k = 0; k < s.point_len; ++k) {
                const auto lo = static_cast<std::uint16_t>(base[k * 2] | (base[k * 2 + 1] << 8));
                w.points.push_back(static_cast<std::int16_t>(lo));
            }
        }
        if (s.image_len > 0) {
            if (s.image_len > kWidgetImageCap) {
                error = "widget " + std::to_string(i) + " image is over the cap";
                return false;
            }
            if (s.image_at > image_bytes || s.image_len > image_bytes - s.image_at) {
                error = "widget " + std::to_string(i) + " image span is outside the image section";
                return false;
            }
            if (w.pw <= 0 || w.ph <= 0 ||
                s.image_len < static_cast<std::uint32_t>(w.pw) * static_cast<std::uint32_t>(w.ph) * 3) {
                error = "widget " + std::to_string(i) + " image is shorter than pw * ph * 3";
                return false;
            }
            auto rgb = std::make_shared<std::vector<std::uint8_t>>(s.image_len);
            std::memcpy(rgb->data(), data + image_at0 + s.image_at, s.image_len);
            w.pixels = std::move(rgb);
        }
        if (s.alpha_len > 0) {
            if (s.alpha_at > alpha_bytes || s.alpha_len > alpha_bytes - s.alpha_at) {
                error = "widget " + std::to_string(i) + " alpha span is outside the alpha section";
                return false;
            }
            if (w.pw <= 0 || w.ph <= 0 ||
                s.alpha_len != static_cast<std::uint32_t>(w.pw) * static_cast<std::uint32_t>(w.ph)) {
                error = "widget " + std::to_string(i) + " alpha plane is not pw * ph bytes";
                return false;
            }
            auto plane = std::make_shared<std::vector<std::uint8_t>>(s.alpha_len);
            std::memcpy(plane->data(), data + alpha_at0 + s.alpha_at, s.alpha_len);
            w.alpha = std::move(plane);
        }
    }
    frame.encoded_bytes = size;
    return true;
}

}  // namespace agent::glasses
