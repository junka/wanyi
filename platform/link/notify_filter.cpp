#include "notify_filter.hpp"

#include "mini_json.hpp"

#include <cstdio>
#include <cstring>

namespace agent::link {
namespace {

namespace json = claude::json;

const char* const kLevelNames[] = {"off", "quiet", "show", "alert", "ring"};
const char* const kLevelZh[] = {"关闭", "只计数", "显示", "提醒", "来电"};

bool has(const FixedText<64>& t, const char* needle) noexcept { return t.contains(needle, std::strlen(needle)); }
template <std::size_t N>
bool has_word(const FixedText<N>& t, const FixedText<24>& w) noexcept {
    return !w.empty() && t.contains(w.c_str(), w.size());
}

bool contains_any(const PhoneNotice& n, const FixedText<24>* words, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (has_word(n.title, words[i]) || has_word(n.subtitle, words[i]) || has_word(n.message, words[i])) {
            return true;
        }
    }
    return false;
}

bool in_quiet(const NotifyRules& r, int minute) noexcept {
    if (!r.quiet_enabled || minute < 0) return false;
    const int from = r.quiet_from, to = r.quiet_to;
    if (from == to) return false;
    return from < to ? (minute >= from && minute < to) : (minute >= from || minute < to);
}

NoticeLevel cap(NoticeLevel level, NoticeLevel most) noexcept { return level > most ? most : level; }

void put(FixedText<96>& line, const char* a, const char* b = "", const char* c = "", const char* d = "",
         const char* e = "") noexcept {
    char buf[448];
    std::snprintf(buf, sizeof(buf), "%s%s%s%s%s", a, b, c, d, e);
    line.assign_prefix(buf, std::strlen(buf));
}

const char* name_of(const PhoneNotice& n) noexcept {
    return !n.app_name.empty() ? n.app_name.c_str() : n.app_id.c_str();
}

std::string hhmm(int minutes) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", (minutes / 60) % 24, minutes % 60);
    return buf;
}

int parse_hhmm(const std::string& s, int fallback) {
    int h = 0, m = 0;
    if (std::sscanf(s.c_str(), "%d:%d", &h, &m) == 2 && h >= 0 && h < 24 && m >= 0 && m < 60) return h * 60 + m;
    return fallback;
}

}  // namespace

const char* notice_level_name(NoticeLevel l) noexcept {
    const auto i = static_cast<std::size_t>(l);
    return i < 5 ? kLevelNames[i] : "off";
}
const char* notice_level_zh(NoticeLevel l) noexcept {
    const auto i = static_cast<std::size_t>(l);
    return i < 5 ? kLevelZh[i] : "关闭";
}
bool parse_notice_level(const char* name, NoticeLevel& out) noexcept {
    if (name == nullptr) return false;
    for (std::size_t i = 0; i < 5; ++i) {
        if (std::strcmp(name, kLevelNames[i]) == 0) {
            out = static_cast<NoticeLevel>(i);
            return true;
        }
    }
    return false;
}

const char* notice_kind_zh(NoticeKind k) noexcept {
    switch (k) {
        case NoticeKind::call: return "来电";
        case NoticeKind::missed_call: return "未接来电";
        case NoticeKind::voicemail: return "语音留言";
        case NoticeKind::sms: return "短信";
        case NoticeKind::im: return "聊天";
        case NoticeKind::schedule: return "日程";
        case NoticeKind::email: return "邮件";
        case NoticeKind::other: break;
    }
    return "通知";
}

NoticeKind classify_notice(const PhoneNotice& n, bool im_calls) noexcept {
    switch (n.category) {
        case AncsCategory::incoming_call: return NoticeKind::call;
        case AncsCategory::missed_call: return NoticeKind::missed_call;
        case AncsCategory::voicemail: return NoticeKind::voicemail;
        default: break;
    }
    const bool chat_app = has(n.app_id, "com.tencent.xin") || has(n.app_id, "com.tencent.mqq");
    if (chat_app && im_calls) {
        static const char* const kCall[] = {"语音通话", "视频通话", "邀请你通话", "voice call", "video call"};
        for (const char* w : kCall) {
            if (n.message.contains(w, std::strlen(w)) || n.title.contains(w, std::strlen(w))) return NoticeKind::call;
        }
    }
    if (n.app_id.equals("com.apple.MobileSMS")) return NoticeKind::sms;
    if (n.category == AncsCategory::schedule || n.app_id.equals("com.apple.mobilecal") ||
        n.app_id.equals("com.apple.reminders") || n.app_id.equals("com.apple.mobiletimer")) {
        return NoticeKind::schedule;
    }
    if (n.category == AncsCategory::email) return NoticeKind::email;
    if (n.category == AncsCategory::social || chat_app) return NoticeKind::im;
    return NoticeKind::other;
}

NotifyRules NotifyRules::defaults() noexcept {
    NotifyRules r;
    using L = NoticeLevel;
    r.category = {L::show,  L::ring,  L::show, L::show, L::show,  L::alert,
                  L::quiet, L::off,   L::quiet, L::show, L::quiet, L::off};
    for (const char* w : {"紧急", "验证码", "取件码"}) r.add_important(w);
    for (const char* w : {"退订", "【广告】"}) r.add_ignore(w);
    return r;
}

bool NotifyRules::set_app(const char* app_id, NoticeLevel level) noexcept {
    for (std::size_t i = 0; i < app_count; ++i) {
        if (apps[i].app_id.equals(app_id)) {
            apps[i].level = level;
            return true;
        }
    }
    if (app_count == apps.size() || !apps[app_count].app_id.assign(app_id)) return false;
    apps[app_count++].level = level;
    return true;
}

bool NotifyRules::clear_app(const char* app_id) noexcept {
    for (std::size_t i = 0; i < app_count; ++i) {
        if (apps[i].app_id.equals(app_id)) {
            apps[i] = apps[--app_count];
            apps[app_count] = AppRule{};
            return true;
        }
    }
    return false;
}

const NotifyRules::AppRule* NotifyRules::app(const char* app_id) const noexcept {
    for (std::size_t i = 0; i < app_count; ++i) {
        if (apps[i].app_id.equals(app_id)) return &apps[i];
    }
    return nullptr;
}

bool NotifyRules::add_important(const char* word) noexcept {
    return important_count < important.size() && important[important_count].assign(word) && ++important_count;
}
bool NotifyRules::add_ignore(const char* word) noexcept {
    return ignore_count < ignore.size() && ignore[ignore_count].assign(word) && ++ignore_count;
}

NotifyAppStat& NotifyFilter::stat_for(const PhoneNotice& n, std::uint32_t now_ms) noexcept {
    for (std::size_t i = 0; i < stat_count_; ++i) {
        if (stats_[i].app_id.equals(n.app_id.c_str())) {
            if (stats_[i].name.empty() && !n.app_name.empty()) stats_[i].name = n.app_name;
            return stats_[i];
        }
    }
    std::size_t slot = stat_count_;
    if (slot == stats_.size()) {  // full: reuse the app seen least
        slot = 0;
        for (std::size_t i = 1; i < stats_.size(); ++i) {
            if (stats_[i].count < stats_[slot].count) slot = i;
        }
    } else {
        ++stat_count_;
    }
    stats_[slot] = NotifyAppStat{};
    stats_[slot].app_id = n.app_id;
    stats_[slot].name = n.app_name;
    stats_[slot].window_start_ms = now_ms;
    return stats_[slot];
}

NoticeDecision NotifyFilter::decide(const PhoneNotice& n, std::uint32_t now_ms, int minute, bool worn) noexcept {
    NoticeDecision d;
    d.kind = classify_notice(n, rules_.im_calls);
    const bool call = d.kind == NoticeKind::call;
    // 1. The app's rule, else the category's (an IM call counts as a call).
    const NotifyRules::AppRule* app = rules_.app(n.app_id.c_str());
    const AncsCategory category = call ? AncsCategory::incoming_call : n.category;
    NoticeLevel level = rules_.category[static_cast<std::size_t>(category)];
    d.reason = "分类";
    if (app != nullptr) {
        level = (call && app->level != NoticeLevel::off) ? rules_.category[1] : app->level;
        d.reason = "App 设置";
    }
    bool important = false;
    if (!rules_.enabled) {
        level = NoticeLevel::off;
        d.reason = "未开启";
    } else if (level != NoticeLevel::off) {
        // 2. Keywords: ignore beats important; calls are never dropped by words.
        if (!call && contains_any(n, rules_.ignore.data(), rules_.ignore_count)) {
            level = NoticeLevel::off;
            d.reason = "忽略词";
        } else if (contains_any(n, rules_.important.data(), rules_.important_count)) {
            if (level < NoticeLevel::alert) level = NoticeLevel::alert;
            important = true;
            d.reason = "重要词";
        } else if ((n.flags & kAncsImportant) != 0 && level == NoticeLevel::show) {
            level = NoticeLevel::alert;
            d.reason = "系统标为重要";
        }
        if ((n.flags & kAncsSilent) != 0 && !important && !call) level = cap(level, NoticeLevel::show);
        // 3. Quiet hours.
        if (in_quiet(rules_, minute) && !(call && rules_.quiet_allow_calls) && level > NoticeLevel::quiet) {
            level = NoticeLevel::quiet;
            d.reason = "免打扰时段";
        }
    }
    // 4. Burst limit per app (calls and important ones always pass).
    NotifyAppStat& stat = stat_for(n, now_ms);
    if (now_ms - stat.window_start_ms > static_cast<std::uint32_t>(rules_.burst_window_s) * 1000u) {
        stat.window_start_ms = now_ms;
        stat.window_count = 0;
    }
    ++stat.window_count;
    if (rules_.burst_max > 0 && stat.window_count > rules_.burst_max && !call && !important &&
        level > NoticeLevel::quiet) {
        level = NoticeLevel::quiet;
        d.reason = "刷屏限流";
    }
    // 5. Nobody to show it to.
    if (rules_.only_when_worn && !worn && level != NoticeLevel::off) {
        level = NoticeLevel::off;
        d.reason = "未佩戴";
    }
    d.level = level;
    ++stat.count;
    if (level >= NoticeLevel::show) {
        ++stat.shown;
    } else {
        ++stat.filtered;
    }
    stats_changed_ = true;

    // The display line and what to say.
    const char* who = n.title.empty() ? name_of(n) : n.title.c_str();
    switch (d.kind) {
        case NoticeKind::call:
            if (n.category == AncsCategory::incoming_call) {
                put(d.line, "来电 ", who);
            } else {
                put(d.line, name_of(n), " ", who, n.message.contains("视频", 6) ? " 视频通话" : " 语音通话");
            }
            break;
        case NoticeKind::missed_call: put(d.line, "未接来电 ", who); break;
        case NoticeKind::voicemail: put(d.line, "语音留言 ", who); break;
        case NoticeKind::sms: put(d.line, "短信 ", who, "：", n.message.c_str()); break;
        case NoticeKind::schedule:
            put(d.line, n.title.empty() ? name_of(n) : n.title.c_str(), n.message.empty() ? "" : " ", n.message.c_str());
            break;
        default:
            if (n.title.empty() || n.title.equals(name_of(n))) {  // "淘宝：降价了", not "淘宝 淘宝：…"
                put(d.line, name_of(n), "：", n.message.c_str());
            } else {
                put(d.line, name_of(n), " ", who, "：", n.message.c_str());
            }
            break;
    }
    if (level == NoticeLevel::ring) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s%s", who, n.category == AncsCategory::incoming_call ? "来电" : "的语音通话");
        d.speech.assign_prefix(buf, std::strlen(buf));
    } else if (important && level >= NoticeLevel::alert) {
        d.speech.assign_prefix(d.line.c_str(), d.line.size());
    }
    return d;
}

// ------------------------------------------------------------------ JSON

std::string write_notify_rules(const NotifyRules& r) {
    std::string o = "{\"enabled\":";
    o += r.enabled ? "true" : "false";
    o += ",\"categories\":{";
    for (std::size_t i = 0; i < kAncsCategoryCount; ++i) {
        if (i > 0) o += ',';
        json::append_string(o, ancs_category_name(static_cast<AncsCategory>(i)));
        o += ':';
        json::append_string(o, notice_level_name(r.category[i]));
    }
    o += "},\"apps\":{";
    for (std::size_t i = 0; i < r.app_count; ++i) {
        if (i > 0) o += ',';
        json::append_string(o, r.apps[i].app_id.c_str(), r.apps[i].app_id.size());
        o += ':';
        json::append_string(o, notice_level_name(r.apps[i].level));
    }
    const auto words = [&o](const char* key, const NotifyRules::Word* w, std::size_t n) {
        o += ",\"";
        o += key;
        o += "\":[";
        for (std::size_t i = 0; i < n; ++i) {
            if (i > 0) o += ',';
            json::append_string(o, w[i].c_str(), w[i].size());
        }
        o += ']';
    };
    o += '}';
    words("important", r.important.data(), r.important_count);
    words("ignore", r.ignore.data(), r.ignore_count);
    o += ",\"quiet\":{\"enabled\":";
    o += r.quiet_enabled ? "true" : "false";
    o += ",\"from\":\"" + hhmm(r.quiet_from) + "\",\"to\":\"" + hhmm(r.quiet_to) + "\",\"calls\":";
    o += r.quiet_allow_calls ? "true" : "false";
    o += "},\"burst\":{\"max\":" + std::to_string(r.burst_max) + ",\"window_s\":" + std::to_string(r.burst_window_s) + "}";
    o += ",\"im_calls\":";
    o += r.im_calls ? "true" : "false";
    o += ",\"only_when_worn\":";
    o += r.only_when_worn ? "true" : "false";
    o += '}';
    return o;
}

bool read_notify_rules(const json::Value& v, NotifyRules& r) {
    if (v.kind != json::Value::Kind::object) return false;
    const auto flag = [&v](const json::Value& obj, const char* key, bool& out) {
        (void)v;
        if (const json::Value* b = obj.get(key); b != nullptr && b->kind == json::Value::Kind::boolean) out = b->boolean;
    };
    flag(v, "enabled", r.enabled);
    flag(v, "im_calls", r.im_calls);
    flag(v, "only_when_worn", r.only_when_worn);
    if (const json::Value* c = v.get("categories"); c != nullptr && c->kind == json::Value::Kind::object) {
        for (const auto& kv : c->object) {
            AncsCategory cat;
            NoticeLevel level;
            if (parse_ancs_category(kv.first.c_str(), cat) && parse_notice_level(kv.second.str().c_str(), level)) {
                r.category[static_cast<std::size_t>(cat)] = level;
            }
        }
    }
    if (const json::Value* a = v.get("apps"); a != nullptr && a->kind == json::Value::Kind::object) {
        r.app_count = 0;
        r.apps = {};
        for (const auto& kv : a->object) {
            NoticeLevel level;
            if (parse_notice_level(kv.second.str().c_str(), level)) r.set_app(kv.first.c_str(), level);
        }
    }
    const auto words = [&v](const char* key, NotifyRules::Word* out, std::size_t cap, std::size_t& count) {
        const json::Value* list = v.get(key);
        if (list == nullptr || list->kind != json::Value::Kind::array) return;
        count = 0;
        for (const json::Value& w : list->array) {
            if (count < cap && !w.str().empty()) {
                out[count].assign_prefix(w.str().c_str(), w.str().size());
                ++count;
            }
        }
    };
    words("important", r.important.data(), r.important.size(), r.important_count);
    words("ignore", r.ignore.data(), r.ignore.size(), r.ignore_count);
    if (const json::Value* q = v.get("quiet"); q != nullptr && q->kind == json::Value::Kind::object) {
        flag(*q, "enabled", r.quiet_enabled);
        flag(*q, "calls", r.quiet_allow_calls);
        if (const json::Value* f = q->get("from")) r.quiet_from = static_cast<std::uint16_t>(parse_hhmm(f->str(), r.quiet_from));
        if (const json::Value* t = q->get("to")) r.quiet_to = static_cast<std::uint16_t>(parse_hhmm(t->str(), r.quiet_to));
    }
    if (const json::Value* b = v.get("burst"); b != nullptr && b->kind == json::Value::Kind::object) {
        if (const json::Value* m = b->get("max"); m != nullptr && m->kind == json::Value::Kind::number) {
            r.burst_max = static_cast<std::uint8_t>(m->number < 0 ? 0 : m->number > 255 ? 255 : m->number);
        }
        if (const json::Value* w = b->get("window_s"); w != nullptr && w->kind == json::Value::Kind::number) {
            r.burst_window_s = static_cast<std::uint16_t>(w->number < 1 ? 1 : w->number > 3600 ? 3600 : w->number);
        }
    }
    return true;
}

std::string notify_rules_frame(const NotifyRules& rules) {
    return "{\"type\":\"notify_rules\",\"rules\":" + write_notify_rules(rules) + "}";
}

std::string notice_frame(const PhoneNotice& notice, AncsEvent event) {
    std::string o = "{\"type\":\"notice\",\"event\":";
    json::append_string(o, event == AncsEvent::removed   ? "removed"
                          : event == AncsEvent::modified ? "modified"
                                                         : "added");
    o += ",\"uid\":" + std::to_string(notice.uid);
    // The ANCS flags the filter reads (important promotes to alert, silent caps
    // at show). Android has no ANCS, so its sender sets these from the
    // notification's priority / silent state.
    o += ",\"flags\":" + std::to_string(notice.flags);
    o += ",\"category\":";
    json::append_string(o, ancs_category_name(notice.category));
    o += ",\"app\":";
    json::append_string(o, notice.app_id.c_str(), notice.app_id.size());
    o += ",\"name\":";
    json::append_string(o, notice.app_name.c_str(), notice.app_name.size());
    o += ",\"title\":";
    json::append_string(o, notice.title.c_str(), notice.title.size());
    o += ",\"subtitle\":";
    json::append_string(o, notice.subtitle.c_str(), notice.subtitle.size());
    o += ",\"message\":";
    json::append_string(o, notice.message.c_str(), notice.message.size());
    o += '}';
    return o;
}

bool read_notice(const json::Value& frame, PhoneNotice& notice, AncsEvent& event) {
    notice = PhoneNotice{};
    const json::Value* event_value = frame.get("event");
    if (event_value != nullptr && event_value->str() == "removed") {
        event = AncsEvent::removed;
    } else if (event_value != nullptr && event_value->str() == "modified") {
        event = AncsEvent::modified;
    } else {
        event = AncsEvent::added;
    }
    const json::Value* uid = frame.get("uid");
    if (uid == nullptr || uid->kind != json::Value::Kind::number || uid->number < 0 ||
        uid->number > 4294967295.0) {
        return false;
    }
    notice.uid = static_cast<std::uint32_t>(uid->number);
    if (event == AncsEvent::removed) {
        // The rest is irrelevant when the notification goes away (and may have
        // been dropped by the sender to keep the frame small).
        return true;
    }
    const json::Value* app = frame.get("app");
    if (app == nullptr || app->str().empty() ||
        !notice.app_id.assign(app->str().c_str(), app->str().size())) {
        return false;
    }
    const json::Value* flags = frame.get("flags");
    if (flags != nullptr) {
        if (flags->kind != json::Value::Kind::number || flags->number < 0 ||
            flags->number > 255) {
            return false;
        }
        notice.flags = static_cast<std::uint8_t>(flags->number);
    }
    const json::Value* category = frame.get("category");
    if (category != nullptr && !category->str().empty() &&
        category->str() != "other" &&
        !parse_ancs_category(category->str().c_str(), notice.category)) {
        return false;  // An unknown category is a protocol error, not "other".
    }
    // Optional fields: absent reads as empty; present but not a string, or too
    // long, fails, the same strictness as every other codec here.
    const auto text = [&frame](const char* key, auto& out) {
        const json::Value* v = frame.get(key);
        if (v == nullptr) {
            return true;
        }
        return v->kind == json::Value::Kind::string && out.assign(v->string.c_str(), v->string.size());
    };
    return text("name", notice.app_name) && text("title", notice.title) &&
           text("subtitle", notice.subtitle) && text("message", notice.message);
}

std::string notify_stats_frame(const NotifyFilter& filter) {
    std::string o = "{\"type\":\"notify_stats\",\"apps\":[";
    for (std::size_t i = 0; i < filter.stat_count(); ++i) {
        const NotifyAppStat& s = filter.stat(i);
        if (i > 0) o += ',';
        o += "{\"id\":";
        json::append_string(o, s.app_id.c_str(), s.app_id.size());
        o += ",\"name\":";
        json::append_string(o, s.name.c_str(), s.name.size());
        o += ",\"count\":" + std::to_string(s.count) + ",\"shown\":" + std::to_string(s.shown) +
             ",\"filtered\":" + std::to_string(s.filtered) + "}";
    }
    return o + "]}";
}

bool read_notify_stats(const json::Value& frame, std::vector<NotifyStatRow>& rows) {
    const json::Value* apps = frame.get("apps");
    if (apps == nullptr || apps->kind != json::Value::Kind::array) return false;
    rows.clear();
    for (const json::Value& a : apps->array) {
        NotifyStatRow row;
        row.app_id = a.get("id") != nullptr ? a.get("id")->str() : "";
        row.name = a.get("name") != nullptr ? a.get("name")->str() : "";
        const auto num = [&a](const char* key) -> std::uint32_t {
            const json::Value* n = a.get(key);
            return n != nullptr && n->kind == json::Value::Kind::number && n->number > 0 ? static_cast<std::uint32_t>(n->number) : 0;
        };
        row.count = num("count");
        row.shown = num("shown");
        row.filtered = num("filtered");
        if (!row.app_id.empty()) rows.push_back(std::move(row));
    }
    return true;
}

}  // namespace agent::link
