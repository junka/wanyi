#include "scene_taxonomy.hpp"

#include <algorithm>
#include <cstring>

namespace agent::glasses {
namespace {

using A = GlassesAction;
using D = SceneDomain;
using K = SceneKind;

constexpr SceneKindInfo kKinds[] = {
    {K::unknown, D::unknown, "unknown", "?", A::describe, false},
    {K::vehicle_near, D::traffic, "vehicle_near", "近处车辆", A::hazard_alert, false},
    {K::crossing, D::traffic, "crossing", "路口", A::describe, true},
    {K::riding, D::traffic, "riding", "骑行", A::describe, true},
    {K::in_vehicle, D::traffic, "in_vehicle", "乘车", A::describe, true},
    {K::street, D::traffic, "street", "街道", A::describe, true},
    {K::pay_code, D::commerce, "pay_code", "收款码", A::scan_pay, false},
    {K::menu_price, D::commerce, "menu_price", "菜单价签", A::read_text, true},
    {K::dining, D::commerce, "dining", "用餐", A::describe, true},
    {K::foreign_text, D::reading, "foreign_text", "外文", A::translate, true},
    {K::sign, D::reading, "sign", "招牌路牌", A::read_text, true},
    {K::screen_doc, D::reading, "screen_doc", "屏幕文档", A::read_text, true},
    {K::link_code, D::reading, "link_code", "二维码", A::open_link, false},
    {K::face_to_face, D::social, "face_to_face", "面对面", A::describe, true},
    {K::crowd, D::social, "crowd", "人群", A::describe, true},
    {K::home, D::indoor, "home", "居家", A::describe, true},
    {K::workspace, D::indoor, "workspace", "办公", A::describe, true},
    {K::nature, D::outdoor, "nature", "自然", A::describe, true},
    {K::open_area, D::outdoor, "open_area", "空旷处", A::describe, true},
};

constexpr const char* kDomainIds[] = {"unknown", "traffic", "commerce", "reading",
                                      "social", "indoor", "outdoor"};
constexpr const char* kDomainZh[] = {"?", "出行", "消费", "阅读", "社交", "室内", "户外"};
// What tells each domain apart, for the VLM's domain question (the 1B model
// called a handlebar view "outdoor" without these).
constexpr const char* kDomainCues[] = {
    "", "街道、路口、车流，或画面下方有车把、仪表、手套（在骑车）", "店铺柜台、菜单、收款码、用餐",
    "招牌、告示、屏幕、书", "面前有人在交谈", "家里、办公室", "公园、山林、空地，没有车把和道路"};

// COCO class ids (person_detector.cpp coco_class_names).
bool any_of_classes(const SceneResult& s, std::initializer_list<int> ids, int min_count = 1) {
    int n = 0;
    for (const SceneObject& o : s.objects) {
        if (std::find(ids.begin(), ids.end(), o.class_id) != ids.end()) n += o.count;
    }
    return n >= min_count;
}

int count_of(const SceneResult& s, int id) {
    for (const SceneObject& o : s.objects) {
        if (o.class_id == id) return o.count;
    }
    return 0;
}

int max_height_of(const SceneResult& s, int id) {
    for (const SceneObject& o : s.objects) {
        if (o.class_id == id) return o.max_height;
    }
    return 0;
}

const std::initializer_list<int> kVehicles = {1, 2, 3, 5, 7};
const std::initializer_list<int> kSignals = {9, 11};  // traffic light, stop sign
const std::initializer_list<int> kDining = {39, 40, 41, 42, 43, 44, 45, 48, 53, 54, 55, 60};
const std::initializer_list<int> kScreens = {62, 63, 66, 67, 73};
const std::initializer_list<int> kHome = {57, 59, 61, 68, 69, 70, 71, 72};
const std::initializer_list<int> kNature = {14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 58};

bool has_price(const std::string& text) {
    if (text.find("¥") != std::string::npos || text.find("￥") != std::string::npos) return true;
    const std::size_t yuan = text.find("元");
    return yuan != std::string::npos && yuan > 0 && text[yuan - 1] >= '0' && text[yuan - 1] <= '9';
}

struct Guess {
    D domain = D::unknown;
    K kind = K::unknown;
    std::uint8_t confidence = 0;
    std::string why;
};

// The rules, most specific first. Kinds are what is worth acting on, so a
// street with a readable sign is "reading › sign".
Guess rules(const SceneResult& s) {
    QrCode qr{s.qr, classify_qr(s.qr)};
    const TextScript script = text_script(s.text);
    if (s.label == Label::hazard) return {D::traffic, K::vehicle_near, 100, "检测器：近处车辆在正前方"};
    // The road ahead (the MCU's road detector): traffic, and a street when no
    // more specific evidence is in the frame. Text or a code still wins below.
    if (s.label == Label::road && s.text.empty() && s.qr.empty()) {
        return {D::traffic, K::street, 70, "检测器：前方道路"};
    }
    if (!s.qr.empty()) {
        if (qr.kind == QrKind::menu) return Guess{D::commerce, K::menu_price, 95, "二维码：点菜码"};
        return qr.kind == QrKind::payment ? Guess{D::commerce, K::pay_code, 95, "二维码：" + describe_qr(qr)}
                                          : Guess{D::reading, K::link_code, 90, "二维码：" + describe_qr(qr)};
    }
    if (!s.text.empty()) {
        if (has_price(s.text)) return {D::commerce, K::menu_price, 80, "OCR：价格"};
        if (script == TextScript::foreign) return {D::reading, K::foreign_text, 85, "OCR：外文"};
        if (any_of_classes(s, kScreens)) return {D::reading, K::screen_doc, 75, "OCR + 屏幕/书"};
        return {D::reading, K::sign, 80, script == TextScript::brand ? "OCR：品牌名" : "OCR：中文"};
    }
    if (any_of_classes(s, kSignals)) return {D::traffic, K::crossing, 75, "检测器：红绿灯/停车牌"};
    if (s.motion.activity == Activity::riding) {
        std::string why = "IMU：骑行（路面振动、无步频）";
        if (s.motion.speed_kmh >= 0) why += "，手机 GPS " + std::to_string(static_cast<int>(s.motion.speed_kmh + 0.5f)) + " km/h";
        return {D::traffic, K::riding, 80, why};
    }
    if (s.ego_visible) return {D::traffic, K::riding, 70, "画面下方有佩戴者的手/车把"};
    if (s.motion.activity == Activity::in_vehicle) return {D::traffic, K::in_vehicle, 70, "IMU/GPS：乘车"};
    if (any_of_classes(s, kVehicles)) return {D::traffic, K::street, 70, "检测器：车辆"};
    if (count_of(s, 0) == 1 && max_height_of(s, 0) >= 500) {
        return {D::social, K::face_to_face, 70, "检测器：一个人离得很近"};
    }
    if (count_of(s, 0) >= 4) return {D::social, K::crowd, 65, "检测器：多人"};
    if (any_of_classes(s, kDining, 2)) return {D::commerce, K::dining, 60, "检测器：餐具"};
    if (any_of_classes(s, kScreens)) return {D::reading, K::screen_doc, 60, "检测器：屏幕/书"};
    if (any_of_classes(s, kHome)) return {D::indoor, K::home, 60, "检测器：家具家电"};
    if (any_of_classes(s, {56, 64, 65})) return {D::indoor, K::workspace, 55, "检测器：椅子/鼠标"};
    if (any_of_classes(s, kNature)) return {D::outdoor, K::nature, 50, "检测器：动物/植物"};
    // The ambient sound scene (MCU audio classifier): a domain, sometimes a kind.
    switch (s.ambient) {
        case Ambient::vehicle_cabin: return {D::traffic, K::in_vehicle, 60, "环境声：车厢"};
        case Ambient::restaurant: return {D::commerce, K::dining, 55, "环境声：餐厅"};
        case Ambient::nature: return {D::outdoor, K::nature, 50, "环境声：自然"};
        case Ambient::street: return {D::traffic, K::unknown, 45, "环境声：街道"};
        case Ambient::quiet_indoor: return {D::indoor, K::unknown, 45, "环境声：安静室内"};
        case Ambient::unknown: break;
    }
    // Weak hints: someone in view, or the simulated model's label.
    if (count_of(s, 0) > 0 || s.label == Label::person) return {D::social, K::unknown, 35, "有人，但不近"};
    return {D::unknown, K::unknown, 0, "没有可用的证据"};
}

// Rules for the kind once the VLM named the domain.
K kind_in_domain(const SceneResult& s, D domain) {
    switch (domain) {
        case D::traffic:
            if (s.ego_visible || s.motion.activity == Activity::riding) return K::riding;
            if (s.motion.activity == Activity::in_vehicle) return K::in_vehicle;
            if (any_of_classes(s, kVehicles) || count_of(s, 0) > 0 ||
                s.motion.activity == Activity::walking || s.motion.activity == Activity::running) {
                return K::street;
            }
            return K::unknown;
        case D::social:
            return count_of(s, 0) >= 4 ? K::crowd : count_of(s, 0) >= 1 ? K::face_to_face : K::unknown;
        default:
            return K::unknown;
    }
}

}  // namespace

const SceneKindInfo& scene_kind_info(SceneKind kind) {
    for (const SceneKindInfo& k : kKinds) {
        if (k.kind == kind) return k;
    }
    return kKinds[0];
}

const char* domain_id(SceneDomain d) { return kDomainIds[static_cast<int>(d)]; }
const char* domain_zh(SceneDomain d) { return kDomainZh[static_cast<int>(d)]; }

std::vector<SceneKind> kinds_of(SceneDomain domain) {
    std::vector<SceneKind> kinds;
    for (const SceneKindInfo& k : kKinds) {
        if (k.domain == domain && k.kind != K::unknown) kinds.push_back(k.kind);
    }
    return kinds;
}

bool parse_domain(const std::string& id, SceneDomain& domain) {
    for (int i = 1; i < kSceneDomainCount; ++i) {
        if (id == kDomainIds[i]) {
            domain = static_cast<SceneDomain>(i);
            return true;
        }
    }
    return false;
}

bool parse_kind(const std::string& id, SceneKind& kind) {
    for (const SceneKindInfo& k : kKinds) {
        if (k.kind != K::unknown && id == k.id) {
            kind = k.kind;
            return true;
        }
    }
    return false;
}

std::string ScenePath::path() const {
    return std::string(domain_zh(domain)) + " › " + scene_kind_info(kind).zh;
}

ScenePath classify_scene(const SceneResult& scene, SceneDomain vlm_domain, SceneKind vlm_kind) {
    const Guess g = rules(scene);
    ScenePath p;
    p.confidence = g.confidence;
    p.why = g.why;
    if (g.confidence >= kSceneSureConfidence) {
        p.domain = g.domain;
        p.kind = g.kind;
        p.domain_source = p.kind_source = SceneSource::rules;
        return p;
    }
    // The domain alone is known well enough (ambient sound): the kind by rule
    // within it, else only the kind question is left for the VLM.
    if (vlm_domain == D::unknown && g.domain != D::unknown && g.kind == K::unknown &&
        g.confidence >= kSceneDomainConfidence) {
        p.domain = g.domain;
        p.domain_source = SceneSource::rules;
        vlm_domain = g.domain;
    }
    // Unsure: the domain from the VLM when asked, else the weak guess.
    if (p.domain_source == SceneSource::rules && p.domain != D::unknown) {
        // known from the rules (above)
    } else if (vlm_domain != D::unknown) {
        p.domain = vlm_domain;
        p.domain_source = SceneSource::vlm;
    } else if (g.domain != D::unknown) {
        p.domain = g.domain;
        p.domain_source = SceneSource::rules;
    }
    if (vlm_domain == D::unknown) {
        p.next = ScenePath::Next::vlm_domain;
        return p;
    }
    const K by_rule = kind_in_domain(scene, p.domain);
    if (by_rule != K::unknown) {
        p.kind = by_rule;
        p.kind_source = SceneSource::rules;
        return p;
    }
    const SceneKindInfo& info = scene_kind_info(vlm_kind);
    if (vlm_kind != K::unknown && info.domain == p.domain && info.vlm_may_choose) {
        p.kind = vlm_kind;
        p.kind_source = SceneSource::vlm;
        return p;
    }
    if (vlm_kind == K::unknown) p.next = ScenePath::Next::vlm_kind;
    return p;
}

ActionDecision action_for(const ScenePath& path, const SceneResult& scene) {
    ActionDecision d;
    d.action = scene_kind_info(path.kind).action;
    d.why = path.path() + "，" + path.why;
    switch (d.action) {
        case A::scan_pay:
        case A::open_link:
            d.payload = scene.qr;
            break;
        case A::translate:
        case A::read_text:
            d.payload = scene.text;
            break;
        case A::hazard_alert:
            d.payload = scene.caption;
            break;
        default:
            break;
    }
    const bool needs_payload = d.action == A::scan_pay || d.action == A::open_link ||
                               d.action == A::translate || d.action == A::read_text;
    if (needs_payload && d.payload.empty()) d.action = A::describe;  // a VLM label alone
    return d;
}

std::string domain_prompt() {
    std::string text = "【场景大类】这是什么场景？从中选一个：";
    for (int i = 1; i < kSceneDomainCount; ++i) {
        text += std::string(i > 1 ? "；" : "") + kDomainIds[i] + " " + kDomainZh[i] + "（" + kDomainCues[i] + "）";
    }
    return text + "。只输出 JSON。";
}

std::string domain_schema() {
    std::string schema = R"({"type":"object","properties":{"domain":{"type":"string","enum":[)";
    for (int i = 1; i < kSceneDomainCount; ++i) {
        schema += std::string(i > 1 ? "," : "") + "\"" + kDomainIds[i] + "\"";
    }
    return schema + R"(]}},"required":["domain"]})";
}

std::string kind_prompt(SceneDomain domain) {
    std::string text = std::string("【场景小类】这是") + domain_zh(domain) + "场景，从中选一个：";
    bool first = true;
    for (SceneKind k : kinds_of(domain)) {
        const SceneKindInfo& info = scene_kind_info(k);
        if (!info.vlm_may_choose) continue;
        text += std::string(first ? "" : "、") + info.id + " " + info.zh;
        first = false;
    }
    return text + "。只输出 JSON。";
}

std::string kind_schema(SceneDomain domain) {
    std::string schema = R"({"type":"object","properties":{"kind":{"type":"string","enum":[)";
    bool first = true;
    for (SceneKind k : kinds_of(domain)) {
        const SceneKindInfo& info = scene_kind_info(k);
        if (!info.vlm_may_choose) continue;
        schema += std::string(first ? "" : ",") + "\"" + info.id + "\"";
        first = false;
    }
    return schema + R"(]}},"required":["kind"]})";
}

std::string json_enum_value(const std::string& reply, const char* key) {
    const std::string needle = std::string("\"") + key + "\"";
    std::size_t at = reply.find(needle);
    if (at == std::string::npos) return {};
    at = reply.find(':', at + needle.size());
    if (at == std::string::npos) return {};
    const std::size_t open = reply.find('"', at);
    if (open == std::string::npos) return {};
    const std::size_t close = reply.find('"', open + 1);
    if (close == std::string::npos) return {};
    return reply.substr(open + 1, close - open - 1);
}

}  // namespace agent::glasses
