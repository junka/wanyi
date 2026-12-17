// Bakes the archery game's target sprite: a small 3D model rendered offline
// into a set of yaw-angle images with an alpha plane (docs/glasses-sim.md,
// "准 3D 立绘"). The simulator draws the result as a pre-rendered sprite, so
// the look is 3D (real normals, real shading, occlusion by depth) but the cost
// at run time is one scaled image blit. Nothing here ships in the simulator:
// this is the asset pipeline, run by hand when the model or its texture
// changes, and its output (sim/glasses/archery_assets.{hpp,cpp}) is committed.
//
//   bake_sprite [--out DIR] [--preview DIR]
//
// The model is a handful of capsules and spheres (a hunched zombie): a head, a
// chest, a waist, two upper arms, two forearms, two thighs, two shins. The
// texture is generated per surface point from 3D value noise (mottled skin,
// grimy cloth), so with the alpha plane it needs no image library: this file
// is stand-alone, standard C++17.
//
// Scaling note (docs/ui-boundaries.md): one image widget may hold at most
// kWidgetImageCap = 65536 RGB bytes, which bounds a sprite at ~21845 pixels.
// 80 x 112 = 8960 pixels (26880 RGB bytes) leaves room, and at the largest
// on-screen size the sprite is upscaled a little, which the panel's pixel grid
// hides anyway.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kSpriteW = 80;
constexpr int kSpriteH = 112;
constexpr int kAngles = 8;  // one per 45 degrees of yaw

struct Vec3 {
    float x = 0, y = 0, z = 0;
};
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float length(Vec3 a) { return std::sqrt(dot(a, a)); }
Vec3 normalize(Vec3 a) {
    const float l = length(a);
    return l > 1e-6f ? a * (1.0f / l) : a;
}

enum class Part : std::uint8_t { skin, cloth, trousers };

// A capsule: the segment a-b with a radius. The head is a zero-length capsule
// (a sphere). Every primitive is a capsule, so one intersection routine covers
// the whole model.
struct Primitive {
    Vec3 a, b;
    float radius;
    Part part;
};

struct Hit {
    bool hit = false;
    float t = 1e30f;   // distance along the ray
    Vec3 point, normal;
    Part part = Part::skin;
};

// Ray vs. capsule: solve for the cylinder, clamp to the segment, and compare
// with the two end spheres.
Hit intersect_capsule(Vec3 ro, Vec3 rd, const Primitive& p) {
    Hit h;
    const Vec3 ba = p.b - p.a;
    const Vec3 oa = ro - p.a;
    const float baba = dot(ba, ba);
    float best = 1e30f;
    Vec3 best_n{}, best_pt{};

    if (baba > 1e-8f) {
        const float bard = dot(ba, rd);
        const float baoa = dot(ba, oa);
        const float rdoa = dot(rd, oa);
        const float oaoa = dot(oa, oa);
        const float a = baba - bard * bard;
        const float b = baba * rdoa - baoa * bard;
        const float c = baba * oaoa - baoa * baoa - p.radius * p.radius * baba;
        const float disc = b * b - a * c;
        if (a > 1e-8f && disc >= 0.0f) {
            const float t = (-b - std::sqrt(disc)) / a;
            const float y = baoa + t * bard;  // along the segment
            if (t > 0.0f && y > 0.0f && y < baba) {
                const Vec3 pt = ro + rd * t;
                const Vec3 proj = p.a + ba * (y / baba);
                best = t;
                best_pt = pt;
                best_n = normalize(pt - proj);
            }
        }
    }
    // The end spheres.
    for (const Vec3& c : {p.a, p.b}) {
        const Vec3 oc = ro - c;
        const float b = dot(oc, rd);
        const float cc = dot(oc, oc) - p.radius * p.radius;
        const float disc = b * b - cc;
        if (disc < 0.0f) continue;
        const float t = -b - std::sqrt(disc);
        if (t > 0.0f && t < best) {
            best = t;
            best_pt = ro + rd * t;
            best_n = normalize(best_pt - c);
        }
    }
    if (best < 1e30f) {
        h.hit = true;
        h.t = best;
        h.point = best_pt;
        h.normal = best_n;
        h.part = p.part;
    }
    return h;
}

// 3D value noise: hashed lattice points, trilinear interpolation. Enough to
// mottle skin and streak cloth; no dependency, deterministic.
float hash3(int x, int y, int z) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u +
                      static_cast<std::uint32_t>(y) * 668265263u +
                      static_cast<std::uint32_t>(z) * 2147483647u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return static_cast<float>((h ^ (h >> 16)) & 0xffffff) / 16777215.0f;
}
float value_noise(Vec3 p) {
    const int xi = static_cast<int>(std::floor(p.x));
    const int yi = static_cast<int>(std::floor(p.y));
    const int zi = static_cast<int>(std::floor(p.z));
    const float fx = p.x - static_cast<float>(xi);
    const float fy = p.y - static_cast<float>(yi);
    const float fz = p.z - static_cast<float>(zi);
    const auto smooth = [](float t) { return t * t * (3.0f - 2.0f * t); };
    const float ux = smooth(fx), uy = smooth(fy), uz = smooth(fz);
    float acc = 0;
    for (int dz = 0; dz < 2; ++dz) {
        for (int dy = 0; dy < 2; ++dy) {
            for (int dx = 0; dx < 2; ++dx) {
                const float w = (dx ? ux : 1 - ux) * (dy ? uy : 1 - uy) * (dz ? uz : 1 - uz);
                acc += w * hash3(xi + dx, yi + dy, zi + dz);
            }
        }
    }
    return acc;
}

// Fractal noise for a surface point (two octaves is plenty at this size).
float fbm(Vec3 p) { return 0.65f * value_noise(p * 14.0f) + 0.35f * value_noise(p * 31.0f); }

// The albedo at a surface point, before any lighting. Skin is a sickly green
// with darker mottling; cloth is a torn dark tunic with grime; trousers are
// dark and streaked.
Vec3 albedo(const Hit& h) {
    const float n = fbm(h.point);
    switch (h.part) {
        case Part::skin: {
            // A sickly green, but bright enough to read against a dark scene:
            // the panel is emissive, so a dark albedo reads as a silhouette.
            const float m = 0.82f + 0.45f * n;
            return Vec3{0.55f * m, 0.66f * m, 0.42f * m};
        }
        case Part::cloth: {
            const float m = 0.72f + 0.6f * n;
            // A vertical grime streak, darker toward the hem.
            const float hem = std::clamp(1.0f - (h.point.y - 1.0f) / 0.5f, 0.0f, 1.0f);
            const float streak = 0.85f - 0.30f * hem;
            return Vec3{0.34f * m * streak, 0.33f * m * streak, 0.30f * m * streak};
        }
        case Part::trousers: {
            const float m = 0.72f + 0.45f * n;
            return Vec3{0.27f * m, 0.26f * m, 0.30f * m};
        }
    }
    return Vec3{0.5f, 0.5f, 0.5f};
}

std::vector<Primitive> build_model() {
    using P = Primitive;
    // A hunched, arms-forward zombie. Y is up, Z is toward the camera at yaw 0.
    return {
        // Head and neck.
        P{{0.0f, 1.62f, 0.03f}, {0.0f, 1.62f, 0.03f}, 0.115f, Part::skin},
        P{{0.0f, 1.50f, 0.0f}, {0.0f, 1.56f, 0.02f}, 0.055f, Part::skin},
        // Chest and waist (hunched forward, so the top leans toward the camera).
        P{{0.0f, 1.44f, -0.02f}, {0.0f, 1.16f, 0.06f}, 0.19f, Part::cloth},
        P{{0.0f, 1.16f, 0.06f}, {0.0f, 0.98f, 0.02f}, 0.155f, Part::cloth},
        // Shoulders.
        P{{-0.17f, 1.40f, -0.01f}, {0.17f, 1.40f, -0.01f}, 0.085f, Part::cloth},
        // Arms held straight out ahead, the classic reaching pose. They start
        // wide at the shoulders and reach far in +Z, so from the front they
        // foreshorten toward the camera and from the side the reach reads.
        P{{-0.20f, 1.37f, 0.02f}, {-0.19f, 1.27f, 0.30f}, 0.06f, Part::cloth},
        P{{-0.19f, 1.27f, 0.30f}, {-0.17f, 1.20f, 0.58f}, 0.048f, Part::skin},
        P{{0.20f, 1.37f, 0.02f}, {0.19f, 1.27f, 0.30f}, 0.06f, Part::cloth},
        P{{0.19f, 1.27f, 0.30f}, {0.17f, 1.20f, 0.58f}, 0.048f, Part::skin},
        // Legs.
        P{{-0.09f, 0.99f, 0.02f}, {-0.10f, 0.55f, 0.03f}, 0.085f, Part::trousers},
        P{{-0.10f, 0.55f, 0.03f}, {-0.10f, 0.09f, 0.0f}, 0.065f, Part::trousers},
        P{{0.09f, 0.99f, 0.02f}, {0.10f, 0.55f, 0.03f}, 0.085f, Part::trousers},
        P{{0.10f, 0.55f, 0.03f}, {0.10f, 0.09f, 0.0f}, 0.065f, Part::trousers},
        // Feet.
        P{{-0.10f, 0.06f, 0.0f}, {-0.10f, 0.05f, 0.11f}, 0.055f, Part::trousers},
        P{{0.10f, 0.06f, 0.0f}, {0.10f, 0.05f, 0.11f}, 0.055f, Part::trousers},
    };
}

// Renders one angle. The camera looks down -Z (rotated about Y by `yaw`), the
// light comes from the upper front-left, and every sample is supersampled 2x2
// so the silhouette's alpha edge is smooth.
void render_angle(int yaw_deg, const std::vector<Primitive>& model,
                  std::vector<std::uint8_t>& rgb, std::vector<std::uint8_t>& alpha) {
    rgb.assign(static_cast<std::size_t>(kSpriteW) * kSpriteH * 3, 0);
    alpha.assign(static_cast<std::size_t>(kSpriteW) * kSpriteH, 0);
    const float yaw = static_cast<float>(yaw_deg) * 3.14159265f / 180.0f;
    const Vec3 light = normalize(Vec3{-0.45f, 0.80f, 0.55f});
    const float kSamples = 2.0f;
    for (int py = 0; py < kSpriteH; ++py) {
        for (int px = 0; px < kSpriteW; ++px) {
            Vec3 accum{};
            int covered = 0;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    // The image plane in model units. The figure spans y 0..1.75
                    // and the frame is 80x112 (aspect 0.71), so a half-height of
                    // 0.92 with the camera aimed at y 0.88 fills it -- head near
                    // the top, feet near the bottom, the way a sprite is drawn.
                    const float u = (static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) / kSamples) /
                                        static_cast<float>(kSpriteW) -
                                    0.5f;
                    const float v = 1.0f - (static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) / kSamples) /
                                               static_cast<float>(kSpriteH);
                    const float half_h = 0.92f, half_w = half_h * kSpriteW / kSpriteH;
                    // The camera sits on +Z looking toward -Z. The model faces
                    // +Z (its arms reach that way), so angle 0 is the front --
                    // what the game wants when a target is dead ahead.
                    Vec3 ro{u * 2.0f * half_w, 0.88f + v * 2.0f * half_h, 3.0f};
                    Vec3 rd{0, 0, -1};
                    // Rotate the ray into the model's frame by the yaw.
                    const float c = std::cos(yaw), s = std::sin(yaw);
                    const Vec3 rot_ro{ro.x * c + ro.z * s, ro.y, -ro.x * s + ro.z * c};
                    const Vec3 rot_rd{rd.x * c + rd.z * s, rd.y, -rd.x * s + rd.z * c};
                    Hit nearest;
                    for (const Primitive& prim : model) {
                        Hit h = intersect_capsule(rot_ro, rot_rd, prim);
                        if (h.hit && h.t < nearest.t) nearest = h;
                    }
                    if (!nearest.hit) continue;
                    const Vec3 base = albedo(nearest);
                    const Vec3 n = nearest.normal;
                    const float diff = std::max(0.0f, dot(n, light));
                    const float ambient = 0.42f;
                    // A cool rim on the edges that turn away from the camera
                    // keeps the silhouette off the dark background (an AR figure
                    // needs an edge to read). n.z > 0 faces the camera.
                    const float rim = std::pow(1.0f - std::max(0.0f, n.z), 3.0f) * 0.20f;
                    const float shade = ambient + 1.0f * diff;
                    accum = accum +
                            Vec3{std::clamp(base.x * shade + rim * 0.55f, 0.0f, 1.0f),
                                 std::clamp(base.y * shade + rim * 0.75f, 0.0f, 1.0f),
                                 std::clamp(base.z * shade + rim, 0.0f, 1.0f)};
                    ++covered;
                }
            }
            if (covered == 0) continue;
            const Vec3 c = accum * (1.0f / static_cast<float>(covered));
            const std::size_t at = (static_cast<std::size_t>(py) * kSpriteW + px) * 3;
            rgb[at] = static_cast<std::uint8_t>(c.x * 255.0f + 0.5f);
            rgb[at + 1] = static_cast<std::uint8_t>(c.y * 255.0f + 0.5f);
            rgb[at + 2] = static_cast<std::uint8_t>(c.z * 255.0f + 0.5f);
            alpha[static_cast<std::size_t>(py) * kSpriteW + px] = static_cast<std::uint8_t>(covered * 255 / 4);
        }
    }
}

bool write_file(const std::string& path, const std::string& bytes) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    const std::size_t wrote = std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return wrote == bytes.size();
}

void append_u8_array(std::string& out, const char* name, const std::vector<std::uint8_t>& bytes) {
    out += "const std::uint8_t ";
    out += name;
    out += "[] = {";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i % 24 == 0) out += "\n    ";
        out += std::to_string(bytes[i]);
        if (i + 1 < bytes.size()) out += ',';
    }
    out += "\n};\n\n";
}

// A PPM preview of every angle in a row, for eyeballing the bake (no image
// library; any viewer or `ffmpeg -i` reads it).
bool write_preview(const std::string& path, const std::vector<std::vector<std::uint8_t>>& rgbs,
                   const std::vector<std::vector<std::uint8_t>>& alphas) {
    const int cols = kAngles;
    const int w = kSpriteW * cols, h = kSpriteH;
    std::string ppm = "P6\n" + std::to_string(w) + " " + std::to_string(h) + "\n255\n";
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 3, 24);  // a dark grey backdrop
    for (int a = 0; a < cols; ++a) {
        for (int y = 0; y < kSpriteH; ++y) {
            for (int x = 0; x < kSpriteW; ++x) {
                const std::size_t src = (static_cast<std::size_t>(y) * kSpriteW + x) * 3;
                const std::size_t dst = (static_cast<std::size_t>(y) * w + a * kSpriteW + x) * 3;
                const int cov = alphas[static_cast<std::size_t>(a)][static_cast<std::size_t>(y) * kSpriteW + x];
                for (int k = 0; k < 3; ++k) {
                    px[dst + k] = static_cast<std::uint8_t>((rgbs[static_cast<std::size_t>(a)][src + k] * cov +
                                                            px[dst + k] * (255 - cov)) /
                                                           255);
                }
            }
        }
    }
    ppm.append(reinterpret_cast<const char*>(px.data()), px.size());
    return write_file(path, ppm);
}

}  // namespace

int main(int argc, char** argv) {
    std::string out_dir = "sim/glasses";
    std::string preview_dir;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out_dir = argv[++i];
        else if (a == "--preview" && i + 1 < argc) preview_dir = argv[++i];
        else {
            std::fprintf(stderr, "usage: %s [--out DIR] [--preview DIR]\n", argv[0]);
            return 2;
        }
    }
    const std::vector<Primitive> model = build_model();
    std::vector<std::vector<std::uint8_t>> rgbs, alphas;
    for (int a = 0; a < kAngles; ++a) {
        rgbs.emplace_back();
        alphas.emplace_back();
        render_angle(a * (360 / kAngles), model, rgbs.back(), alphas.back());
    }

    if (!preview_dir.empty()) {
        if (!write_preview(preview_dir + "/zombie_sheet.ppm", rgbs, alphas)) {
            std::perror("preview");
            return 1;
        }
        std::printf("preview: %s/zombie_sheet.ppm\n", preview_dir.c_str());
    }

    // The header: the sizes and the accessors; the data lives in the .cpp so a
    // change to the bake does not force a recompile of every file that includes
    // it.
    std::string header =
        "#pragma once\n"
        "\n"
        "// GENERATED by sim/tools/bake_sprite.cpp -- do not edit. A hunched\n"
        "// zombie rendered offline at 8 yaw angles, with an alpha plane, for the\n"
        "// archery game's targets (docs/glasses-sim.md, \"准 3D 立绘\").\n"
        "// Rebuild: cmake --build <build-dir> --target bake_archery_sprite &&\n"
        "//          <build-dir>/bake_archery_sprite --out sim/glasses\n"
        "\n"
        "#include <cstdint>\n"
        "\n"
        "namespace agent::glasses::archery_assets {\n"
        "\n"
        "constexpr int kSpriteW = " +
        std::to_string(kSpriteW) +
        ";\n"
        "constexpr int kSpriteH = " +
        std::to_string(kSpriteH) +
        ";\n"
        "constexpr int kAngles = " +
        std::to_string(kAngles) +
        ";\n"
        "\n"
        "// RGB (kSpriteW * kSpriteH * 3) and alpha (kSpriteW * kSpriteH) for one\n"
        "// yaw angle, indexed by angle * 45 degrees, measured like the game's\n"
        "// bearing: 0 faces the wearer, positive turns left.\n"
        "const std::uint8_t* rgb(int angle);\n"
        "const std::uint8_t* alpha(int angle);\n"
        "\n"
        "}  // namespace agent::glasses::archery_assets\n";
    if (!write_file(out_dir + "/archery_assets.hpp", header)) {
        std::perror("header");
        return 1;
    }

    std::string source =
        "// GENERATED by sim/tools/bake_sprite.cpp -- do not edit.\n"
        "#include \"archery_assets.hpp\"\n"
        "\n"
        "namespace agent::glasses::archery_assets {\n"
        "namespace {\n\n";
    for (int a = 0; a < kAngles; ++a) {
        append_u8_array(source, ("kRgb" + std::to_string(a)).c_str(), rgbs[static_cast<std::size_t>(a)]);
        append_u8_array(source, ("kAlpha" + std::to_string(a)).c_str(), alphas[static_cast<std::size_t>(a)]);
    }
    source += "}  // namespace\n\n";
    source += "const std::uint8_t* rgb(int angle) {\n";
    source += "    static const std::uint8_t* const kTable[kAngles] = {";
    for (int a = 0; a < kAngles; ++a) source += std::string(a ? ", " : "") + "kRgb" + std::to_string(a);
    source += "};\n    return kTable[((angle % kAngles) + kAngles) % kAngles];\n}\n\n";
    source += "const std::uint8_t* alpha(int angle) {\n";
    source += "    static const std::uint8_t* const kTable[kAngles] = {";
    for (int a = 0; a < kAngles; ++a) source += std::string(a ? ", " : "") + "kAlpha" + std::to_string(a);
    source += "};\n    return kTable[((angle % kAngles) + kAngles) % kAngles];\n}\n\n";
    source += "}  // namespace agent::glasses::archery_assets\n";
    if (!write_file(out_dir + "/archery_assets.cpp", source)) {
        std::perror("source");
        return 1;
    }
    std::printf("wrote %s/archery_assets.{hpp,cpp}: %d angles, %dx%d (%zu RGB bytes each)\n",
                out_dir.c_str(), kAngles, kSpriteW, kSpriteH, rgbs[0].size());
    return 0;
}
