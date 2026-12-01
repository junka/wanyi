#include "sensors.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

// What each plug-in's defaults are; make_sensor() builds by kind.
struct KindInfo {
    const char* kind;
    const char* name;
    const char* unit;
    SensorDomain domain;
};
constexpr KindInfo kKinds[] = {
    {"temperature", "温度", "°C", SensorDomain::mcu},
};

const KindInfo* kind_info(const std::string& kind) {
    for (const KindInfo& k : kKinds) {
        if (kind == k.kind) return &k;
    }
    return nullptr;
}

std::string trim(std::string v) {
    const std::size_t b = v.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const std::size_t e = v.find_last_not_of(" \t\r\n");
    return v.substr(b, e - b + 1);
}

SimTime seconds_to_ms(double seconds) { return static_cast<SimTime>(std::max(0.0, seconds) * 1000.0 + 0.5); }

}  // namespace

const char* sensor_domain_id(SensorDomain domain) noexcept {
    return domain == SensorDomain::soc ? "soc" : "mcu";
}

const char* sensor_domain_zh(SensorDomain domain) noexcept {
    return domain == SensorDomain::soc ? "SoC" : "MCU";
}

bool parse_sensor_domain(const std::string& name, SensorDomain& domain) noexcept {
    if (name == "mcu") { domain = SensorDomain::mcu; return true; }
    if (name == "soc") { domain = SensorDomain::soc; return true; }
    return false;
}

std::string SensorReading::display() const {
    if (count == 0) {
        if (text.empty()) return "–";
        return unit.empty() ? text : text + " " + unit;
    }
    // One number: "36.5 °C"; more: "1013.0 / 24.0" with the unit once.
    char number[32];
    std::string out;
    for (std::uint8_t i = 0; i < count && i < value.size(); ++i) {
        std::snprintf(number, sizeof(number), i == 0 ? "%.1f" : " / %.1f", static_cast<double>(value[i]));
        out += number;
    }
    if (!text.empty()) out += " " + text;
    if (!unit.empty()) out += " " + unit;
    return out;
}

// --- SensorBus ---------------------------------------------------------------

SensorSource* SensorBus::add(std::unique_ptr<SensorSource> source) {
    if (!source) return nullptr;
    const std::string id = source->id();
    remove(id);
    SensorSource* raw = source.get();
    sources_.push_back(std::move(source));
    return raw;
}

bool SensorBus::remove(const std::string& id) {
    for (auto it = sources_.begin(); it != sources_.end(); ++it) {
        if ((*it)->id() == id) {
            sources_.erase(it);
            latest_.erase(id);
            return true;
        }
    }
    return false;
}

SensorSource* SensorBus::find(const std::string& id) const {
    for (const auto& s : sources_) {
        if (s->id() == id) return s.get();
    }
    return nullptr;
}

void SensorBus::tick(SimTime now) {
    // Index loop: a source's tick() may publish, never add or remove sources.
    for (std::size_t i = 0; i < sources_.size(); ++i) {
        sources_[i]->tick(now, *this);
    }
}

void SensorBus::publish(SensorReading reading) {
    const std::string id = reading.id;
    latest_[id] = reading;
    // A listener may remove its own sensor; copy the id-matched callbacks.
    for (const auto& [target, listener] : listeners_) {
        if (target == id) listener(reading);
    }
}

const SensorReading* SensorBus::latest(const std::string& id) const {
    auto it = latest_.find(id);
    return it == latest_.end() || !it->second.valid ? nullptr : &it->second;
}

std::vector<SensorReading> SensorBus::snapshot() const {
    std::vector<SensorReading> out;
    for (const auto& [id, reading] : latest_) {
        if (reading.valid) out.push_back(reading);
    }
    return out;
}

// --- JSON config -------------------------------------------------------------

bool parse_sensors_json(const std::string& text, std::vector<SensorSpec>& specs, std::string& error) {
    json::Value root;
    if (!json::parse(text, root, error)) {
        error = "传感器 JSON：" + error;
        return false;
    }
    const json::Value* list = root.get("sensors");
    if (list == nullptr || list->kind != json::Value::Kind::array) {
        error = "传感器 JSON：需要 {\"sensors\":[...]}";
        return false;
    }
    specs.clear();
    for (const json::Value& v : list->array) {
        SensorSpec spec;
        if (const json::Value* kind = v.get("kind")) spec.kind = kind->str();
        if (const json::Value* id = v.get("id")) spec.id = id->str();
        if (spec.id.empty()) spec.id = spec.kind;
        const KindInfo* info = kind_info(spec.kind);
        if (info == nullptr) {
            error = "传感器 JSON：未知类型 \"" + spec.kind + "\"";
            return false;
        }
        spec.name = info->name;
        spec.unit = info->unit;
        spec.domain = info->domain;
        if (const json::Value* name = v.get("name")) spec.name = name->str();
        if (const json::Value* unit = v.get("unit")) spec.unit = unit->str();
        if (const json::Value* domain = v.get("domain")) {
            if (!parse_sensor_domain(domain->str(), spec.domain)) {
                error = "传感器 JSON：domain 只能是 mcu 或 soc（" + spec.id + "）";
                return false;
            }
        }
        if (const json::Value* period = v.get("period_ms")) {
            spec.period_ms = static_cast<SimTime>(std::max(1.0, period->number));
        }
        if (const json::Value* value = v.get("value")) spec.value = static_cast<float>(value->number);
        if (const json::Value* timeline = v.get("timeline")) {
            for (const json::Value& step : timeline->array) {
                const json::Value* t = step.get("t");
                const json::Value* value = step.get("value");
                if (t == nullptr || value == nullptr) {
                    error = "传感器 JSON：timeline 每项要有 t 和 value（" + spec.id + "）";
                    return false;
                }
                spec.timeline.emplace_back(seconds_to_ms(t->number), static_cast<float>(value->number));
            }
            std::stable_sort(spec.timeline.begin(), spec.timeline.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
        }
        specs.push_back(std::move(spec));
    }
    return true;
}

bool load_sensors_json(const std::string& path, std::vector<SensorSpec>& specs, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_sensors_json(buffer.str(), specs, error);
}

const std::vector<const char*>& sensor_kinds() {
    static const std::vector<const char*> kinds = [] {
        std::vector<const char*> out;
        for (const KindInfo& k : kKinds) out.push_back(k.kind);
        return out;
    }();
    return kinds;
}

std::unique_ptr<SensorSource> make_sensor(const SensorSpec& spec, std::string& error) {
    if (kind_info(spec.kind) == nullptr) {
        error = "未知传感器类型 \"" + spec.kind + "\"";
        return nullptr;
    }
    if (spec.kind == "temperature") {
        return std::make_unique<ThermometerSensor>(spec, spec.domain);
    }
    error = "未知传感器类型 \"" + spec.kind + "\"";
    return nullptr;
}

// --- ThermometerSensor -------------------------------------------------------

ThermometerSensor::ThermometerSensor(SensorSpec spec, SensorDomain domain)
    : spec_(std::move(spec)), domain_(domain) {
    spec_.domain = domain_;
}

float ThermometerSensor::value(SimTime now) const {
    float v = spec_.value;
    for (const auto& [t, value] : spec_.timeline) {
        if (t <= now) v = value;
    }
    return v;
}

void ThermometerSensor::tick(SimTime now, SensorBus& bus) {
    if (started_ && now < next_) return;
    started_ = true;
    next_ = now + std::max<SimTime>(spec_.period_ms, 1);
    SensorReading r;
    r.id = spec_.id;
    r.name = spec_.name;
    r.unit = spec_.unit;
    r.t = now;
    r.value[0] = value(now);
    r.count = 1;
    r.valid = true;
    last_reading_ = r;
    bus.publish(std::move(r));
}

bool ThermometerSensor::command(SimTime now, const std::string& verb, const std::string& args,
                                std::string& error) {
    if (verb != "set" && verb != "value") {
        error = spec_.id + " 接受 set <数值>";
        return false;
    }
    const std::string text = trim(args);
    if (text.empty()) {
        error = spec_.id + " set 需要一个数值";
        return false;
    }
    char* end = nullptr;
    const float v = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
        error = spec_.id + " set 需要一个小数：" + text;
        return false;
    }
    // A command is a new step from now on; keep the past timeline as is.
    spec_.timeline.erase(std::remove_if(spec_.timeline.begin(), spec_.timeline.end(),
                                        [now](const auto& p) { return p.first >= now; }),
                         spec_.timeline.end());
    spec_.timeline.emplace_back(now, v);
    next_ = now;  // publish at once
    return true;
}

}  // namespace agent::glasses
