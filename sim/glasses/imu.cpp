#include "imu.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

constexpr float kG = 9.81f;
constexpr float kPi = 3.14159265f;

struct ActivityName {
    Activity activity;
    const char* id;
    const char* zh;
};
constexpr ActivityName kActivities[] = {
    {Activity::unknown, "unknown", "未知"},  {Activity::still, "still", "静止"},
    {Activity::walking, "walk", "步行"},     {Activity::running, "run", "跑步"},
    {Activity::riding, "ride", "骑行"},      {Activity::in_vehicle, "vehicle", "乘车"},
};

double number_of(const json::Value* v, double fallback) {
    return v != nullptr && v->kind == json::Value::Kind::number ? v->number : fallback;
}

SimTime ms(double seconds) { return static_cast<SimTime>(std::llround(std::max(0.0, seconds) * 1000.0)); }

}  // namespace

bool parse_activity(const std::string& name, Activity& activity) {
    for (const ActivityName& a : kActivities) {
        if (name == a.id || name == a.zh) {
            activity = a.activity;
            return true;
        }
    }
    if (name == "walking") activity = Activity::walking;
    else if (name == "running") activity = Activity::running;
    else if (name == "riding" || name == "bike" || name == "scooter") activity = Activity::riding;
    else if (name == "in_vehicle" || name == "car" || name == "bus") activity = Activity::in_vehicle;
    else return false;
    return true;
}

const char* activity_id(Activity a) { return kActivities[static_cast<int>(a)].id; }

namespace {
struct Named {
    int value;
    const char* id;
    const char* zh;
};
constexpr Named kSoundTypes[] = {{0, "none", "无"},      {1, "speech", "人声"}, {2, "horn", "喇叭"},
                                 {3, "siren", "警笛"},   {4, "bike_bell", "车铃"}, {5, "dog_bark", "狗叫"},
                                 {6, "alarm", "警报"}};
constexpr Named kSoundDirs[] = {{0, "unknown", ""},       {1, "front", "前方"},     {2, "left", "左侧"},
                                {3, "right", "右侧"},     {4, "back", "后方"},      {5, "left_back", "左后方"},
                                {6, "right_back", "右后方"}};
constexpr Named kAmbients[] = {{0, "unknown", "未知"},      {1, "quiet_indoor", "安静室内"}, {2, "street", "街道"},
                               {3, "restaurant", "餐厅"},   {4, "vehicle_cabin", "车厢"},    {5, "nature", "自然"}};
template <std::size_t N>
bool find_named(const Named (&table)[N], const std::string& name, int& value) {
    for (const Named& n : table) {
        if (name == n.id || (n.zh[0] != '\0' && name == n.zh)) {
            value = n.value;
            return true;
        }
    }
    return false;
}
}  // namespace

bool parse_sound_type(const std::string& name, SoundType& type) {
    int v = 0;
    if (!find_named(kSoundTypes, name, v)) return false;
    type = static_cast<SoundType>(v);
    return true;
}
bool parse_sound_dir(const std::string& name, SoundDir& dir) {
    int v = 0;
    if (!find_named(kSoundDirs, name, v)) return false;
    dir = static_cast<SoundDir>(v);
    return true;
}
bool parse_ambient(const std::string& name, Ambient& ambient) {
    int v = 0;
    if (!find_named(kAmbients, name, v)) return false;
    ambient = static_cast<Ambient>(v);
    return true;
}
const char* sound_type_zh(SoundType t) { return kSoundTypes[static_cast<int>(t)].zh; }
const char* sound_dir_zh(SoundDir d) { return kSoundDirs[static_cast<int>(d)].zh; }
const char* ambient_zh(Ambient a) { return kAmbients[static_cast<int>(a)].zh; }
const char* sound_type_id(SoundType t) { return kSoundTypes[static_cast<int>(t)].id; }
const char* ambient_id(Ambient a) { return kAmbients[static_cast<int>(a)].id; }
bool is_warning_sound(SoundType t) {
    return t == SoundType::horn || t == SoundType::siren || t == SoundType::bike_bell;
}
const char* activity_zh(Activity a) { return kActivities[static_cast<int>(a)].zh; }

bool parse_imu_json(const std::string& text, ImuScript& script, std::string& error) {
    json::Value root;
    if (!json::parse(text, root, error)) {
        error = "IMU JSON: " + error;
        return false;
    }
    if (root.kind != json::Value::Kind::object) {
        error = "IMU JSON: top level must be an object";
        return false;
    }
    script = ImuScript{};
    script.rate_hz = static_cast<int>(number_of(root.get("rate_hz"), 50));
    if (script.rate_hz < 10 || script.rate_hz > 128) {
        error = "IMU JSON: rate_hz must be 10-128";
        return false;
    }
    if (const json::Value* segs = root.get("segments")) {
        for (const json::Value& s : segs->array) {
            ImuSegment seg;
            seg.from = ms(number_of(s.get("t"), 0));
            seg.until = ms(number_of(s.get("until"), 1e9));
            const json::Value* mode = s.get("mode");
            if (mode == nullptr || !parse_activity(mode->str(), seg.mode)) {
                error = "IMU JSON: unknown mode \"" + (mode != nullptr ? mode->str() : "") + "\"";
                return false;
            }
            script.segments.push_back(seg);
            if (const json::Value* speed = s.get("speed_kmh")) {
                script.gps.push_back({seg.from, static_cast<float>(number_of(speed, 0))});
            }
        }
    }
    if (const json::Value* samples = root.get("samples")) {
        for (const json::Value& s : samples->array) {
            if (s.kind != json::Value::Kind::array || s.array.size() < 4) {
                error = "IMU JSON: a sample is [t, ax, ay, az, gx, gy, gz]";
                return false;
            }
            ImuSample sample;
            sample.t = ms(s.array[0].number);
            float* fields[] = {&sample.ax, &sample.ay, &sample.az, &sample.gx, &sample.gy, &sample.gz};
            for (std::size_t i = 1; i < s.array.size() && i <= 6; ++i) {
                *fields[i - 1] = static_cast<float>(s.array[i].number);
            }
            script.samples.push_back(sample);
        }
        std::sort(script.samples.begin(), script.samples.end(),
                  [](const ImuSample& a, const ImuSample& b) { return a.t < b.t; });
    }
    if (const json::Value* gps = root.get("gps")) {
        for (const json::Value& g : gps->array) {
            script.gps.push_back({ms(number_of(g.get("t"), 0)),
                                  static_cast<float>(number_of(g.get("speed_kmh"), 0))});
        }
    }
    std::sort(script.gps.begin(), script.gps.end(),
              [](const GpsFix& a, const GpsFix& b) { return a.t < b.t; });
    if (const json::Value* falls = root.get("falls")) {
        for (const json::Value& f : falls->array) script.falls.push_back(ms(number_of(f.get("t"), 0)));
    }
    if (const json::Value* wear = root.get("wear")) {
        for (const json::Value& w : wear->array) {
            const json::Value* worn = w.get("worn");
            script.wear.push_back({ms(number_of(w.get("t"), 0)),
                                   worn == nullptr || worn->kind != json::Value::Kind::boolean || worn->boolean});
        }
    }
    if (const json::Value* sounds = root.get("sounds")) {
        for (const json::Value& v : sounds->array) {
            SoundSpec sound;
            sound.t = ms(number_of(v.get("t"), 0));
            const json::Value* type = v.get("type");
            if (type == nullptr || !parse_sound_type(type->str(), sound.type)) {
                error = "sensor JSON: unknown sound type \"" + (type != nullptr ? type->str() : "") + "\"";
                return false;
            }
            if (const json::Value* dir = v.get("dir")) {
                if (!parse_sound_dir(dir->str(), sound.dir)) {
                    error = "sensor JSON: unknown sound dir \"" + dir->str() + "\"";
                    return false;
                }
            }
            sound.level = static_cast<std::uint8_t>(std::clamp(number_of(v.get("level"), 70), 0.0, 140.0));
            script.sounds.push_back(sound);
        }
        std::sort(script.sounds.begin(), script.sounds.end(),
                  [](const SoundSpec& a, const SoundSpec& b) { return a.t < b.t; });
    }
    if (const json::Value* amb = root.get("ambient")) {
        for (const json::Value& v : amb->array) {
            AmbientSpan span;
            span.from = ms(number_of(v.get("t"), 0));
            span.until = ms(number_of(v.get("until"), 1e9));
            const json::Value* type = v.get("type");
            if (type == nullptr || !parse_ambient(type->str(), span.ambient)) {
                error = "sensor JSON: unknown ambient \"" + (type != nullptr ? type->str() : "") + "\"";
                return false;
            }
            script.ambient.push_back(span);
        }
    }
    if (const json::Value* head = root.get("head")) {
        for (const json::Value& v : head->array) {
            HeadAction a;
            a.from = ms(number_of(v.get("t"), 0));
            a.until = ms(number_of(v.get("until"), number_of(v.get("t"), 0) + 1));
            const json::Value* action = v.get("action");
            const std::string kind = action != nullptr ? action->str() : "";
            const json::Value* dir = v.get("dir");
            if (kind == "turn") {
                a.kind = dir != nullptr && dir->str() == "right" ? HeadAction::Kind::turn_right
                                                                 : HeadAction::Kind::turn_left;
            } else if (kind == "dwell") {
                a.kind = HeadAction::Kind::dwell;
                a.pitch_deg = static_cast<float>(number_of(v.get("pitch"), 25));
            } else {
                error = "sensor JSON: head action is turn or dwell";
                return false;
            }
            script.head.push_back(a);
        }
    }
    return true;
}

bool load_imu_json(const std::string& path, ImuScript& script, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_imu_json(buffer.str(), script, error);
}

// --- ImuSimulator ------------------------------------------------------------

ImuSimulator::ImuSimulator(ImuScript script, std::uint32_t seed)
    : script_(std::move(script)), rng_(seed) {}

void ImuSimulator::set_mode(Activity mode, float speed_kmh, SimTime now) {
    overridden_ = true;
    override_mode_ = mode;
    override_from_ = now;
    if (speed_kmh >= 0) script_.gps.push_back({now, speed_kmh});
    std::sort(script_.gps.begin(), script_.gps.end(),
              [](const GpsFix& a, const GpsFix& b) { return a.t < b.t; });
}

void ImuSimulator::set_ambient(Ambient ambient, SimTime now) {
    for (AmbientSpan& span : script_.ambient) {
        if (span.until > now) span.until = now;  // the new label replaces the rest
    }
    script_.ambient.push_back({now, static_cast<SimTime>(1e12), ambient});
}

bool ImuSimulator::worn(SimTime now) const {
    bool worn = true;
    SimTime at = 0;
    for (const WearChange& w : script_.wear) {
        if (w.t <= now && w.t >= at) {
            worn = w.worn;
            at = w.t;
        }
    }
    return worn;
}

Ambient ImuSimulator::ambient(SimTime now) const {
    Ambient a = Ambient::unknown;
    for (const AmbientSpan& span : script_.ambient) {
        if (now >= span.from && now < span.until) a = span.ambient;
    }
    return a;
}

void ImuSimulator::sounds_until(SimTime now, std::vector<SoundSpec>& out) {
    for (const SoundSpec& s : script_.sounds) {
        if ((!sounds_started_ || s.t > last_sound_) && s.t <= now) out.push_back(s);
    }
    last_sound_ = now;
    sounds_started_ = true;
}

Activity ImuSimulator::mode_at(SimTime t) const {
    if (overridden_ && t >= override_from_) return override_mode_;
    for (const ImuSegment& s : script_.segments) {
        if (t >= s.from && t < s.until) return s.mode;
    }
    return Activity::still;
}

float ImuSimulator::gps_speed(SimTime now) const {
    float speed = -1;
    for (const GpsFix& g : script_.gps) {
        if (g.t <= now) speed = g.speed_kmh;
    }
    return speed;
}

// Signal models for a head-worn IMU (amplitudes from published gait and
// road-vibration measurements, rounded): walking bounces at the step rate
// with a strong harmonic, riding has no step rhythm but broadband road
// vibration, a car is smooth with slow speed changes.
ImuSample ImuSimulator::synthesize(SimTime t, Activity mode) {
    const float s = static_cast<float>(t) / 1000.0f;
    ImuSample out;
    out.t = t;
    out.ay = kG;
    const auto n = [this](float sigma) { return sigma * noise_(rng_); };
    switch (mode) {
        case Activity::walking: {
            const float f = 1.9f;
            out.ay += 1.6f * std::sin(2 * kPi * f * s) + 0.6f * std::sin(4 * kPi * f * s + 0.7f);
            out.az += 0.8f * std::sin(2 * kPi * f * s + 1.2f);
            out.ax += 0.5f * std::sin(kPi * f * s);  // side sway at stride rate
            out.gy += 0.12f * std::sin(kPi * f * s);
            out.ax += n(0.1f); out.ay += n(0.1f); out.az += n(0.1f);
            break;
        }
        case Activity::running: {
            const float f = 2.8f;
            out.ay += 5.0f * std::sin(2 * kPi * f * s) + 2.0f * std::sin(4 * kPi * f * s + 0.5f);
            out.az += 1.5f * std::sin(2 * kPi * f * s + 1.0f);
            out.ax += 1.0f * std::sin(kPi * f * s);
            out.ax += n(0.3f); out.ay += n(0.3f); out.az += n(0.3f);
            break;
        }
        case Activity::riding:
            out.ay += n(0.8f) + 0.3f * std::sin(2 * kPi * 0.3f * s);
            out.ax += n(0.5f) + 0.2f * std::sin(2 * kPi * 0.2f * s);
            out.az += n(0.5f) + 0.3f * std::sin(2 * kPi * 0.1f * s);
            out.gz += n(0.05f);
            break;
        case Activity::in_vehicle:
            out.ay += n(0.2f);
            out.ax += n(0.15f) + 0.3f * std::sin(2 * kPi * 0.07f * s);
            out.az += n(0.15f) + 0.5f * std::sin(2 * kPi * 0.05f * s);
            break;
        case Activity::still:
        case Activity::unknown:
            out.ax += n(0.03f); out.ay += n(0.03f); out.az += n(0.03f);
            break;
    }
    out.gx += n(0.005f); out.gy += n(0.005f); out.gz += n(0.005f);
    // Head movements: a turn is a yaw (y axis) half-sine peaking at 2.5 rad/s;
    // a dwell holds the head still, pitched down (gravity tilts toward -z).
    for (const HeadAction& h : script_.head) {
        if (t < h.from || t >= h.until) continue;
        if (h.kind == HeadAction::Kind::dwell) {
            const float p = h.pitch_deg * kPi / 180.0f;
            out = ImuSample{t, n(0.03f), kG * std::cos(p) + n(0.03f), -kG * std::sin(p) + n(0.03f),
                            n(0.01f), n(0.01f), n(0.01f)};
        } else {
            const float phase = static_cast<float>(t - h.from) / static_cast<float>(h.until - h.from);
            const float sign = h.kind == HeadAction::Kind::turn_left ? 1.0f : -1.0f;
            out.gy += sign * 2.5f * std::sin(kPi * phase);
        }
    }
    // A sustained head rotation (mouse-drag steering): a constant yaw rate that
    // lasts until changed, on top of any brief turn above. Dragging turns the
    // view continuously; releasing sets it to 0, so the head is still and an
    // app can aim.
    if (head_rotation_ != 0.0f) out.gy += head_rotation_;
    // A fall: 400 ms of free fall, a 60 ms impact, then lying still (gravity
    // along z, the head on its side or face up).
    for (SimTime f : script_.falls) {
        if (t >= f && t < f + 400) {
            out = ImuSample{t, n(0.3f), 0.8f + n(0.3f), n(0.3f), n(0.5f), n(0.5f), n(0.5f)};
        } else if (t >= f + 400 && t < f + 460) {
            out = ImuSample{t, 8.0f + n(2.0f), 32.0f + n(3.0f), 10.0f + n(2.0f), n(3.0f), n(3.0f), n(3.0f)};
        } else if (t >= f + 460 && t < f + 5000) {
            out = ImuSample{t, n(0.05f), n(0.05f), kG + n(0.05f), n(0.01f), n(0.01f), n(0.01f)};
        }
    }
    return out;
}

void ImuSimulator::samples_until(SimTime now, std::vector<ImuSample>& out) {
    const long long period_us = 1000000 / script_.rate_hz;
    const long long half_ms = period_us / 2000;
    // Sample k is at k * period; emit those in (last_, now].
    long long k = started_ ? (static_cast<long long>(last_) * 1000) / period_us + 1 : 0;
    for (;; ++k) {
        const SimTime t = static_cast<SimTime>(k * period_us / 1000);
        if (t > now) break;
        if (started_ && t <= last_) continue;
        // A recorded sample within half a period wins over synthesis.
        const auto st = static_cast<long long>(t);
        while (next_raw_ < script_.samples.size() &&
               static_cast<long long>(script_.samples[next_raw_].t) < st - half_ms) {
            ++next_raw_;
        }
        if (next_raw_ < script_.samples.size() &&
            std::llabs(static_cast<long long>(script_.samples[next_raw_].t) - st) <= half_ms + 1 &&
            !(overridden_ && t >= override_from_)) {
            ImuSample s = script_.samples[next_raw_++];
            s.t = t;
            out.push_back(s);
        } else {
            out.push_back(synthesize(t, mode_at(t)));
        }
        const ImuSample& last = out.back();
        gyro_rate_ = std::sqrt(last.gx * last.gx + last.gy * last.gy + last.gz * last.gz);
    }
    last_ = started_ ? std::max(last_, now) : now;
    started_ = true;
}

// --- Sensor plug-in ----------------------------------------------------------

void ImuSimulator::tick(SimTime now, SensorBus& bus) {
    // The reading is the classifier's verdict, published once a second (its
    // own evaluation rate) so the bus does not churn at the sample rate.
    if (verdict_ == nullptr) return;
    if (reading_started_ && now < next_reading_) return;
    reading_started_ = true;
    next_reading_ = now + 1000;
    const MotionState motion = verdict_();
    SensorReading r;
    r.id = id();
    r.name = "IMU";
    r.text = activity_zh(motion.activity);
    r.value[0] = static_cast<float>(motion.confidence);
    r.count = 1;
    r.unit = "%";
    r.t = now;
    r.valid = true;
    last_reading_ = r;
    bus.publish(std::move(r));
}

bool ImuSimulator::command(SimTime now, const std::string& verb, const std::string& args,
                           std::string& error) {
    std::istringstream in(args);
    if (verb == "mode" || verb == "motion") {
        std::string name;
        float speed = -1;
        in >> name >> speed;
        Activity activity = Activity::still;
        if (!parse_activity(name, activity)) {
            error = "motion 接受 still|walk|run|ride|vehicle [km/h]";
            return false;
        }
        set_mode(activity, speed, now);
        return true;
    }
    if (verb == "fall") {
        add_fall(now);
        return true;
    }
    if (verb == "wear") {
        if (args == "on") set_worn(true, now);
        else if (args == "off") set_worn(false, now);
        else {
            error = "wear 接受 on|off";
            return false;
        }
        return true;
    }
    if (verb == "head") {
        std::string what;
        float a = 0, b = -1;
        in >> what >> a >> b;
        HeadAction h;
        h.from = now;
        if (what == "turn") {
            std::string dir;
            in >> dir;
            h.kind = dir == "right" ? HeadAction::Kind::turn_right : HeadAction::Kind::turn_left;
            h.until = now + 600;
        } else if (what == "dwell") {
            h.kind = HeadAction::Kind::dwell;
            h.pitch_deg = a > 0 ? a : 25.0f;
            h.until = now + static_cast<SimTime>((b > 0 ? b : 3.0f) * 1000.0f);
        } else {
            error = "head 接受 turn left|right 或 dwell <度数> <秒>";
            return false;
        }
        add_head(h);
        return true;
    }
    error = "imu 接受 mode|fall|wear|head";
    return false;
}

Activity refine_activity(Activity mcu, float gps) {
    if (gps < 0) return mcu;
    if (mcu == Activity::riding && gps > 35) return Activity::in_vehicle;
    if (mcu == Activity::still && gps > 8) return Activity::in_vehicle;
    // Nobody walks at 16 km/h: the MCU is still a few seconds behind a
    // switch to riding (its window fills, then two evaluations must agree).
    if ((mcu == Activity::walking || mcu == Activity::running) && gps > 16) {
        return gps > 35 ? Activity::in_vehicle : Activity::riding;
    }
    return mcu;
}

// --- MotionClassifier --------------------------------------------------------

MotionClassifier::MotionClassifier(int rate_hz) : rate_hz_(std::clamp(rate_hz, 10, 128)) {}

HeadState MotionClassifier::head(SimTime now) const {
    HeadState h;
    h.rate = rate_peak_;
    const auto t = static_cast<std::int64_t>(now);
    h.still_ms = still_since_ >= 0 && t > still_since_ ? static_cast<SimTime>(t - still_since_) : 0;
    h.pitch_deg = pitch_deg_;
    return h;
}

void MotionClassifier::push(const ImuSample& s) {
    const float m = std::sqrt(s.ax * s.ax + s.ay * s.ay + s.az * s.az);
    // Head: the peak decays by 10% per sample at 50 Hz (~0.3 s to a third).
    const float w = std::sqrt(s.gx * s.gx + s.gy * s.gy + s.gz * s.gz);
    rate_peak_ = std::max(w, rate_peak_ * 0.9f);
    if (w < 0.25f) {
        if (still_since_ < 0) still_since_ = static_cast<std::int64_t>(s.t);
    } else {
        still_since_ = -1;
    }
    const float pitch = std::atan2(-s.az, s.ay) * 180.0f / kPi;
    pitch_deg_ = pitch_init_ ? pitch_deg_ + 0.05f * (pitch - pitch_deg_) : pitch;
    pitch_init_ = true;
    magnitude_[head_] = m;
    head_ = (head_ + 1) % kCapacity;
    count_ = std::min(count_ + 1, kCapacity);
    // Fall: free fall, then an impact soon after.
    const auto t = static_cast<std::int64_t>(s.t);
    if (m < 3.0f) {
        if (free_fall_since_ < 0) free_fall_since_ = t;
        free_fall_end_ = t;
    } else {
        const bool long_enough = free_fall_since_ >= 0 && free_fall_end_ - free_fall_since_ >= 150;
        if (m > 25.0f && long_enough && t - free_fall_end_ <= 500) {
            fall_ = true;
            fall_at_ = t;
            free_fall_since_ = -1;
        } else if (free_fall_since_ >= 0 && t - free_fall_end_ > 500) {
            free_fall_since_ = -1;
        }
    }
}

bool MotionClassifier::take_fall() {
    const bool f = fall_;
    fall_ = false;
    return f;
}

MotionFeatures MotionClassifier::compute() const {
    MotionFeatures f;
    const std::size_t n = std::min<std::size_t>(count_, static_cast<std::size_t>(2 * rate_hz_));
    if (n < static_cast<std::size_t>(rate_hz_)) return f;
    std::array<float, kCapacity> m{};  // bounded, as on the MCU
    for (std::size_t i = 0; i < n; ++i) {
        m[i] = magnitude_[(head_ + kCapacity - n + i) % kCapacity];
    }
    float mean = 0;
    for (std::size_t i = 0; i < n; ++i) mean += m[i];
    mean /= static_cast<float>(n);
    float var = 0;
    for (std::size_t i = 0; i < n; ++i) {
        m[i] -= mean;
        var += m[i] * m[i];
    }
    var /= static_cast<float>(n);
    f.variation = std::sqrt(var);
    // High-frequency energy: the first difference of white noise has twice
    // its variance; smooth gait at 2-3 Hz barely changes between samples.
    float diff = 0;
    for (std::size_t i = 1; i < n; ++i) diff += (m[i] - m[i - 1]) * (m[i] - m[i - 1]);
    f.vibration = std::sqrt(diff / static_cast<float>(n - 1) / 2.0f);
    // Periodicity at step cadence: normalized autocorrelation, lags 0.25-0.75 s.
    if (var > 1e-4f) {
        const int lo = std::max(1, rate_hz_ / 4);
        const int hi = std::min(static_cast<int>(n) / 2, rate_hz_ * 3 / 4);
        for (int lag = lo; lag <= hi; ++lag) {
            float r = 0;
            for (std::size_t i = static_cast<std::size_t>(lag); i < n; ++i) r += m[i] * m[i - lag];
            r /= static_cast<float>(n - static_cast<std::size_t>(lag)) * var;
            if (r > f.periodicity) {
                f.periodicity = r;
                f.cadence_hz = static_cast<float>(rate_hz_) / static_cast<float>(lag);
            }
        }
    }
    return f;
}

Activity MotionClassifier::classify(const MotionFeatures& f, float gps, std::uint8_t& confidence) {
    Activity a = Activity::unknown;
    confidence = 0;
    if (f.periodicity > 0.5f && f.cadence_hz >= 1.3f && f.cadence_hz < 2.5f && f.variation > 0.4f) {
        a = Activity::walking;
        confidence = 85;
    } else if (f.periodicity > 0.5f && f.cadence_hz >= 2.5f && f.variation > 2.0f) {
        a = Activity::running;
        confidence = 85;
    } else if (f.variation < 0.12f) {
        a = Activity::still;
        confidence = 90;
    } else if (f.vibration > 0.45f && f.periodicity < 0.45f) {
        a = Activity::riding;
        confidence = 75;
    } else if (f.variation < 0.6f && f.periodicity < 0.45f) {
        a = Activity::in_vehicle;
        confidence = 60;
    }
    // The phone's GPS speed separates a bike from a car, and a stop at a red
    // light from sitting still.
    if (gps >= 0) {
        if ((a == Activity::riding || a == Activity::in_vehicle) && gps > 35) {
            a = Activity::in_vehicle;
            confidence = 85;
        } else if (a == Activity::in_vehicle && gps >= 8 && gps <= 35 && f.vibration > 0.3f) {
            a = Activity::riding;
            confidence = 80;
        } else if (a == Activity::riding && gps >= 8) {
            confidence = 90;
        }
    }
    return a;
}

bool MotionClassifier::update(SimTime now, float gps_speed_kmh) {
    const auto t = static_cast<std::int64_t>(now);
    if (t - last_eval_ < 1000) return false;
    last_eval_ = t;
    if (count_ < static_cast<std::size_t>(rate_hz_)) return false;  // no IMU data yet: unknown
    if (t - fall_at_ < 2500) return false;  // the impact would read as road vibration
    features_ = compute();
    std::uint8_t confidence = 0;
    const Activity a = classify(features_, gps_speed_kmh, confidence);
    state_.speed_kmh = gps_speed_kmh;
    if (a == state_.activity) {
        state_.confidence = confidence;
        candidate_ = a;
        return false;
    }
    if (a != candidate_) {  // must hold for two evaluations
        candidate_ = a;
        return false;
    }
    state_.activity = a;
    state_.confidence = confidence;
    return true;
}

}  // namespace agent::glasses
