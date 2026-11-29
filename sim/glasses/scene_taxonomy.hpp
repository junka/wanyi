#pragma once

// Scene taxonomy for the glasses: domain (大类) -> kind (小类) -> action,
// refined step by step. Design: docs/scene-taxonomy.md.
//
// Each level is decided by the cheapest evidence that is sure enough:
//   L0 MCU, always on          person / nothing at 1 fps, decides whether to
//                               wake; IMU activity (walk / ride / vehicle)
//   L1 SoC analyzers, parallel detector (NPU) | OCR (GPU/CPU) | QR (CPU)
//                               -> rules give domain + kind with a confidence
//   L2 SoC VLM, sequential      only when the rules are unsure: domain, then
//                               kind within it, each a short fixed prompt on
//                               the same frame (the image's KV is reused)
//   L3 action                   from the kind; actions that need a payload
//                               (pay, translate, read) need it from L1
//
// Safety: the VLM never decides a hazard or a payment. Its labels can only
// pick among descriptive kinds; vehicle_near and pay_code come from the
// detector rule and the QR decoder.

#include "actions.hpp"
#include "sim_types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace agent::glasses {

enum class SceneDomain : std::uint8_t { unknown, traffic, commerce, reading, social, indoor, outdoor };
constexpr int kSceneDomainCount = 7;

enum class SceneKind : std::uint8_t {
    unknown,
    // traffic 出行
    vehicle_near, crossing, riding, in_vehicle, street,
    // commerce 消费
    pay_code, menu_price, dining,
    // reading 阅读
    foreign_text, sign, screen_doc, link_code,
    // social 社交
    face_to_face, crowd,
    // indoor 室内
    home, workspace,
    // outdoor 户外
    nature, open_area,
};

struct SceneKindInfo {
    SceneKind kind;
    SceneDomain domain;
    const char* id;          // English id, the VLM's enum value
    const char* zh;          // display name
    GlassesAction action;    // what a tap does in this kind
    bool vlm_may_choose;     // false: only rules may pick it (safety, payload)
};

const SceneKindInfo& scene_kind_info(SceneKind kind);
const char* domain_id(SceneDomain domain);
const char* domain_zh(SceneDomain domain);
std::vector<SceneKind> kinds_of(SceneDomain domain);
bool parse_domain(const std::string& id, SceneDomain& domain);
bool parse_kind(const std::string& id, SceneKind& kind);

enum class SceneSource : std::uint8_t { none, rules, vlm };

struct ScenePath {
    enum class Next : std::uint8_t { done, vlm_domain, vlm_kind };
    SceneDomain domain = SceneDomain::unknown;
    SceneKind kind = SceneKind::unknown;
    std::uint8_t confidence = 0;  // of the rules, 0-100
    SceneSource domain_source = SceneSource::none;
    SceneSource kind_source = SceneSource::none;
    Next next = Next::done;       // what would refine it further
    std::string why;              // the evidence, for the log
    // "出行 › 近处车辆", "? › ?" when unknown.
    std::string path() const;
};

// Rules below this confidence ask the VLM (when there is one).
constexpr std::uint8_t kSceneSureConfidence = 50;
// A domain-only guess (kind unknown) this sure skips the VLM's domain question.
constexpr std::uint8_t kSceneDomainConfidence = 40;

// Classifies the scene from the SoC's evidence, optionally refined by the
// VLM's answers to the domain and kind questions. The rules win whenever
// they are sure; VLM labels that break the safety rules are ignored.
ScenePath classify_scene(const SceneResult& scene, SceneDomain vlm_domain = SceneDomain::unknown,
                         SceneKind vlm_kind = SceneKind::unknown);

// The action for a classified scene, with its payload from the evidence;
// an action whose payload is missing (no QR text, no OCR text) describes.
ActionDecision action_for(const ScenePath& path, const SceneResult& scene);

// The VLM's fixed classification prompts (after the image) and their JSON
// schemas (constrained decoding: without it the 1B model breaks the format).
std::string domain_prompt();
std::string domain_schema();
std::string kind_prompt(SceneDomain domain);
std::string kind_schema(SceneDomain domain);
// The enum value of key in the model's JSON reply, empty when absent.
std::string json_enum_value(const std::string& reply, const char* key);

}  // namespace agent::glasses
