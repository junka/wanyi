// Bakes the archery game's target sprite: a stylized semi-realistic anime
// zombie rendered offline into a set of yaw-angle images with an alpha plane
// (docs/glasses-sim.md, "准 3D 立绘"). The simulator draws the result as a
// pre-rendered sprite, so the look is 3D (real normals, occlusion by depth,
// cast shadows, cel-shaded anime lighting) but the cost at run time is one
// scaled image blit. Nothing here ships in the simulator: this is the asset
// pipeline, run by hand when the model or its shading changes, and its output
// (sim/glasses/archery_assets.{hpp,cpp}) is committed.
//
//   bake_sprite [--out DIR] [--preview DIR]
//
// The model is built from two analytic primitives -- round cones (tapered
// capsules: limbs, fingers, hair strands) and oriented ellipsoids (head,
// torso, cloth panels, boots) -- so ray intersection is exact and fast with
// no mesh or library. Each primitive carries a material; the materials are
// shaded with a toon ramp (a crisp shadow terminator, cool shadow tint),
// cast shadows and ambient occlusion from the real geometry, a back-light rim
// and material highlights (the anime hair shine, metal glint). The face is
// painted procedurally on the head surface: big anime eyes with an iris
// gradient, pupil and highlights, eyelashes, brows, nose and mouth.
//
// Scaling note (docs/ui-boundaries.md): one image widget may hold at most
// kWidgetImageCap = 65536 RGB bytes, which bounds a sprite at ~21845 pixels.
// 120 x 168 = 20160 pixels (60480 RGB bytes) fills the budget, and the alpha
// plane is a separate buffer (20160 bytes).

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kSpriteW = 120;
constexpr int kSpriteH = 168;
constexpr int kAngles = 12;  // one per 30 degrees of yaw

constexpr float kPi = 3.14159265358979f;

// ---------------------------------------------------------------------------
// Math

struct Vec3 {
    float x = 0, y = 0, z = 0;
};
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a) { return {-a.x, -a.y, -a.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
float length(Vec3 a) { return std::sqrt(dot(a, a)); }
Vec3 normalize(Vec3 a) {
    const float l = length(a);
    return l > 1e-8f ? a * (1.0f / l) : Vec3{0, 0, 0};
}
float clampf(float v, float lo, float hi) { return std::clamp(v, lo, hi); }
Vec3 mix3(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }
float smoothstep(float e0, float e1, float x) {
    const float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

struct Basis {
    Vec3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
};
Vec3 to_world(const Basis& b, Vec3 v) { return b.x * v.x + b.y * v.y + b.z * v.z; }
Vec3 to_local(const Basis& b, Vec3 v) { return {dot(b.x, v), dot(b.y, v), dot(b.z, v)}; }

Vec3 rotate_euler(Vec3 v, float yaw, float pitch, float roll) {
    // Roll about z, pitch about x, yaw about y.
    float c = std::cos(roll), s = std::sin(roll);
    v = {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
    c = std::cos(pitch), s = std::sin(pitch);
    v = {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
    c = std::cos(yaw), s = std::sin(yaw);
    v = {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
    return v;
}
Basis basis_euler(float yaw_deg, float pitch_deg, float roll_deg) {
    const float k = kPi / 180.0f;
    Basis b;
    b.x = rotate_euler({1, 0, 0}, yaw_deg * k, pitch_deg * k, roll_deg * k);
    b.y = rotate_euler({0, 1, 0}, yaw_deg * k, pitch_deg * k, roll_deg * k);
    b.z = rotate_euler({0, 0, 1}, yaw_deg * k, pitch_deg * k, roll_deg * k);
    return b;
}
// Local y along `along`, local x across (from a side hint), local z out of
// the panel. Used for cloth panels and flattened forms.
Basis basis_along(Vec3 along, Vec3 side_hint) {
    Basis b;
    b.y = normalize(along);
    Vec3 x = cross(side_hint, b.y);
    if (length(x) < 1e-4f) x = cross(Vec3{1, 0, 0}, b.y);
    if (length(x) < 1e-4f) x = cross(Vec3{0, 1, 0}, b.y);
    b.x = normalize(x);
    b.z = cross(b.x, b.y);
    return b;
}

// ---------------------------------------------------------------------------
// Deterministic hashing (jitter for soft shadows and ambient occlusion)

inline std::uint32_t hash_u32(std::uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
float hash01(std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    const std::uint32_t h = hash_u32(a * 73856093u ^ b * 19349663u ^ c * 83492791u);
    return static_cast<float>(h & 0xffffffu) / 16777215.0f;
}

// ---------------------------------------------------------------------------
// Geometry primitives

enum class Mat : std::uint8_t { skin, hair, cloth, trim, leather, metal, bandage };

enum class PType : std::uint8_t { cone, ellipsoid };

struct Prim {
    PType type = PType::cone;
    // cone: a, b, ra, rb.  ellipsoid: c, basis, radii.
    Vec3 a{}, b{}, c{};
    float ra = 0, rb = 0;
    Basis basis{};
    Vec3 radii{1, 1, 1};
    Mat mat = Mat::skin;
    bool face = false;  // head skin: carries the painted anime face
    Vec3 bcenter{};
    float bradius = 0;
};

struct Hit {
    bool hit = false;
    float t = 1e30f;
    Vec3 p{}, n{};
    const Prim* prim = nullptr;
};

// Exact ray / oriented ellipsoid: scale the ray into the unit sphere.
bool intersect_ellipsoid(const Vec3& ro, const Vec3& rd, const Prim& p, float& t_out) {
    const Vec3 o = to_local(p.basis, ro - p.c);
    const Vec3 d = to_local(p.basis, rd);
    const Vec3 os{o.x / p.radii.x, o.y / p.radii.y, o.z / p.radii.z};
    const Vec3 ds{d.x / p.radii.x, d.y / p.radii.y, d.z / p.radii.z};
    const float a = dot(ds, ds);
    const float b = dot(os, ds);
    const float c = dot(os, os) - 1.0f;
    const float disc = b * b - a * c;
    if (disc < 0.0f) return false;
    const float t = (-b - std::sqrt(disc)) / a;
    if (t <= 0.0f) return false;
    t_out = t;
    return true;
}

Vec3 ellipsoid_normal(const Prim& p, Vec3 world_p) {
    const Vec3 l = to_local(p.basis, world_p - p.c);
    const Vec3 n{l.x / (p.radii.x * p.radii.x), l.y / (p.radii.y * p.radii.y),
                 l.z / (p.radii.z * p.radii.z)};
    return normalize(to_world(p.basis, n));
}
Vec3 cone_normal(const Prim& p, Vec3 world_p) {
    const Vec3 ba = p.b - p.a;
    const float m0 = dot(ba, ba);
    const float s = m0 > 1e-10f ? clampf(dot(world_p - p.a, ba) / m0, 0.0f, 1.0f) : 0.0f;
    const Vec3 axis = p.a + ba * s;
    return normalize(world_p - axis);
}

// Bounding-sphere rejection shared by the primary and secondary rays.
inline bool bound_miss(const Prim& p, const Vec3& ro, const Vec3& rd) {
    const Vec3 oc = p.bcenter - ro;
    const float tc = dot(oc, rd);
    const float d2 = dot(oc, oc) - tc * tc;
    const float r2 = p.bradius * p.bradius;
    return d2 > r2 || tc + p.bradius < 0.0f;
}

// The cone intersection needs the distance as well; keep a single routine
// that both tests and returns it.
bool cone_hit(const Vec3& ro, const Vec3& rd, const Prim& p, float& t_out) {
    const Vec3 ba = p.b - p.a;
    const Vec3 oa = ro - p.a;
    const Vec3 ob = ro - p.b;
    const float rr = p.ra - p.rb;
    const float m0 = dot(ba, ba);
    const float m1 = dot(ba, oa);
    const float m2 = dot(ba, rd);
    const float m3 = dot(rd, oa);
    const float m5 = dot(oa, oa);
    const float m6 = dot(ob, rd);
    const float m7 = dot(ob, ob);
    const float d2 = m0 - rr * rr;
    const float k2 = d2 - m2 * m2;
    float best = 1e30f;
    if (std::fabs(k2) > 1e-8f) {
        const float k1 = d2 * m3 - m1 * m2 + m2 * rr * p.ra;
        const float k0 = d2 * m5 - m1 * m1 + m1 * rr * p.ra * 2.0f - m0 * p.ra * p.ra;
        const float h = k1 * k1 - k0 * k2;
        if (h >= 0.0f) {
            const float t = (-std::sqrt(h) - k1) / k2;
            const float y = m1 - p.ra * rr + t * m2;
            if (t > 0.0f && y > 0.0f && y < d2) best = t;
        }
    }
    if (best > 1e29f) {
        const float h1 = m3 * m3 - m5 + p.ra * p.ra;
        if (h1 > 0.0f) {
            const float t = -m3 - std::sqrt(h1);
            if (t > 0.0f) best = std::min(best, t);
        }
        const float h2 = m6 * m6 - m7 + p.rb * p.rb;
        if (h2 > 0.0f) {
            const float t = -m6 - std::sqrt(h2);
            if (t > 0.0f) best = std::min(best, t);
        }
    }
    if (best > 1e29f) return false;
    t_out = best;
    return true;
}

using Scene = std::vector<Prim>;

// Nearest hit over the whole scene (primary ray).
bool trace(const Scene& scene, const Vec3& ro, const Vec3& rd, Hit& h) {
    h.hit = false;
    h.t = 1e30f;
    for (const Prim& p : scene) {
        if (bound_miss(p, ro, rd)) continue;
        float t = 0.0f;
        Vec3 n;
        if (p.type == PType::cone) {
            if (!cone_hit(ro, rd, p, t)) continue;
            n = cone_normal(p, ro + rd * t);
        } else {
            if (!intersect_ellipsoid(ro, rd, p, t)) continue;
            n = ellipsoid_normal(p, ro + rd * t);
        }
        if (t < h.t) {
            h.hit = true;
            h.t = t;
            h.p = ro + rd * t;
            h.n = n;
            h.prim = &p;
        }
    }
    return h.hit;
}

// Any hit within tmax (shadow and occlusion rays): exits on the first one.
bool occluded(const Scene& scene, const Vec3& ro, const Vec3& rd, float tmax) {
    for (const Prim& p : scene) {
        if (bound_miss(p, ro, rd)) continue;
        float t = 0.0f;
        if (p.type == PType::cone) {
            if (!cone_hit(ro, rd, p, t)) continue;
        } else {
            if (!intersect_ellipsoid(ro, rd, p, t)) continue;
        }
        if (t > 1e-4f && t < tmax) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Model

struct Frame {
    Vec3 c;
    Basis b;
    float rx = 0, ry = 0, rz = 0;
};
Vec3 hpoint(const Frame& f, float u, float v, float w) {
    return f.c + f.b.x * (u * f.rx) + f.b.y * (v * f.ry) + f.b.z * (w * f.rz);
}

struct Builder {
    Scene prims;

    void cone(Vec3 a, Vec3 b, float ra, float rb, Mat m, bool face = false) {
        Prim p;
        p.type = PType::cone;
        p.a = a;
        p.b = b;
        p.ra = ra;
        p.rb = rb;
        p.mat = m;
        p.face = face;
        p.bcenter = (a + b) * 0.5f;
        p.bradius = length(b - a) * 0.5f + std::max(ra, rb);
        prims.push_back(p);
    }
    void ell(Vec3 c, float rx, float ry, float rz, Mat m, const Basis& b = Basis{},
             bool face = false) {
        Prim p;
        p.type = PType::ellipsoid;
        p.c = c;
        p.basis = b;
        p.radii = {rx, ry, rz};
        p.mat = m;
        p.face = face;
        p.bcenter = c;
        p.bradius = std::max({rx, ry, rz});
        prims.push_back(p);
    }
    // An ellipsoid whose local y runs along `along`, x is the side, z the
    // thickness; used for cloth panels.
    void ell_dir(Vec3 c, Vec3 along, float r_along, float r_side, float r_thick, Mat m,
                 Vec3 side_hint = {0, 0, 1}) {
        ell(c, r_side, r_along, r_thick, m, basis_along(along, side_hint));
    }
    void strand(const std::vector<Vec3>& pts, const std::vector<float>& radii, Mat m) {
        for (std::size_t i = 0; i + 1 < pts.size() && i + 1 < radii.size(); ++i) {
            cone(pts[i], pts[i + 1], radii[i], radii[i + 1], m);
        }
    }
};

Vec3 mix_pt(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }

// The head's centre, orientation and radii: shared by the model builder (which
// places the jaw, nose, hair relative to it) and the shader (which paints the
// face on the head surface in the same frame).
Frame head_frame() {
    return Frame{Vec3{0.0f, 1.60f, 0.035f}, basis_euler(8.0f, 5.0f, 6.0f), 0.112f, 0.132f, 0.116f};
}

// A hand at the end of a forearm (elbow -> wrist): a palm and five fingers
// (thumb + four), slightly clawed -- the zombie reaching forward.
void add_hand(Builder& b, Vec3 wrist, Vec3 elbow, float mirror) {
    const Vec3 dir = normalize(wrist - elbow);
    const Basis hb = basis_along(dir, Vec3{0, 1, 0});
    const Vec3 palm = wrist + dir * 0.045f;
    b.ell(palm, 0.040f, 0.054f, 0.023f, Mat::skin, hb);
    const float offs[4] = {-0.026f, -0.009f, 0.008f, 0.024f};
    const float lens[4] = {0.068f, 0.078f, 0.074f, 0.060f};
    for (int i = 0; i < 4; ++i) {
        const float o = offs[i] * mirror;
        const Vec3 base = palm + dir * 0.034f + hb.x * o + hb.y * (0.0f);
        const Vec3 d1 = normalize(dir + hb.x * (o * 0.9f) + hb.z * 0.18f);
        const Vec3 p1 = base + d1 * (lens[i] * 0.42f);
        const Vec3 d2 = normalize(dir + hb.x * (o * 0.5f) + hb.z * 0.45f);
        const Vec3 p2 = p1 + d2 * (lens[i] * 0.33f);
        const Vec3 d3 = normalize(dir + hb.z * 0.70f);
        const Vec3 p3 = p2 + d3 * (lens[i] * 0.27f);
        b.cone(base, p1, 0.0120f, 0.0105f, Mat::skin);
        b.cone(p1, p2, 0.0105f, 0.0088f, Mat::skin);
        b.cone(p2, p3, 0.0088f, 0.0064f, Mat::skin);
    }
    // Thumb: off the side, angled out.
    const Vec3 tb = palm - hb.x * (0.030f * mirror) + dir * 0.006f;
    const Vec3 td1 = normalize(-hb.x * (0.75f * mirror) + dir * 0.45f + hb.z * 0.15f);
    const Vec3 tp1 = tb + td1 * 0.032f;
    const Vec3 td2 = normalize(-hb.x * (0.45f * mirror) + dir * 0.65f + hb.z * 0.40f);
    const Vec3 tp2 = tp1 + td2 * 0.028f;
    b.cone(tb, tp1, 0.0125f, 0.0105f, Mat::skin);
    b.cone(tp1, tp2, 0.0105f, 0.0075f, Mat::skin);
}

Scene build_model() {
    using M = Mat;
    Builder b;
    const Frame head = head_frame();
    const auto H = [&](float u, float v, float w) { return hpoint(head, u, v, w); };

    // ---- Head ----
    b.ell(head.c, head.rx, head.ry, head.rz, M::skin, head.b, true);
    // Tapered jaw / chin, and soft cheeks that round out the anime face.
    b.ell(H(0.0f, -0.66f, 0.34f), 0.052f, 0.056f, 0.070f, M::skin, head.b, true);
    b.ell(H(-0.44f, -0.28f, 0.62f), 0.036f, 0.042f, 0.040f, M::skin, head.b, true);
    b.ell(H(0.44f, -0.28f, 0.62f), 0.036f, 0.042f, 0.040f, M::skin, head.b, true);
    // Small nose.
    b.ell(H(0.0f, -0.14f, 0.99f), 0.015f, 0.026f, 0.024f, M::skin, head.b);
    // Neck.
    b.cone({0.0f, 1.450f, 0.002f}, H(0.0f, -1.05f, -0.08f), 0.045f, 0.040f, M::skin);

    // ---- Hair ----
    // Cap over the skull top and back (the face protrudes in front of it).
    b.ell(H(0.0f, 0.18f, -0.28f), 0.120f, 0.122f, 0.116f, M::hair, head.b);
    // The fringe: a solid swept mass covering the forehead, with pointed
    // strand tips below it (individual tubes alone read as ropes).
    b.ell(H(0.0f, 0.72f, 0.80f), 0.108f, 0.048f, 0.030f, M::hair, head.b);
    b.strand({H(-0.66f, 0.96f, 0.46f), H(-0.86f, 0.56f, 0.68f), H(-0.94f, 0.18f, 0.60f)},
             {0.030f, 0.022f, 0.006f}, M::hair);
    b.strand({H(-0.40f, 0.98f, 0.54f), H(-0.50f, 0.60f, 0.94f), H(-0.54f, 0.32f, 0.98f)},
             {0.028f, 0.020f, 0.006f}, M::hair);
    b.strand({H(-0.14f, 1.00f, 0.54f), H(-0.18f, 0.62f, 1.00f), H(-0.20f, 0.34f, 1.02f)},
             {0.028f, 0.020f, 0.006f}, M::hair);
    b.strand({H(0.12f, 1.00f, 0.54f), H(0.10f, 0.60f, 1.02f), H(0.06f, 0.30f, 1.04f)},
             {0.028f, 0.020f, 0.006f}, M::hair);
    b.strand({H(0.40f, 0.98f, 0.54f), H(0.50f, 0.58f, 0.94f), H(0.56f, 0.28f, 0.96f)},
             {0.028f, 0.020f, 0.006f}, M::hair);
    b.strand({H(0.66f, 0.96f, 0.46f), H(0.86f, 0.56f, 0.68f), H(0.94f, 0.16f, 0.60f)},
             {0.030f, 0.022f, 0.006f}, M::hair);
    // Side locks in front of the ears, falling past the jaw.
    b.strand({H(-0.98f, 0.50f, 0.24f), H(-1.08f, -0.10f, 0.36f), H(-1.10f, -0.72f, 0.36f)},
             {0.034f, 0.028f, 0.007f}, M::hair);
    b.strand({H(0.98f, 0.50f, 0.24f), H(1.08f, -0.10f, 0.36f), H(1.10f, -0.72f, 0.36f)},
             {0.034f, 0.028f, 0.007f}, M::hair);
    // Long hair curtain: a broad mass down the back from the crown to the
    // waist, with strand ridges over it.
    b.ell({0.0f, 1.22f, -0.105f}, 0.118f, 0.320f, 0.052f, M::hair, basis_euler(0, 4, 0));
    b.ell({0.0f, 0.95f, -0.155f}, 0.095f, 0.180f, 0.034f, M::hair, basis_euler(0, 7, 0));
    // Long side locks framing the face, down to the chest.
    b.strand({H(-0.90f, 0.36f, 0.28f), H(-1.06f, -0.42f, 0.34f), H(-1.10f, -1.32f, 0.30f),
              H(-1.12f, -2.10f, 0.20f)},
             {0.036f, 0.030f, 0.022f, 0.008f}, M::hair);
    b.strand({H(0.90f, 0.36f, 0.28f), H(1.06f, -0.42f, 0.34f), H(1.10f, -1.32f, 0.30f),
              H(1.12f, -2.10f, 0.20f)},
             {0.036f, 0.030f, 0.022f, 0.008f}, M::hair);
    // Long back hair: strand ridges over the curtain, tips trailing at the
    // hem so the silhouette is not a smooth slab.
    b.strand({{-0.085f, 1.43f, -0.085f}, {-0.115f, 1.22f, -0.150f}, {-0.135f, 1.00f, -0.180f},
              {-0.145f, 0.80f, -0.165f}},
             {0.034f, 0.030f, 0.024f, 0.007f}, M::hair);
    b.strand({{-0.040f, 1.46f, -0.078f}, {-0.055f, 1.20f, -0.165f}, {-0.065f, 0.95f, -0.205f},
              {-0.055f, 0.72f, -0.185f}},
             {0.034f, 0.030f, 0.024f, 0.007f}, M::hair);
    b.strand({{0.030f, 1.46f, -0.078f}, {0.020f, 1.22f, -0.168f}, {0.020f, 0.98f, -0.208f},
              {0.030f, 0.74f, -0.192f}},
             {0.034f, 0.030f, 0.024f, 0.007f}, M::hair);
    b.strand({{0.075f, 1.43f, -0.088f}, {0.100f, 1.22f, -0.150f}, {0.120f, 1.02f, -0.183f},
              {0.135f, 0.84f, -0.166f}},
             {0.034f, 0.030f, 0.024f, 0.007f}, M::hair);
    b.strand({{-0.09f, 1.49f, -0.05f}, {-0.14f, 1.32f, -0.10f}, {-0.17f, 1.15f, -0.125f}},
             {0.030f, 0.026f, 0.008f}, M::hair);
    b.strand({{0.09f, 1.49f, -0.05f}, {0.14f, 1.32f, -0.10f}, {0.17f, 1.14f, -0.12f}},
             {0.030f, 0.026f, 0.008f}, M::hair);
    // A crimson ribbon tied on the side of the head.
    {
        const Vec3 ribbon = H(0.98f, 0.44f, -0.16f);
        b.ell(ribbon + Vec3{0.036f, 0.026f, 0.010f}, 0.046f, 0.028f, 0.012f, M::trim,
              basis_euler(20, 0, 35));
        b.ell(ribbon + Vec3{0.056f, -0.014f, 0.005f}, 0.046f, 0.028f, 0.012f, M::trim,
              basis_euler(20, 0, -35));
        b.ell(ribbon, 0.022f, 0.022f, 0.018f, M::trim);
        b.strand({ribbon + Vec3{0.010f, -0.012f, 0.0f}, ribbon + Vec3{0.036f, -0.12f, 0.01f},
                  ribbon + Vec3{0.026f, -0.23f, 0.02f}},
                 {0.018f, 0.014f, 0.006f}, M::trim);
        b.strand({ribbon + Vec3{-0.006f, -0.015f, -0.005f}, ribbon + Vec3{-0.02f, -0.13f, 0.0f},
                  ribbon + Vec3{-0.04f, -0.21f, 0.01f}},
                 {0.016f, 0.012f, 0.005f}, M::trim);
    }

    // ---- Torso: a dark, tattered robe ----
    b.ell({0.0f, 1.315f, 0.015f}, 0.128f, 0.150f, 0.095f, M::cloth);
    b.ell({0.0f, 1.105f, 0.015f}, 0.096f, 0.100f, 0.076f, M::cloth);
    b.ell({0.0f, 0.985f, 0.010f}, 0.132f, 0.105f, 0.098f, M::cloth);
    b.cone({-0.105f, 1.405f, 0.0f}, {0.105f, 1.405f, 0.0f}, 0.062f, 0.062f, M::cloth);
    // A light scarf wrapped round the neck, crossed lapels and a collar
    // behind the neck.
    b.ell({0.0f, 1.450f, 0.020f}, 0.054f, 0.030f, 0.042f, M::bandage);
    b.strand({{-0.090f, 1.470f, 0.050f}, {-0.035f, 1.33f, 0.108f}, {0.005f, 1.16f, 0.092f}},
             {0.028f, 0.024f, 0.018f}, M::trim);
    b.strand({{0.090f, 1.470f, 0.050f}, {0.040f, 1.34f, 0.110f}, {-0.005f, 1.20f, 0.098f}},
             {0.028f, 0.024f, 0.018f}, M::cloth);
    b.ell({0.0f, 1.472f, -0.020f}, 0.085f, 0.035f, 0.065f, M::cloth);
    // Robe skirt: a flaring drop from the sash to just above the knees, with
    // a few raised fold ridges (same cloth, so they only catch the light) and
    // ragged strips trailing off the hem.
    b.cone({0.0f, 1.055f, 0.008f}, {0.0f, 0.640f, 0.026f}, 0.124f, 0.176f, M::cloth);
    const auto fold = [&](float phi_deg, float len, float swirl_deg, float width, float thick,
                          Mat m) {
        const float phi = phi_deg * kPi / 180.0f;
        const float sw = swirl_deg * kPi / 180.0f;
        constexpr int kSeg = 3;
        for (int i = 0; i < kSeg; ++i) {
            const auto at = [&](float t) {
                const float a = phi + sw * t * t;
                const float r = 0.124f + 0.060f * std::pow(t, 1.15f);
                const float y = 1.05f - len * t;
                return Vec3{std::sin(a) * r, y, std::cos(a) * r * 0.96f + 0.014f};
            };
            const float t = (static_cast<float>(i) + 0.5f) / kSeg;
            const float t2 = std::min(1.0f, t + 0.16f);
            const Vec3 c = at(t);
            const Vec3 along = at(t2) - c;
            const Vec3 radial{std::sin(phi + sw * t * t), 0.0f, std::cos(phi + sw * t * t)};
            const float w = width * (1.0f - 0.15f * t * t);
            b.ell_dir(c, along, len / (2.0f * kSeg) * 1.06f, w, thick, m, radial);
        }
    };
    fold(-34.0f, 0.36f, 8.0f, 0.034f, 0.016f, M::cloth);
    fold(34.0f, 0.36f, -8.0f, 0.034f, 0.016f, M::cloth);
    fold(-90.0f, 0.39f, 5.0f, 0.038f, 0.016f, M::cloth);
    fold(90.0f, 0.39f, -5.0f, 0.038f, 0.016f, M::cloth);
    fold(136.0f, 0.42f, -4.0f, 0.040f, 0.016f, M::cloth);
    fold(-136.0f, 0.42f, 4.0f, 0.040f, 0.016f, M::cloth);
    fold(180.0f, 0.44f, 0.0f, 0.050f, 0.016f, M::cloth);
    // A crimson sash: a belt round the waist and a knot with two tails at the
    // front-left hip.
    b.ell({0.0f, 1.048f, 0.014f}, 0.112f, 0.030f, 0.092f, M::trim);
    b.ell({-0.045f, 1.036f, 0.104f}, 0.032f, 0.028f, 0.024f, M::trim);
    b.strand({{-0.045f, 1.024f, 0.108f}, {-0.068f, 0.93f, 0.130f}, {-0.060f, 0.83f, 0.118f}},
             {0.019f, 0.016f, 0.006f}, M::trim);
    b.strand({{-0.030f, 1.030f, 0.110f}, {-0.024f, 0.95f, 0.136f}, {-0.016f, 0.87f, 0.122f}},
             {0.015f, 0.013f, 0.005f}, M::trim);
    // A thin light hem band along the bottom edge of the robe.
    b.ell({0.0f, 0.660f, 0.024f}, 0.166f, 0.016f, 0.160f, M::bandage);
    // Ragged strips trailing below the hem.
    const auto rag = [&](float phi_deg, float len, float r0) {
        const float phi = phi_deg * kPi / 180.0f;
        const Vec3 p0{std::sin(phi) * 0.160f, 0.646f, std::cos(phi) * 0.160f + 0.02f};
        const Vec3 p1{std::sin(phi + 0.04f) * 0.172f, 0.646f - len * 0.55f,
                      std::cos(phi + 0.04f) * 0.172f + 0.02f};
        const Vec3 p2{std::sin(phi + 0.10f) * 0.178f, 0.646f - len,
                      std::cos(phi + 0.10f) * 0.178f + 0.02f};
        b.strand({p0, p1, p2}, {r0, r0 * 0.7f, 0.005f}, M::cloth);
    };
    rag(-55.0f, 0.12f, 0.018f);
    rag(-110.0f, 0.14f, 0.016f);
    rag(155.0f, 0.15f, 0.018f);
    rag(105.0f, 0.12f, 0.016f);
    rag(55.0f, 0.11f, 0.016f);
    rag(-155.0f, 0.13f, 0.016f);

    // A small layered metal pauldron on the character's right shoulder.
    b.ell({-0.186f, 1.440f, 0.010f}, 0.056f, 0.034f, 0.066f, M::metal, basis_euler(0, 0, -26));
    b.ell({-0.204f, 1.410f, 0.010f}, 0.050f, 0.030f, 0.060f, M::metal, basis_euler(0, 0, -38));
    b.ell({-0.216f, 1.376f, 0.010f}, 0.042f, 0.026f, 0.052f, M::metal, basis_euler(0, 0, -50));

    // ---- Arms (both reaching forward, the left one lower) ----
    const Vec3 rS{-0.152f, 1.395f, 0.0f};
    const Vec3 rE{-0.195f, 1.305f, 0.150f};
    const Vec3 rW{-0.175f, 1.250f, 0.360f};
    b.cone(rS, rE, 0.044f, 0.036f, M::skin);
    b.cone(rE, rW, 0.035f, 0.026f, M::skin);
    b.cone(rS + Vec3{-0.010f, 0.005f, 0.005f}, mix_pt(rS, rE, 0.55f), 0.062f, 0.076f, M::cloth);
    b.cone(mix_pt(rE, rW, 0.22f), mix_pt(rE, rW, 0.88f), 0.039f, 0.031f, M::leather);
    add_hand(b, rW, rE, 1.0f);

    const Vec3 lS{0.152f, 1.395f, 0.0f};
    const Vec3 lE{0.195f, 1.240f, 0.135f};
    const Vec3 lW{0.175f, 1.130f, 0.335f};
    b.cone(lS, lE, 0.044f, 0.036f, M::skin);
    b.cone(lE, lW, 0.035f, 0.026f, M::skin);
    b.cone(lS + Vec3{0.008f, 0.004f, 0.0f}, mix_pt(lS, lE, 0.72f), 0.068f, 0.084f, M::cloth);
    b.cone(mix_pt(lE, lW, 0.15f), mix_pt(lE, lW, 0.72f), 0.038f, 0.031f, M::bandage);
    add_hand(b, lW, lE, -1.0f);

    // ---- Legs: a forward stride, bare thighs and tall leather boots ----
    const auto leg = [&](Vec3 hip, Vec3 knee, Vec3 ankle, Vec3 toe) {
        b.cone(hip, knee, 0.060f, 0.050f, M::skin);
        b.cone(knee, mix_pt(knee, ankle, 0.04f), 0.053f, 0.050f, M::skin);
        b.cone(mix_pt(knee, ankle, 0.02f), mix_pt(knee, ankle, 0.93f), 0.060f, 0.043f,
               M::leather);
        // Folded boot cuff.
        b.ell(mix_pt(knee, ankle, 0.02f), 0.064f, 0.032f, 0.064f, M::leather);
        // Boot foot and toe cap.
        b.cone(ankle, mix_pt(ankle, toe, 0.55f), 0.046f, 0.038f, M::leather);
        b.ell(mix_pt(ankle, toe, 0.72f), 0.039f, 0.033f, 0.050f, M::leather,
              basis_along(toe - ankle, Vec3{0, 1, 0}));
    };
    leg({-0.064f, 0.930f, 0.005f}, {-0.086f, 0.550f, 0.130f}, {-0.094f, 0.130f, 0.090f},
        {-0.094f, 0.048f, 0.235f});
    leg({0.064f, 0.930f, 0.005f}, {0.086f, 0.550f, -0.045f}, {0.096f, 0.130f, -0.075f},
        {0.096f, 0.048f, 0.055f});

    return b.prims;
}

// ---------------------------------------------------------------------------
// Anime face painting (head-local normalised coordinates, u right, v up)

struct Surface {
    Vec3 color;
    float emit = 0.0f;  // 0..1: part of the surface that ignores lighting (highlights)
};

Vec3 skin_base() { return Vec3{0.60f, 0.67f, 0.70f}; }

// Paints the face over `base` at head-local (u, v).
Surface paint_face(Vec3 base, float u, float v) {
    Surface s{base, 0.0f};
    const Vec3 ink{0.06f, 0.045f, 0.085f};

    // Under-eye shade (undead, tired): a soft cool ellipse around each eye.
    for (float sg : {-1.0f, 1.0f}) {
        const float ex = (u - sg * 0.40f) / 0.35f;
        const float ey = (v - 0.00f) / 0.38f;
        const float d = std::sqrt(ex * ex + ey * ey);
        const float w = smoothstep(1.15f, 0.55f, d) * 0.30f;
        s.color = mix3(s.color, Vec3{0.42f, 0.38f, 0.58f}, w);
    }

    // Eyes.
    for (float sg : {-1.0f, 1.0f}) {
        const float cx = sg * 0.40f;
        const float ex = u - cx;
        const float ey = v - 0.02f;
        // Slight slant: the outer corner is higher.
        const float ang = sg * 0.12f;
        const float ca = std::cos(ang), sa = std::sin(ang);
        const float lx = ex * ca + ey * sa;
        const float ly = -ex * sa + ey * ca;
        const float er = std::sqrt((lx * lx) / (0.315f * 0.315f) + (ly * ly) / (0.355f * 0.355f));
        if (er < 1.12f) {
            // Sclera with a shaded upper lid.
            const float lid = smoothstep(-0.02f, 0.24f, ly);
            const Vec3 sclera = mix3(Vec3{0.94f, 0.95f, 0.95f}, Vec3{0.66f, 0.70f, 0.82f}, lid);
            const float eye_mask = smoothstep(1.0f, 0.92f, er);
            s.color = mix3(s.color, sclera, eye_mask);
            // Iris: crimson into amber, darker rim, pupil.
            const float ix = lx + sg * 0.015f;
            const float iy = ly + 0.015f;
            const float ri = std::sqrt(ix * ix + iy * iy);
            if (ri < 0.225f) {
                const float t = clampf((iy + 0.225f) / 0.450f, 0.0f, 1.0f);
                Vec3 iris = mix3(Vec3{0.72f, 0.10f, 0.10f}, Vec3{1.00f, 0.58f, 0.16f}, t);
                iris = mix3(iris, Vec3{0.28f, 0.03f, 0.06f}, smoothstep(0.168f, 0.220f, ri));
                const float im = smoothstep(0.225f, 0.214f, ri) * eye_mask;
                s.color = mix3(s.color, iris, im);
                s.emit = std::max(s.emit, im * 0.55f);
                // Pupil.
                const float pr = std::sqrt((ix * ix) / (0.072f * 0.072f) +
                                           (iy * iy) / (0.100f * 0.100f));
                const float pm = smoothstep(1.05f, 0.90f, pr) * eye_mask;
                s.color = mix3(s.color, Vec3{0.05f, 0.015f, 0.03f}, pm);
                s.emit = std::max(s.emit, pm * 0.5f);
            }
            // Highlights (both eyes lit from the same upper-left).
            const float h1 = (ex + 0.078f) * (ex + 0.078f) + (ey - 0.092f) * (ey - 0.092f);
            const float h1m = smoothstep(0.080f * 0.080f, 0.052f * 0.052f, h1);
            s.color = mix3(s.color, Vec3{1.0f, 1.0f, 1.0f}, h1m);
            s.emit = std::max(s.emit, h1m * 0.95f);
            const float h2 = (ex - 0.068f) * (ex - 0.068f) + (ey + 0.088f) * (ey + 0.088f);
            const float h2m = smoothstep(0.038f * 0.038f, 0.022f * 0.022f, h2);
            s.color = mix3(s.color, Vec3{0.92f, 0.98f, 1.0f}, h2m);
            s.emit = std::max(s.emit, h2m * 0.85f);
            // Upper lash: a thick dark arc along the top of the eye, with a wing.
            const float lash_top = ly > 0.02f ? 1.0f : 0.0f;
            const float lash = smoothstep(0.86f, 0.93f, er) * smoothstep(1.12f, 1.04f, er) *
                               lash_top;
            s.color = mix3(s.color, ink, lash);
            s.emit = std::max(s.emit, lash * 0.35f);
            // Wing at the outer corner.
            const float wx = ex - sg * 0.24f;
            const float wy = ey - 0.03f;
            const float wing = smoothstep(0.030f, 0.010f, std::fabs(wy - sg * wx * 0.35f)) *
                               smoothstep(0.10f, 0.02f, wx * sg) * (wx * sg > 0.0f ? 1.0f : 0.0f);
            s.color = mix3(s.color, ink, wing * 0.9f);
        }
        // Eyebrow: a thin arc above the eye.
        const float bx = (u - cx) / 0.25f;
        if (std::fabs(bx) < 1.0f) {
            const float by = 0.400f + 0.045f * (1.0f - bx * bx) + sg * -0.015f * bx;
            const float d = std::fabs(v - by);
            const float thick = 0.026f * std::sqrt(std::max(0.0f, 1.0f - bx * bx));
            const float brow = smoothstep(thick + 0.014f, thick, d) *
                               smoothstep(1.0f, 0.86f, std::fabs(bx));
            s.color = mix3(s.color, ink, brow * 0.85f);
        }
    }

    // Nose: a small shadow mark on the bridge tip.
    {
        const float nx = u / 0.045f;
        const float ny = (v + 0.19f) / 0.032f;
        const float n = smoothstep(1.1f, 0.4f, std::sqrt(nx * nx + ny * ny));
        s.color = mix3(s.color, Vec3{0.46f, 0.48f, 0.54f}, n * 0.45f);
    }
    // Mouth: a small dark, slightly open curve.
    {
        const float mx = u / 0.080f;
        const float my = (v + 0.500f) / 0.030f;
        const float mouth = smoothstep(1.1f, 0.75f, std::sqrt(mx * mx + my * my));
        s.color = mix3(s.color, Vec3{0.24f, 0.07f, 0.10f}, mouth * 0.95f);
        // Lower lip line.
        const float lip = smoothstep(0.030f, 0.010f, std::fabs(v + 0.530f - 0.05f * mx * mx)) *
                          smoothstep(0.9f, 0.5f, std::fabs(mx));
        s.color = mix3(s.color, Vec3{0.56f, 0.40f, 0.44f}, lip * 0.5f);
    }
    return s;
}

// ---------------------------------------------------------------------------
// Shading

struct MaterialDef {
    Vec3 base;
    float spec = 0.0f;    // highlight strength
    float spec_pow = 16.0f;
    float rim = 0.0f;     // rim-light strength
    float hair = 0.0f;    // anime hair highlight (banded)
};

MaterialDef material_def(Mat m) {
    switch (m) {
        case Mat::skin:
            return {skin_base(), 0.10f, 24.0f, 0.38f, 0.0f};
        case Mat::hair:
            return {Vec3{0.115f, 0.105f, 0.205f}, 0.0f, 16.0f, 1.0f, 1.0f};
        case Mat::cloth:
            return {Vec3{0.300f, 0.150f, 0.180f}, 0.0f, 16.0f, 0.75f, 0.0f};
        case Mat::trim:
            return {Vec3{0.760f, 0.080f, 0.105f}, 0.10f, 24.0f, 0.85f, 0.0f};
        case Mat::leather:
            return {Vec3{0.290f, 0.175f, 0.105f}, 0.30f, 14.0f, 0.65f, 0.0f};
        case Mat::metal:
            return {Vec3{0.30f, 0.33f, 0.42f}, 0.70f, 36.0f, 0.55f, 0.0f};
        case Mat::bandage:
            return {Vec3{0.44f, 0.42f, 0.38f}, 0.05f, 16.0f, 0.55f, 0.0f};
    }
    return {Vec3{0.5f, 0.5f, 0.5f}, 0.0f, 16.0f, 0.0f, 0.0f};
}

// Lighting rig. Key from upper front-left, cool back/rim light from behind on
// the right, soft bounce from the camera side.
const Vec3 kKeyDir = normalize(Vec3{-0.48f, 0.76f, 0.52f});
const Vec3 kRimDir = normalize(Vec3{0.58f, 0.32f, -0.74f});
const Vec3 kFillDir = normalize(Vec3{0.15f, 0.05f, 1.0f});

Vec3 shade(const Scene& scene, const Hit& hit, const Vec3& rd, std::uint32_t seed) {
    const Vec3 V = -rd;
    const Vec3 N = hit.n;
    const Mat mat = hit.prim != nullptr ? hit.prim->mat : Mat::skin;
    const MaterialDef md = material_def(mat);

    Vec3 base = md.base;
    float emit = 0.0f;
    if (hit.prim != nullptr && hit.prim->face) {
        const Frame hf = head_frame();
        const Vec3 l = to_local(hf.b, hit.p - hf.c);
        const float u = l.x / hf.rx;
        const float v = l.y / hf.ry;
        const float w = l.z / hf.rz;
        if (w > -0.05f) {
            const Surface s = paint_face(base, u, v);
            base = s.color;
            emit = s.emit;
        }
    }

    // --- Ambient occlusion: a few hemisphere rays against the real geometry.
    float ao = 0.0f;
    {
        Vec3 t, bt;
        const Vec3 up = std::fabs(N.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
        t = normalize(cross(up, N));
        bt = cross(N, t);
        const Vec3 o = hit.p + N * 0.004f;
        const float maxd = 0.22f;
        constexpr int kAoRays = 4;
        for (int i = 0; i < kAoRays; ++i) {
            const float r1 = hash01(seed, static_cast<std::uint32_t>(i), 11u);
            const float r2 = hash01(seed, static_cast<std::uint32_t>(i), 23u);
            const float ang = 2.0f * kPi * r1;
            const float rad = std::sqrt(r2) * 0.85f;
            const Vec3 d = normalize(N * std::sqrt(std::max(0.0f, 1.0f - rad * rad)) +
                                     t * (std::cos(ang) * rad) + bt * (std::sin(ang) * rad));
            // A hit: weight falls off with distance.
            const Prim* hitp = nullptr;
            float best = maxd;
            for (const Prim& p : scene) {
                if (bound_miss(p, o, d)) continue;
                float tt = 0.0f;
                if (p.type == PType::cone) {
                    if (!cone_hit(o, d, p, tt)) continue;
                } else {
                    if (!intersect_ellipsoid(o, d, p, tt)) continue;
                }
                if (tt > 1e-4f && tt < best) {
                    best = tt;
                    hitp = &p;
                }
            }
            if (hitp != nullptr) ao += 1.0f - best / maxd;
        }
        ao /= static_cast<float>(kAoRays);
    }

    // --- Key light visibility: a small cone of shadow rays for a soft edge.
    float shadow = 1.0f;
    {
        Vec3 t, bt;
        const Vec3 up = std::fabs(kKeyDir.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
        t = normalize(cross(up, kKeyDir));
        bt = cross(kKeyDir, t);
        const Vec3 o = hit.p + N * 0.004f;
        constexpr int kShadowRays = 3;
        const float spread = 0.055f;
        int lit = 0;
        for (int i = 0; i < kShadowRays; ++i) {
            const float r1 = hash01(seed, static_cast<std::uint32_t>(i), 41u);
            const float r2 = hash01(seed, static_cast<std::uint32_t>(i), 53u);
            const float ang = 2.0f * kPi * r1;
            const float rad = std::sqrt(r2) * spread;
            const Vec3 d = normalize(kKeyDir + t * (std::cos(ang) * rad) +
                                     bt * (std::sin(ang) * rad));
            if (!occluded(scene, o, d, 3.0f)) ++lit;
        }
        shadow = static_cast<float>(lit) / static_cast<float>(kShadowRays);
    }

    // Cloth folds: a soft vertical striping in the shading (the raised fold
    // geometry breaks the silhouette, this breaks the colour).
    if (mat == Mat::cloth || mat == Mat::trim) {
        const float fold = 0.78f + 0.22f * std::sin(hit.p.x * 56.0f + hit.p.z * 38.0f +
                                                     std::sin(hit.p.y * 9.0f) * 1.4f);
        base = base * (mat == Mat::trim ? 0.92f : 0.82f + 0.18f * fold);
    }

    // --- Toon ramp for the key light: a crisp terminator, cool shadow tint.
    const float ndl = dot(N, kKeyDir);
    const float ndv = clampf(dot(N, V), 0.0f, 1.0f);
    float cel = smoothstep(-0.04f, 0.05f, ndl);
    cel *= 0.25f + 0.75f * shadow;
    // The fill light lifts the shadow side gently; the ambient occlusion
    // darkens crevices (under the hair, inside elbows, between cloth folds).
    const float fill = clampf(dot(N, kFillDir), 0.0f, 1.0f);
    const Vec3 shadow_col = base * Vec3{0.52f, 0.46f, 0.60f} + Vec3{0.016f, 0.018f, 0.030f};
    const Vec3 lit_col = base * (0.88f + 0.20f * clampf(ndl, 0.0f, 1.0f)) +
                         Vec3{0.010f, 0.012f, 0.018f};
    Vec3 col = mix3(shadow_col, lit_col, cel);
    col = col + base * (fill * 0.10f * (1.0f - cel));

    // --- Back light: a bright rim along the silhouette edge.
    const float fres = std::pow(1.0f - ndv, 2.4f);
    const float rim_back = clampf(dot(N, kRimDir) + 0.35f, 0.0f, 1.0f);
    const float rim = fres * rim_back * md.rim;
    const Vec3 rim_col = mix3(Vec3{0.50f, 0.68f, 0.95f}, base * 1.6f, 0.35f);
    col = col + rim_col * (rim * 0.85f);

    // --- Highlights.
    const Vec3 Hh = normalize(kKeyDir + V);
    const float ndh = clampf(dot(N, Hh), 0.0f, 1.0f);
    if (md.hair > 0.0f) {
        // Anime hair shine: a crisp bright band, broken up a little by the
        // strand direction so it reads as gloss rather than a flat spot.
        // A streak pattern from the surface point breaks the shine into
        // strand highlights (a clean ndh band reads as a ring on the crown).
        const float streak = 0.35f +
                             0.65f * std::pow(0.5f + 0.5f * std::sin(hit.p.x * 210.0f + hit.p.z * 120.0f +
                                                                     std::sin(hit.p.y * 60.0f) * 1.3f),
                                              2.0f);
        const float band = smoothstep(0.84f, 0.88f, ndh) * smoothstep(0.97f, 0.93f, ndh);
        const float band2 = smoothstep(0.62f, 0.66f, ndh) * smoothstep(0.72f, 0.68f, ndh);
        const float vis = (0.25f + 0.75f * shadow) * streak;
        col = col + Vec3{0.46f, 0.58f, 0.90f} * (band * 0.48f * vis);
        col = col + Vec3{0.24f, 0.32f, 0.56f} * (band2 * 0.26f * vis);
    } else if (md.spec > 0.0f) {
        const float sp = std::pow(ndh, md.spec_pow) * md.spec * (0.2f + 0.8f * shadow);
        col = col + mix3(Vec3{1, 1, 1}, base * 2.0f, 0.35f) * sp;
    }

    // Ambient occlusion: strongest in shadow, a touch everywhere.
    col = col * (1.0f - 0.55f * ao * (1.0f - 0.45f * cel));

    // Clarify the toon ramp slightly (anime colors stay saturated).
    col = Vec3{clampf(col.x, 0.0f, 1.0f), clampf(col.y, 0.0f, 1.0f), clampf(col.z, 0.0f, 1.0f)};
    if (emit > 0.0f) col = mix3(col, base, emit * 0.85f);
    return col;
}

// ---------------------------------------------------------------------------
// Rendering

struct RenderSettings {
    float half_h = 0.90f;
    float center_y = 0.875f;
    int ss = 3;         // supersampling grid per axis
    int threads = 0;    // 0: hardware concurrency
};

struct PixelBuf {
    std::vector<float> r, g, b;     // summed (pre-divide) colour
    std::vector<float> depth;       // average ray distance
    std::vector<float> nx, ny, nz;  // summed normal
    std::vector<std::uint8_t> cov;  // covered samples
};

void render_angle(int yaw_deg, const Scene& scene, const RenderSettings& settings,
                  std::vector<std::uint8_t>& rgb, std::vector<std::uint8_t>& alpha) {
    const int W = kSpriteW, H = kSpriteH;
    const int SS = settings.ss;
    const int samples = SS * SS;
    PixelBuf pb;
    pb.r.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.g.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.b.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.depth.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.nx.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.ny.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.nz.assign(static_cast<std::size_t>(W) * H, 0.0f);
    pb.cov.assign(static_cast<std::size_t>(W) * H, 0);

    const float yaw = static_cast<float>(yaw_deg) * kPi / 180.0f;
    const float cy = std::cos(yaw), sy = std::sin(yaw);
    const float half_w = settings.half_h * static_cast<float>(W) / static_cast<float>(H);

    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    int nthreads = settings.threads > 0 ? settings.threads : static_cast<int>(hw);
    nthreads = std::clamp(nthreads, 1, H);

    const auto render_rows = [&](int y0, int y1) {
        for (int py = y0; py < y1; ++py) {
            for (int px = 0; px < W; ++px) {
                const std::size_t idx = static_cast<std::size_t>(py) * W + px;
                float sr = 0, sg = 0, sb = 0, sd = 0, snx = 0, sny = 0, snz = 0;
                int covered = 0;
                const std::uint32_t seed_base =
                    static_cast<std::uint32_t>(py) * 73856093u ^
                    static_cast<std::uint32_t>(px) * 19349663u ^
                    static_cast<std::uint32_t>(yaw_deg) * 83492791u;
                for (int syi = 0; syi < SS; ++syi) {
                    for (int sxi = 0; sxi < SS; ++sxi) {
                        const float u =
                            (static_cast<float>(px) +
                             (static_cast<float>(sxi) + 0.5f) / static_cast<float>(SS)) /
                                static_cast<float>(W) -
                            0.5f;
                        const float v =
                            1.0f - (static_cast<float>(py) +
                                    (static_cast<float>(syi) + 0.5f) / static_cast<float>(SS)) /
                                       static_cast<float>(H);
                        const Vec3 ro{u * 2.0f * half_w,
                                      settings.center_y + (v - 0.5f) * 2.0f * settings.half_h,
                                      3.0f};
                        const Vec3 rot_ro{ro.x * cy + ro.z * sy, ro.y, -ro.x * sy + ro.z * cy};
                        const Vec3 rot_rd{-sy, 0.0f, -cy};  // (0,0,-1) rotated
                        Hit h;
                        if (!trace(scene, rot_ro, rot_rd, h)) continue;
                        const std::uint32_t seed = seed_base ^
                                                   (static_cast<std::uint32_t>(syi * SS + sxi) *
                                                    9781u);
                        const Vec3 c = shade(scene, h, rot_rd, seed);
                        sr += c.x;
                        sg += c.y;
                        sb += c.z;
                        sd += h.t;
                        snx += h.n.x;
                        sny += h.n.y;
                        snz += h.n.z;
                        ++covered;
                    }
                }
                if (covered == 0) continue;
                const float inv = 1.0f / static_cast<float>(covered);
                pb.r[idx] = sr * inv;
                pb.g[idx] = sg * inv;
                pb.b[idx] = sb * inv;
                pb.depth[idx] = sd * inv;
                const Vec3 nn = normalize(Vec3{snx, sny, snz});
                pb.nx[idx] = nn.x;
                pb.ny[idx] = nn.y;
                pb.nz[idx] = nn.z;
                pb.cov[idx] = static_cast<std::uint8_t>(covered * 255 / samples);
            }
        }
    };

    if (nthreads <= 1) {
        render_rows(0, H);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(nthreads));
        const int chunk = (H + nthreads - 1) / nthreads;
        for (int t = 0; t < nthreads; ++t) {
            const int y0 = t * chunk;
            const int y1 = std::min(H, y0 + chunk);
            if (y0 >= y1) break;
            pool.emplace_back(render_rows, y0, y1);
        }
        for (std::thread& th : pool) th.join();
    }

    // Final image: colour over the background, then an anime ink outline
    // along the silhouette and along depth discontinuities (a limb or hair
    // in front of the body).
    rgb.assign(static_cast<std::size_t>(W) * H * 3, 0);
    alpha.assign(static_cast<std::size_t>(W) * H, 0);
    const Vec3 ink{0.035f, 0.030f, 0.055f};
    for (int py = 0; py < H; ++py) {
        for (int px = 0; px < W; ++px) {
            const std::size_t idx = static_cast<std::size_t>(py) * W + px;
            if (pb.cov[idx] == 0) continue;
            Vec3 c{pb.r[idx], pb.g[idx], pb.b[idx]};
            const float depth = pb.depth[idx];
            bool silhouette = false;
            bool depth_edge = false;
            const int dx[4] = {1, -1, 0, 0};
            const int dy[4] = {0, 0, 1, -1};
            for (int k = 0; k < 4; ++k) {
                const int x = px + dx[k], y = py + dy[k];
                if (x < 0 || y < 0 || x >= W || y >= H) {
                    silhouette = true;
                    continue;
                }
                const std::size_t ni = static_cast<std::size_t>(y) * W + x;
                if (pb.cov[ni] == 0) {
                    silhouette = true;
                } else if (pb.depth[ni] - depth > 0.09f) {
                    depth_edge = true;
                }
            }
            // Fade the edge on partially covered pixels so anti-aliasing stays
            // soft.
            const float covf = static_cast<float>(pb.cov[idx]) / 255.0f;
            if (silhouette) c = mix3(c, ink, 0.78f * smoothstep(0.25f, 0.85f, covf));
            else if (depth_edge) c = mix3(c, ink, 0.60f * smoothstep(0.25f, 0.85f, covf));
            const std::size_t at = idx * 3;
            rgb[at] = static_cast<std::uint8_t>(clampf(c.x, 0.0f, 1.0f) * 255.0f + 0.5f);
            rgb[at + 1] = static_cast<std::uint8_t>(clampf(c.y, 0.0f, 1.0f) * 255.0f + 0.5f);
            rgb[at + 2] = static_cast<std::uint8_t>(clampf(c.z, 0.0f, 1.0f) * 255.0f + 0.5f);
            alpha[idx] = pb.cov[idx];
        }
    }
}

// ---------------------------------------------------------------------------
// Output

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
    RenderSettings settings;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out_dir = argv[++i];
        else if (a == "--preview" && i + 1 < argc) preview_dir = argv[++i];
        else if (a == "--ss" && i + 1 < argc) settings.ss = std::max(1, std::atoi(argv[++i]));
        else if (a == "--threads" && i + 1 < argc) settings.threads = std::atoi(argv[++i]);
        else {
            std::fprintf(stderr, "usage: %s [--out DIR] [--preview DIR] [--ss N] [--threads N]\n",
                         argv[0]);
            return 2;
        }
    }
    const Scene scene = build_model();
    std::printf("model: %zu primitives\n", scene.size());
    std::vector<std::vector<std::uint8_t>> rgbs, alphas;
    rgbs.resize(static_cast<std::size_t>(kAngles));
    alphas.resize(static_cast<std::size_t>(kAngles));
    for (int a = 0; a < kAngles; ++a) {
        render_angle(a * (360 / kAngles), scene, settings, rgbs[static_cast<std::size_t>(a)],
                     alphas[static_cast<std::size_t>(a)]);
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
        "// GENERATED by sim/tools/bake_sprite.cpp -- do not edit. A stylized\n"
        "// semi-realistic anime zombie rendered offline at 12 yaw angles, with\n"
        "// an alpha plane, for the archery game's targets (docs/glasses-sim.md,\n"
        "// \"准 3D 立绘\").\n"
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
        "// yaw angle, indexed by angle * 30 degrees, measured like the game's\n"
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
