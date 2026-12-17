#pragma once

// The permission model (docs/app-host.md §6.5): a manifest declares what an
// app wants, the host's policy narrows it, and the user's persisted grant
// decides what is actually allowed. The three are separate objects and the
// host trusts only its own copies.
//
//   AppManifest (app.json)  -- the app's request (frozen with the bundle)
//   Policy                  -- first-party firmware limits (can only narrow)
//   GrantRecord (JSON)      -- what the user approved, keyed by app id +
//                              signing key + manifest hash + policy version
//
// The intersection is an EffectiveGrant. The Authorizer answers every
// capability check from it (AppProcess::serve), and can revoke/grant at
// runtime for the lifetime of one process without killing it.

#include "hud_ui.hpp"
#include "sim_types.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace agent::glasses {

// The closed capability catalog. Unknown names are an install error, never
// ignored.
enum class AppCapability : std::uint8_t {
    display_app,
    display_toast,
    display_alert,
    audio_speak,
    voice_hear,
    camera_frames,
    agent_ask,
    sensor_read,
    link_status,
    link_handoff,
    count,
};

const char* capability_name(AppCapability cap) noexcept;
bool parse_capability(const std::string& name, AppCapability& cap) noexcept;

enum class RiskLevel : std::uint8_t { low, medium, high, system };

struct CapabilitySpec {
    AppCapability cap;
    const char* name;
    RiskLevel risk;
    // Whether the user's approval is captured at install (true) or on first
    // use at runtime (false). A record missing a decision is denied either way;
    // this only shapes the consent UI (and which CLI flag can approve it).
    bool consent_at_install;
    // System-only capabilities are never grantable to a third-party app; a
    // manifest that declares one fails to install.
    bool system_only;
};

const CapabilitySpec& capability_spec(AppCapability cap) noexcept;

// The host policy: every limit is a ceiling. A manifest asking for more is
// rejected at install (parameters over the limit); an effective grant is
// clamped to it. `policy_version` is part of the grant record key: a policy
// change invalidates older decisions.
constexpr int kPolicyVersion = 1;

struct Policy {
    std::uint32_t max_camera_w = 640;
    std::uint32_t max_camera_h = 360;
    std::uint32_t max_camera_fps = 30;
    std::uint32_t max_camera_slots = 4;
    std::uint32_t default_camera_w = 160;
    std::uint32_t default_camera_h = 90;
    std::uint32_t default_camera_fps = 10;
    std::uint32_t default_camera_slots = 2;
    // Closed sets the manifest's list parameters are validated against.
    std::vector<std::string> handoff_kinds_allowed{"pay", "open_link", "order"};
    std::size_t max_permissions = 32;
    std::size_t max_list_items = 16;
};

// One permission as declared in app.json.
struct PermissionRequest {
    AppCapability cap = AppCapability::count;
    // camera.frames parameters (0: policy default)
    std::uint32_t camera_w = 0;
    std::uint32_t camera_h = 0;
    std::uint32_t camera_fps = 0;
    std::uint32_t camera_slots = 0;
    // sensor.read ids / link.handoff kinds
    std::vector<std::string> ids;
    // Required for high-risk capabilities (risk audit), empty otherwise.
    std::string reason;
};

// The parsed and validated app.json.
struct AppManifest {
    std::string id;
    std::string name;
    std::string version;
    std::string abi;           // protocol version, as text; "1" for now
    std::string signing_key;   // key digest; real Ed25519 is §10 step 3
    std::vector<PermissionRequest> permissions;
};

// Parses and validates a manifest. False with `error` on any of: unknown
// capability, system-only capability, missing reason for a high-risk one,
// parameter over the policy limit, empty/"*" sensor list, unknown handoff
// kind, duplicate capability, missing id.
bool parse_manifest(const std::string& json, const Policy& policy, AppManifest& out,
                    std::string& error);
bool load_manifest(const std::string& path, const Policy& policy, AppManifest& out,
                   std::string& error);

// A stable hash of the manifest's semantic content (id, key, permissions and
// their parameters). Changing any permission changes it, which invalidates
// previously recorded consent.
std::string manifest_hash(const AppManifest& manifest);

// One app's persisted grant decisions.
struct GrantRecord {
    std::string id;
    std::string signing_key_hash;
    std::string manifest_hash;
    int policy_version = kPolicyVersion;
    // AppCapability name -> user's decision (true: granted).
    std::map<std::string, bool> decisions;
};

// True when `record` may be applied to `manifest`: same id, same signing key
// digest, same manifest hash, same policy version. Anything else is treated as
// no record at all (fresh consent), never as an inherited grant.
bool grant_record_matches(const GrantRecord& record, const AppManifest& manifest,
                          int policy_version = kPolicyVersion);

// JSON file format: {"records":[{...}, ...]}. A single file for all apps; the
// CLI stores it under --state DIR/app-grants.json.
bool parse_grant_records(const std::string& json, std::vector<GrantRecord>& out,
                         std::string& error);
std::string serialize_grant_records(const std::vector<GrantRecord>& records);

class GrantStore {
public:
    explicit GrantStore(std::string path) : path_(std::move(path)) {}
    const std::string& path() const { return path_; }
    bool load(std::vector<GrantRecord>& out, std::string& error) const;
    bool save(const std::vector<GrantRecord>& records, std::string& error) const;
    // Replaces (or inserts) the record for record.id.
    bool upsert(const GrantRecord& record, std::string& error) const;
    // The record matching this manifest, or false when none/not matching.
    bool find(const AppManifest& manifest, GrantRecord& out, std::string& error) const;

private:
    std::string path_;
};

// What the host will actually allow for one app process.
struct EffectiveGrant {
    bool display_app = false;
    bool display_toast = false;
    bool audio_speak = false;
    bool voice_hear = false;
    bool camera = false;
    bool agent_ask = false;
    bool link_status = false;
    bool link_handoff = false;
    std::uint32_t camera_w = 160;
    std::uint32_t camera_h = 90;
    std::uint32_t camera_fps = 10;
    std::uint32_t camera_slots = 2;
    std::vector<std::string> sensors;
    std::vector<std::string> handoff_kinds;
    SimTime keep_awake_max_ms = 60000;
    std::uint32_t tick_hz = 60;
};

// The single enforcement point: every capability check in the host goes
// through an Authorizer. Constructed once per app process from the manifest ∩
// policy ∩ record, or directly from an EffectiveGrant for the development
// override (no manifest) used by tests and the CLI's --app.
class Authorizer {
public:
    // Development mode: no manifest, the grant is the whole ruling. The policy
    // still clamps camera geometry.
    static Authorizer for_dev(const EffectiveGrant& grant, const Policy& policy = Policy{});

    // Production derivation: manifest ∩ policy ∩ record (a missing or
    // mismatched record allows nothing).
    static Authorizer derive(const AppManifest& manifest, const Policy& policy,
                             const GrantRecord* record);

    const EffectiveGrant& grant() const { return current_; }
    // The grant before any runtime revocations (for restore()).
    const EffectiveGrant& base_grant() const { return base_; }

    // True when `cap` is allowed. `detail` narrows list capabilities: the
    // sensor id for sensor.read, the kind for link.handoff, ignored otherwise.
    bool check(AppCapability cap, const std::string& detail = {}) const;
    bool check_layer(HudLayer layer) const;

    // Runtime changes: revoke removes the capability (or one detail) from the
    // current grant; restore returns to the derived base. Both return true
    // when the current grant changed.
    bool revoke(AppCapability cap, const std::string& detail = {});
    bool restore(AppCapability cap, const std::string& detail = {});
    // Re-evaluates the effective grant from the base after a revoke/restore;
    // exposed for tests of the derivation itself.
    static EffectiveGrant intersect(const AppManifest& manifest, const Policy& policy,
                                    const GrantRecord* record);

private:
    EffectiveGrant base_;
    EffectiveGrant current_;
    // Detail-level removals for list capabilities (revoke(sensor.read, id)).
    std::map<std::string, std::vector<std::string>> revoked_details_;
};

}  // namespace agent::glasses
