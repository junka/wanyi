#include "phone_context.hpp"

#include "map_service.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace agent::link {
namespace {

std::string value_of(const std::string& text, const char* key) {
    const std::string needle = std::string(key) + ":";
    std::size_t at = 0;
    while ((at = text.find(needle, at)) != std::string::npos) {
        if (at == 0 || text[at - 1] == '\n') {
            std::size_t start = at + needle.size();
            while (start < text.size() && text[start] == ' ') ++start;
            const std::size_t end = text.find('\n', start);
            return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        }
        at += needle.size();
    }
    return {};
}

// The first word of a value ("traffic/riding (出行 › 骑行)" -> "traffic/riding").
std::string first_word(const std::string& v) {
    const std::size_t space = v.find(' ');
    return space == std::string::npos ? v : v.substr(0, space);
}

const char* compass(float deg) {
    static const char* const kDirs[] = {"北", "东北", "东", "东南", "南", "西南", "西", "西北"};
    const int i = static_cast<int>((deg + 22.5f) / 45.0f) % 8;
    return kDirs[i < 0 ? 0 : i];
}

}  // namespace

GlassesContext parse_glasses_context(const std::string& text) {
    GlassesContext g;
    const std::string scene = first_word(value_of(text, "glasses scene"));
    const std::size_t slash = scene.find('/');
    g.domain = scene.substr(0, slash);
    g.kind = slash == std::string::npos ? std::string() : scene.substr(slash + 1);
    g.motion = first_word(value_of(text, "glasses motion"));
    g.ambient = first_word(value_of(text, "glasses ambient"));
    return g;
}

unsigned phone_fields_for(const GlassesContext& g) {
    unsigned f = kPhoneTime;
    if (g.domain == "traffic" || g.motion == "riding" || g.motion == "in_vehicle") {  // MotionState names
        f |= kPhoneMotion | kPhonePlace;
    } else if (g.domain == "commerce" || g.domain == "social" || g.domain == "indoor") {
        f |= kPhonePlace;
    } else if (g.domain == "reading") {
        f |= kPhonePlace;  // the country tells the language of foreign text
    } else if (g.domain == "outdoor") {
        f |= kPhonePlace | kPhoneAltitude;
    } else {
        f |= kPhonePlace;
    }
    if (g.motion == "walking" || g.motion == "running") f |= kPhoneAltitude;  // stairs, hills
    return f;
}

std::string format_phone_block(const PhoneSnapshot& s, unsigned fields) {
    std::string out;
    char line[256];
    if ((fields & kPhonePlace) != 0 && (!s.place.empty() || !s.locality.empty())) {
        std::string where = s.place;
        if (!s.place_category.empty()) where += (where.empty() ? "" : "（") + s.place_category + (s.place.empty() ? "" : "）");
        for (const std::string* part : {&s.locality, &s.country}) {
            if (!part->empty()) where += (where.empty() ? "" : "，") + *part;
        }
        out += "phone place: " + where + "\n";
    }
    if ((fields & kPhoneMotion) != 0) {
        std::string motion;
        if (!s.activity.empty()) {
            motion = s.activity;
            if (s.activity_confidence > 0) motion += " (" + std::to_string(s.activity_confidence) + "%)";
        }
        if (s.speed_kmh >= 0) {
            std::snprintf(line, sizeof(line), "%s%.0f km/h", motion.empty() ? "" : ", ", static_cast<double>(s.speed_kmh));
            motion += line;
        }
        if (s.course_deg >= 0 && s.speed_kmh > 3) {
            motion += std::string("，朝") + compass(s.course_deg);
        }
        if (!motion.empty()) out += "phone motion: " + motion + "\n";
    }
    if ((fields & kPhoneAltitude) != 0 && s.has_pressure) {
        std::snprintf(line, sizeof(line), "phone altitude: %.1f kPa, %+.0f m in the last 5 min\n",
                      static_cast<double>(s.pressure_kpa),
                      std::round(static_cast<double>(s.altitude_change_m)) + 0.0);  // + 0.0: no "-0 m"
        out += line;
    }
    if ((fields & kPhoneTime) != 0) {
        if (!s.local_time.empty()) out += "phone time: " + s.local_time + "\n";
        if (s.battery_percent >= 0) out += "phone battery: " + std::to_string(s.battery_percent) + "%\n";
    }
    if ((fields & kPhoneCoords) != 0 && s.has_location) {
        std::snprintf(line, sizeof(line), "phone coords: %.5f, %.5f (±%.0f m)\n", s.latitude, s.longitude,
                      static_cast<double>(s.accuracy_m));
        out += line;
    }
    return out;
}

unsigned parse_phone_fields(const std::string& arg) {
    unsigned f = 0;
    if (arg.find("all") != std::string::npos) f |= kPhoneAll;
    if (arg.find("place") != std::string::npos || arg.find("location") != std::string::npos) f |= kPhonePlace;
    if (arg.find("motion") != std::string::npos || arg.find("speed") != std::string::npos) f |= kPhoneMotion;
    if (arg.find("altitude") != std::string::npos || arg.find("pressure") != std::string::npos) f |= kPhoneAltitude;
    if (arg.find("time") != std::string::npos) f |= kPhoneTime;
    if (arg.find("coords") != std::string::npos) f |= kPhoneCoords;
    return f;
}

PhoneContextEngine::Slot* PhoneContextEngine::find(RequestId id) noexcept {
    for (Slot& s : slots_) {
        if (s.active && s.id == id) return &s;
    }
    return nullptr;
}

bool PhoneContextEngine::submit(const InferenceRequest& request, RequestId& id) noexcept {
    Slot* slot = nullptr;
    for (Slot& s : slots_) {
        if (!s.active) {
            slot = &s;
            break;
        }
    }
    if (slot == nullptr) return false;
    slot->request = request;
    InferenceRequest& r = slot->request;
    // 1. The scene's phone fields, read once, into the device context.
    if (request.steps.count == 0) {
        const std::string glasses(r.device_context.c_str(), r.device_context.size());
        PhoneSnapshot snapshot;
        if (sensors_.read(snapshot)) {
            const std::string block = format_phone_block(snapshot, phone_fields_for(parse_glasses_context(glasses)));
            std::string merged = glasses;
            if (!merged.empty() && merged.back() != '\n') merged += '\n';
            merged += block;
            if (r.device_context.assign(merged.c_str(), merged.size()) && note_ && !block.empty()) {
                note_("附加手机传感器：" + block);
            }
        }
    }
    // 2. The phone's own tools, when the catalog has room.
    const auto offer = [&r](const char* name, const char* description, const char* hint) {
        for (std::size_t i = 0; i < r.tools.count; ++i) {
            if (std::strcmp(r.tools.items[i].name.c_str(), name) == 0) return;
        }
        if (r.tools.count >= r.tools.items.size()) return;
        ToolDescriptor& t = r.tools.items[r.tools.count++];
        t.name.assign(name);
        t.description.assign(description);
        t.arg_hint.assign(hint);
        t.user_only = false;
    };
    // Within kToolDescriptionCapacity (128 bytes).
    offer(kPhoneSensorsTool, "读取手机传感器：所在地点、运动方式和速度、高度变化、本地时间",
          "place | motion | altitude | time | coords | all");
    if (lookup_ != nullptr) offer(kPhoneLookupTool, kPhoneLookupDescription, kPhoneLookupHint);
    if (maps_ != nullptr) offer(kPhoneMapsTool, kPhoneMapsDescription, kPhoneMapsHint);
    if (apps_ != nullptr) offer(kPhoneAppsTool, kPhoneAppsDescription, kPhoneAppsHint);
    if (!inner_.submit(r, slot->inner)) return false;
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->active = true;
    id = slot->id;
    return true;
}

PollStatus PhoneContextEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) return PollStatus::failed;
    AgentDecision d;
    const PollStatus status = inner_.poll(slot->inner, d);
    if (status == PollStatus::pending) return status;
    const bool sensors_call = std::strcmp(d.tool_name.c_str(), kPhoneSensorsTool) == 0;
    const bool lookup_call = lookup_ != nullptr && std::strcmp(d.tool_name.c_str(), kPhoneLookupTool) == 0;
    const bool maps_call = maps_ != nullptr && std::strcmp(d.tool_name.c_str(), kPhoneMapsTool) == 0;
    const bool apps_call = apps_ != nullptr && std::strcmp(d.tool_name.c_str(), kPhoneAppsTool) == 0;
    if (status == PollStatus::ready && d.kind == DecisionKind::call_tool &&
        (sensors_call || lookup_call || maps_call || apps_call)) {
        // Answer it here and ask the model again; the glasses never see it.
        InferenceRequest& r = slot->request;
        if (r.steps.count < r.steps.items.size()) {
            ToolStep& step = r.steps.items[r.steps.count++];
            const std::string args(d.tool_args.c_str(), d.tool_args.size());
            step.name.assign(d.tool_name.c_str(), d.tool_name.size());
            step.args.assign(args.c_str(), args.size());
            std::string result;
            if (sensors_call) {
                PhoneSnapshot snapshot;
                unsigned fields = parse_phone_fields(args);
                if (fields == 0) fields = kPhoneAll;
                result = sensors_.read(snapshot) ? format_phone_block(snapshot, fields) : "";
                if (result.empty()) result = "手机没有可用的传感器数据";
            } else if (maps_call) {
                result = maps_->call(args, step.result.capacity());
            } else if (apps_call) {
                result = run_phone_apps(*apps_, args, step.result.capacity());
            } else {
                result = run_phone_lookup(*lookup_, args, step.result.capacity());
            }
            step.failed = false;
            step.result.assign(result.c_str(), utf8_cut(result, step.result.capacity()));
            // Keep the backend's continuation handle so a replayed model turn
            // (Claude thinking blocks) stays valid across the phone's own tool.
            step.continuation = d.continuation;
            ++phone_tool_calls_;
            if (note_) note_("手机执行 " + std::string(d.tool_name.c_str()) + "(" + args + ")：" + result);
            if (inner_.submit(r, slot->inner)) return PollStatus::pending;
        }
    }
    decision = d;
    *slot = Slot{};
    return status;
}

void PhoneContextEngine::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) return;
    inner_.cancel(slot->inner);
    *slot = Slot{};
}

}  // namespace agent::link
