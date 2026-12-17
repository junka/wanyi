// The permission model (docs/app-host.md §6.5): manifest parsing and
// validation, policy limits, persisted grant records, and the Authorizer that
// every capability check in the host goes through.

#include "app_permissions.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace aj = agent::claude::json;

namespace agent::glasses {
namespace {

const CapabilitySpec kSpecs[] = {
    {AppCapability::display_app, "display.app", RiskLevel::low, false, false},
    {AppCapability::display_toast, "display.toast", RiskLevel::low, false, false},
    {AppCapability::display_alert, "display.alert", RiskLevel::system, true, true},
    {AppCapability::audio_speak, "audio.speak", RiskLevel::medium, false, false},
    {AppCapability::voice_hear, "voice.hear", RiskLevel::high, false, false},
    {AppCapability::camera_frames, "camera.frames", RiskLevel::high, false, false},
    {AppCapability::agent_ask, "agent.ask", RiskLevel::medium, true, false},
    {AppCapability::sensor_read, "sensor.read", RiskLevel::low, true, false},
    {AppCapability::link_status, "link.status", RiskLevel::low, true, false},
    {AppCapability::link_handoff, "link.handoff", RiskLevel::high, true, false},
};

std::uint64_t fnv1a(const std::string& text) {
    std::uint64_t hash = 1469598103934665603ull;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string hex64(std::uint64_t value) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
    return buf;
}

const aj::Value* member(const aj::Value& object, const char* key) {
    return object.get(key);
}

bool read_u32(const aj::Value& object, const char* key, std::uint32_t& out, bool& present,
              std::string& error) {
    present = false;
    const aj::Value* v = object.get(key);
    if (v == nullptr) return true;
    if (v->kind != aj::Value::Kind::number || v->number < 0 ||
        v->number > static_cast<double>(0xFFFFFFFFu)) {
        error = std::string("permission parameter '") + key + "' must be a non-negative integer";
        return false;
    }
    out = static_cast<std::uint32_t>(v->number);
    present = true;
    return true;
}

std::vector<std::string> read_string_list(const aj::Value& object, const char* key, bool& present,
                                          const Policy& policy, std::string& error) {
    present = false;
    std::vector<std::string> out;
    const aj::Value* v = object.get(key);
    if (v == nullptr) return out;
    if (v->kind != aj::Value::Kind::array) {
        error = std::string("permission parameter '") + key + "' must be an array of strings";
        return out;
    }
    present = true;
    for (const aj::Value& item : v->array) {
        if (item.kind != aj::Value::Kind::string || item.string.empty()) {
            error = std::string("permission parameter '") + key + "' must contain non-empty strings";
            return out;
        }
        if (item.string == "*") {
            error = std::string("permission parameter '") + key + "' cannot be '*'";
            return out;
        }
        if (out.size() >= policy.max_list_items) {
            error = std::string("permission parameter '") + key + "' has more than " +
                    std::to_string(policy.max_list_items) + " items";
            return out;
        }
        out.push_back(item.string);
    }
    return out;
}

std::string canonical_manifest(const AppManifest& manifest) {
    std::string out;
    out += "id=" + manifest.id + "\nkey=" + manifest.signing_key + "\n";
    // Sorted by capability name, so the order in the JSON file does not change
    // the hash -- only what is requested does.
    std::vector<const PermissionRequest*> sorted;
    for (const PermissionRequest& p : manifest.permissions) sorted.push_back(&p);
    std::sort(sorted.begin(), sorted.end(), [](const PermissionRequest* a, const PermissionRequest* b) {
        return std::string(capability_name(a->cap)) < capability_name(b->cap);
    });
    for (const PermissionRequest* p : sorted) {
        out += capability_name(p->cap);
        out += ":";
        out += std::to_string(p->camera_w) + "/" + std::to_string(p->camera_h) + "/" +
               std::to_string(p->camera_fps) + "/" + std::to_string(p->camera_slots);
        out += " ids=";
        for (const std::string& id : p->ids) out += id + ",";
        out += " reason=" + p->reason + "\n";
    }
    return out;
}

bool list_contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

}  // namespace

const char* capability_name(AppCapability cap) noexcept {
    for (const CapabilitySpec& spec : kSpecs) {
        if (spec.cap == cap) return spec.name;
    }
    return "?";
}

bool parse_capability(const std::string& name, AppCapability& cap) noexcept {
    for (const CapabilitySpec& spec : kSpecs) {
        if (name == spec.name) {
            cap = spec.cap;
            return true;
        }
    }
    return false;
}

const CapabilitySpec& capability_spec(AppCapability cap) noexcept {
    for (const CapabilitySpec& spec : kSpecs) {
        if (spec.cap == cap) return spec;
    }
    return kSpecs[0];
}

// ------------------------------------------------------------------ manifest

bool parse_manifest(const std::string& json, const Policy& policy, AppManifest& out,
                    std::string& error) {
    out = AppManifest{};
    aj::Value root;
    if (!aj::parse(json, root, error)) {
        error = "app.json: " + error;
        return false;
    }
    if (root.kind != aj::Value::Kind::object) {
        error = "app.json: the root must be an object";
        return false;
    }
    if (const aj::Value* v = member(root, "id"); v != nullptr && v->kind == aj::Value::Kind::string) {
        out.id = v->string;
    }
    if (out.id.empty()) {
        error = "app.json: 'id' is required";
        return false;
    }
    auto opt_string = [&root](const char* key) {
        const aj::Value* v = member(root, key);
        return v != nullptr && v->kind == aj::Value::Kind::string ? v->string : std::string();
    };
    out.name = opt_string("name");
    out.version = opt_string("version");
    out.abi = opt_string("abi");
    out.signing_key = opt_string("signing_key");
    if (!out.abi.empty() && out.abi != "1") {
        error = "app.json: abi '" + out.abi + "' is not supported (expected 1)";
        return false;
    }
    const aj::Value* permissions = member(root, "permissions");
    if (permissions == nullptr) return true;  // no permissions declared: an app that asks nothing
    if (permissions->kind != aj::Value::Kind::array) {
        error = "app.json: 'permissions' must be an array";
        return false;
    }
    if (permissions->array.size() > policy.max_permissions) {
        error = "app.json: more than " + std::to_string(policy.max_permissions) + " permissions";
        return false;
    }
    for (const aj::Value& item : permissions->array) {
        if (item.kind != aj::Value::Kind::object) {
            error = "app.json: each permission must be an object";
            return false;
        }
        const aj::Value* name = member(item, "name");
        if (name == nullptr || name->kind != aj::Value::Kind::string) {
            error = "app.json: permission has no name";
            return false;
        }
        PermissionRequest request;
        if (!parse_capability(name->string, request.cap)) {
            error = "app.json: unknown permission '" + name->string + "'";
            return false;
        }
        const CapabilitySpec& spec = capability_spec(request.cap);
        if (spec.system_only) {
            error = "app.json: permission '" + name->string + "' is system-only";
            return false;
        }
        for (const PermissionRequest& prior : out.permissions) {
            if (prior.cap == request.cap) {
                error = "app.json: duplicate permission '" + name->string + "'";
                return false;
            }
        }
        if (const aj::Value* reason = member(item, "reason");
            reason != nullptr && reason->kind == aj::Value::Kind::string) {
            request.reason = reason->string;
        }
        if (spec.risk == RiskLevel::high && request.reason.empty()) {
            error = "app.json: high-risk permission '" + name->string + "' needs a reason";
            return false;
        }
        bool has_w = false, has_h = false, has_fps = false, has_slots = false;
        if (!read_u32(item, "max_w", request.camera_w, has_w, error) ||
            !read_u32(item, "max_h", request.camera_h, has_h, error) ||
            !read_u32(item, "fps", request.camera_fps, has_fps, error) ||
            !read_u32(item, "slots", request.camera_slots, has_slots, error)) {
            error = "app.json: " + error;
            return false;
        }
        if (request.cap == AppCapability::camera_frames) {
            if (request.camera_w > policy.max_camera_w || request.camera_h > policy.max_camera_h ||
                request.camera_fps > policy.max_camera_fps ||
                request.camera_slots > policy.max_camera_slots) {
                error = "app.json: camera.frames asks beyond the policy limits (" +
                        std::to_string(policy.max_camera_w) + "x" +
                        std::to_string(policy.max_camera_h) + ", " +
                        std::to_string(policy.max_camera_fps) + " fps, " +
                        std::to_string(policy.max_camera_slots) + " slots)";
                return false;
            }
        } else if (has_w || has_h || has_fps || has_slots) {
            error = "app.json: camera parameters on a non-camera permission";
            return false;
        }
        bool has_ids = false;
        request.ids = read_string_list(item, "ids", has_ids, policy, error);
        if (!error.empty()) {
            error = "app.json: " + error;
            return false;
        }
        // acceptable aliases? keep one shape: link.handoff uses "kinds"; but
        // allow "ids" to be used for both by reading "kinds" too.
        if (request.cap == AppCapability::link_handoff && !has_ids) {
            request.ids = read_string_list(item, "kinds", has_ids, policy, error);
            if (!error.empty()) {
                error = "app.json: " + error;
                return false;
            }
        }
        if (request.cap == AppCapability::sensor_read) {
            if (!has_ids || request.ids.empty()) {
                error = "app.json: sensor.read needs a non-empty 'ids' list";
                return false;
            }
        } else if (request.cap == AppCapability::link_handoff) {
            if (!has_ids || request.ids.empty()) {
                error = "app.json: link.handoff needs a non-empty 'kinds' list";
                return false;
            }
            for (const std::string& kind : request.ids) {
                if (!list_contains(policy.handoff_kinds_allowed, kind)) {
                    error = "app.json: link.handoff kind '" + kind + "' is not allowed";
                    return false;
                }
            }
        } else if (has_ids) {
            error = "app.json: list parameter only valid for sensor.read / link.handoff";
            return false;
        }
        out.permissions.push_back(std::move(request));
    }
    return true;
}

bool load_manifest(const std::string& path, const Policy& policy, AppManifest& out,
                   std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::ostringstream text;
    text << in.rdbuf();
    return parse_manifest(text.str(), policy, out, error);
}

std::string manifest_hash(const AppManifest& manifest) {
    return hex64(fnv1a(canonical_manifest(manifest)));
}

// --------------------------------------------------------------- grant store

bool grant_record_matches(const GrantRecord& record, const AppManifest& manifest,
                          int policy_version) {
    return record.id == manifest.id && record.signing_key_hash == manifest.signing_key &&
           record.manifest_hash == manifest_hash(manifest) && record.policy_version == policy_version;
}

bool parse_grant_records(const std::string& json, std::vector<GrantRecord>& out,
                         std::string& error) {
    out.clear();
    aj::Value root;
    if (!aj::parse(json, root, error)) {
        error = "app-grants: " + error;
        return false;
    }
    if (root.kind != aj::Value::Kind::object) {
        error = "app-grants: the root must be an object";
        return false;
    }
    const aj::Value* records = member(root, "records");
    if (records == nullptr) return true;
    if (records->kind != aj::Value::Kind::array) {
        error = "app-grants: 'records' must be an array";
        return false;
    }
    for (const aj::Value& item : records->array) {
        if (item.kind != aj::Value::Kind::object) {
            error = "app-grants: each record must be an object";
            return false;
        }
        GrantRecord record;
        auto text = [&item](const char* key) {
            const aj::Value* v = member(item, key);
            return v != nullptr && v->kind == aj::Value::Kind::string ? v->string : std::string();
        };
        record.id = text("id");
        record.signing_key_hash = text("signing_key_hash");
        record.manifest_hash = text("manifest_hash");
        if (const aj::Value* pv = member(item, "policy_version");
            pv != nullptr && pv->kind == aj::Value::Kind::number) {
            record.policy_version = static_cast<int>(pv->number);
        }
        if (record.id.empty()) {
            error = "app-grants: a record has no id";
            return false;
        }
        if (const aj::Value* decisions = member(item, "decisions");
            decisions != nullptr && decisions->kind == aj::Value::Kind::object) {
            for (const auto& kv : decisions->object) {
                if (kv.second.kind == aj::Value::Kind::boolean) {
                    record.decisions[kv.first] = kv.second.boolean;
                }
            }
        }
        out.push_back(std::move(record));
    }
    return true;
}

std::string serialize_grant_records(const std::vector<GrantRecord>& records) {
    std::string out = "{\"records\":[";
    for (std::size_t i = 0; i < records.size(); ++i) {
        const GrantRecord& r = records[i];
        if (i > 0) out += ',';
        out += "{\"id\":";
        aj::append_string(out, r.id);
        out += ",\"signing_key_hash\":";
        aj::append_string(out, r.signing_key_hash);
        out += ",\"manifest_hash\":";
        aj::append_string(out, r.manifest_hash);
        out += ",\"policy_version\":" + std::to_string(r.policy_version);
        out += ",\"decisions\":{";
        bool first = true;
        for (const auto& kv : r.decisions) {
            if (!first) out += ',';
            first = false;
            aj::append_string(out, kv.first);
            out += kv.second ? ":true" : ":false";
        }
        out += "}}";
    }
    out += "]}";
    return out;
}

bool GrantStore::load(std::vector<GrantRecord>& out, std::string& error) const {
    std::ifstream in(path_);
    if (!in) {
        out.clear();
        return true;  // no file yet: no decisions
    }
    std::ostringstream text;
    text << in.rdbuf();
    return parse_grant_records(text.str(), out, error);
}

bool GrantStore::save(const std::vector<GrantRecord>& records, std::string& error) const {
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            error = "cannot write " + tmp;
            return false;
        }
        out << serialize_grant_records(records);
        if (!out.good()) {
            error = "write failed: " + tmp;
            return false;
        }
    }
    if (std::rename(tmp.c_str(), path_.c_str()) != 0) {
        error = "cannot replace " + path_;
        return false;
    }
    return true;
}

bool GrantStore::upsert(const GrantRecord& record, std::string& error) const {
    std::vector<GrantRecord> records;
    if (!load(records, error)) return false;
    bool replaced = false;
    for (GrantRecord& r : records) {
        if (r.id == record.id && r.signing_key_hash == record.signing_key_hash) {
            r = record;
            replaced = true;
            break;
        }
    }
    if (!replaced) records.push_back(record);
    return save(records, error);
}

bool GrantStore::find(const AppManifest& manifest, GrantRecord& out, std::string& error) const {
    std::vector<GrantRecord> records;
    if (!load(records, error)) return false;
    for (const GrantRecord& r : records) {
        if (grant_record_matches(r, manifest)) {
            out = r;
            return true;
        }
    }
    return false;
}

// --------------------------------------------------------------- authorizer

EffectiveGrant Authorizer::intersect(const AppManifest& manifest, const Policy& policy,
                                     const GrantRecord* record) {
    EffectiveGrant grant;
    for (const PermissionRequest& p : manifest.permissions) {
        const CapabilitySpec& spec = capability_spec(p.cap);
        if (spec.system_only) continue;
        // A missing or mismatched record allows nothing: consent must be
        // explicit and current (docs/app-host.md §6.5).
        if (record == nullptr || !grant_record_matches(*record, manifest)) continue;
        auto it = record->decisions.find(spec.name);
        if (it == record->decisions.end() || !it->second) continue;
        switch (p.cap) {
            case AppCapability::display_app: grant.display_app = true; break;
            case AppCapability::display_toast: grant.display_toast = true; break;
            case AppCapability::audio_speak: grant.audio_speak = true; break;
            case AppCapability::voice_hear: grant.voice_hear = true; break;
            case AppCapability::camera_frames:
                grant.camera = true;
                // The manifest asked within policy (parse_manifest enforced the
                // ceilings); the effective geometry is min(asked, policy) with
                // defaults when omitted.
                grant.camera_w = std::min(p.camera_w == 0 ? policy.default_camera_w : p.camera_w,
                                          policy.max_camera_w);
                grant.camera_h = std::min(p.camera_h == 0 ? policy.default_camera_h : p.camera_h,
                                          policy.max_camera_h);
                grant.camera_fps =
                    std::min(p.camera_fps == 0 ? policy.default_camera_fps : p.camera_fps,
                             policy.max_camera_fps);
                grant.camera_slots =
                    std::min(p.camera_slots == 0 ? policy.default_camera_slots : p.camera_slots,
                             policy.max_camera_slots);
                break;
            case AppCapability::agent_ask: grant.agent_ask = true; break;
            case AppCapability::sensor_read: grant.sensors = p.ids; break;
            case AppCapability::link_status: grant.link_status = true; break;
            case AppCapability::link_handoff: grant.link_handoff = true; grant.handoff_kinds = p.ids; break;
            default: break;
        }
    }
    return grant;
}

Authorizer Authorizer::for_dev(const EffectiveGrant& grant, const Policy& policy) {
    Authorizer auth;
    auth.base_ = grant;
    auth.base_.camera_w = std::min(grant.camera_w, policy.max_camera_w);
    auth.base_.camera_h = std::min(grant.camera_h, policy.max_camera_h);
    auth.base_.camera_fps = std::min(grant.camera_fps, policy.max_camera_fps);
    auth.base_.camera_slots = std::min(grant.camera_slots, policy.max_camera_slots);
    std::vector<std::string> kept;
    for (const std::string& kind : auth.base_.handoff_kinds) {
        if (list_contains(policy.handoff_kinds_allowed, kind)) kept.push_back(kind);
    }
    auth.base_.handoff_kinds = std::move(kept);
    auth.current_ = auth.base_;
    return auth;
}

Authorizer Authorizer::derive(const AppManifest& manifest, const Policy& policy,
                              const GrantRecord* record) {
    Authorizer auth;
    auth.base_ = intersect(manifest, policy, record);
    auth.current_ = auth.base_;
    return auth;
}

bool Authorizer::check(AppCapability cap, const std::string& detail) const {
    switch (cap) {
        case AppCapability::display_app: return current_.display_app;
        case AppCapability::display_toast: return current_.display_toast;
        case AppCapability::audio_speak: return current_.audio_speak;
        case AppCapability::voice_hear: return current_.voice_hear;
        case AppCapability::camera_frames: return current_.camera;
        case AppCapability::agent_ask: return current_.agent_ask;
        case AppCapability::link_status: return current_.link_status;
        case AppCapability::link_handoff:
            if (!current_.link_handoff) return false;
            return detail.empty() ? !current_.handoff_kinds.empty() : list_contains(current_.handoff_kinds, detail);
        case AppCapability::sensor_read:
            if (detail.empty()) return !current_.sensors.empty();
            return list_contains(current_.sensors, detail);
        case AppCapability::display_alert: return false;  // system-only, never an app
        default: return false;
    }
}

bool Authorizer::check_layer(HudLayer layer) const {
    switch (layer) {
        case HudLayer::app: return current_.display_app;
        case HudLayer::toast: return current_.display_toast;
        case HudLayer::home:
        case HudLayer::caption:
        case HudLayer::alert: return false;  // system layers
    }
    return false;
}

bool Authorizer::revoke(AppCapability cap, const std::string& detail) {
    const std::string name = capability_name(cap);
    if (detail.empty()) {
        switch (cap) {
            case AppCapability::display_app: current_.display_app = false; break;
            case AppCapability::display_toast: current_.display_toast = false; break;
            case AppCapability::audio_speak: current_.audio_speak = false; break;
            case AppCapability::voice_hear: current_.voice_hear = false; break;
            case AppCapability::camera_frames: current_.camera = false; break;
            case AppCapability::agent_ask: current_.agent_ask = false; break;
            case AppCapability::link_status: current_.link_status = false; break;
            case AppCapability::link_handoff:
                current_.link_handoff = false;
                current_.handoff_kinds.clear();
                break;
            case AppCapability::sensor_read: current_.sensors.clear(); break;
            default: return false;
        }
        revoked_details_.erase(name);
        return true;
    }
    std::vector<std::string>& list =
        cap == AppCapability::sensor_read ? current_.sensors : current_.handoff_kinds;
    if (cap != AppCapability::sensor_read && cap != AppCapability::link_handoff) return false;
    auto it = std::find(list.begin(), list.end(), detail);
    if (it == list.end()) return false;
    list.erase(it);
    revoked_details_[name].push_back(detail);
    return true;
}

bool Authorizer::restore(AppCapability cap, const std::string& detail) {
    const std::string name = capability_name(cap);
    if (detail.empty()) {
        switch (cap) {
            case AppCapability::display_app: current_.display_app = base_.display_app; break;
            case AppCapability::display_toast: current_.display_toast = base_.display_toast; break;
            case AppCapability::audio_speak: current_.audio_speak = base_.audio_speak; break;
            case AppCapability::voice_hear: current_.voice_hear = base_.voice_hear; break;
            case AppCapability::camera_frames: current_.camera = base_.camera; break;
            case AppCapability::agent_ask: current_.agent_ask = base_.agent_ask; break;
            case AppCapability::link_status: current_.link_status = base_.link_status; break;
            case AppCapability::link_handoff:
                current_.link_handoff = base_.link_handoff;
                current_.handoff_kinds = base_.handoff_kinds;
                break;
            case AppCapability::sensor_read: current_.sensors = base_.sensors; break;
            default: return false;
        }
        revoked_details_.erase(name);
        return true;
    }
    if (cap != AppCapability::sensor_read && cap != AppCapability::link_handoff) return false;
    auto& revoked = revoked_details_[name];
    auto rit = std::find(revoked.begin(), revoked.end(), detail);
    if (rit == revoked.end()) return false;
    revoked.erase(rit);
    const std::vector<std::string>& source =
        cap == AppCapability::sensor_read ? base_.sensors : base_.handoff_kinds;
    if (list_contains(source, detail)) {
        std::vector<std::string>& list =
            cap == AppCapability::sensor_read ? current_.sensors : current_.handoff_kinds;
        list.push_back(detail);
    }
    return true;
}

}  // namespace agent::glasses
