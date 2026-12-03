#include "phone_lookup.hpp"

#include <cctype>
#include <cstdio>
#include <initializer_list>

namespace agent::link {
namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == ',' || s[b] == ':' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == ',' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

// Strips a leading word from s (case already folded); true when found.
bool take_prefix(std::string& s, std::initializer_list<const char*> words) {
    for (const char* w : words) {
        const std::string word(w);
        if (s.compare(0, word.size(), word) == 0) {
            s = trim(s.substr(word.size()));
            return true;
        }
    }
    return false;
}

// Removes every occurrence of the words; true when any was there.
bool remove_words(std::string& s, std::initializer_list<const char*> words) {
    bool found = false;
    for (const char* w : words) {
        const std::string word(w);
        std::size_t at;
        while ((at = s.find(word)) != std::string::npos) {
            s.erase(at, word.size());
            found = true;
        }
    }
    s = trim(s);
    return found;
}

const char* source_name(LookupSource s) {
    switch (s) {
        case LookupSource::calendar: return "日历";
        case LookupSource::reminders: return "提醒事项";
        case LookupSource::contacts: return "通讯录";
        case LookupSource::device: return "设备信息";
        case LookupSource::music: return "音乐";
        case LookupSource::health: return "健康";
        case LookupSource::nearby: return "附近地点";
        case LookupSource::none: break;
    }
    return "";
}

std::string access_text(LookupAccess a, LookupSource s) {
    const std::string name = source_name(s);
    switch (a) {
        case LookupAccess::denied: return "没有" + name + "权限，可在 设置 › 隐私与安全性 中开启";
        case LookupAccess::requested: return "已请求" + name + "权限，用户允许后再查一次";
        case LookupAccess::unavailable: return "这台设备不能读取" + name;
        case LookupAccess::ok: break;
    }
    return {};
}

// head + items joined by "；", within cap; "…等 N 项" when some do not fit.
std::string fit(const std::string& head, const std::vector<std::string>& items, std::size_t cap) {
    std::string out = head;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string piece = (i == 0 ? "" : "；") + items[i];
        const bool last = i + 1 == items.size();
        const std::size_t reserve = last ? 0 : 16;  // "…等 NN 项"
        if (out.size() + piece.size() + reserve > cap) {
            if (i == 0) {  // not even one: cut it
                out += piece;
                break;
            }
            out += "…等 " + std::to_string(items.size()) + " 项";
            break;
        }
        out += piece;
    }
    return out.substr(0, utf8_cut(out, cap));
}

std::string range_label(const LookupQuery& q) {
    if (q.next) return "接下来";
    if (!q.text.empty()) return "30 天内含“" + q.text + "”的日程";
    if (q.days == 1 && q.from_day == 0) return "今天";
    if (q.days == 1 && q.from_day == 1) return "明天";
    if (q.days == 1 && q.from_day == 2) return "后天";
    return std::to_string(q.days) + " 天内";
}

std::string calendar(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    std::vector<PhoneEvent> events;
    const LookupAccess a = lookup.events(q.from_day, q.days, q.next, q.text, events);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    const std::string label = range_label(q);
    if (events.empty()) return label + (q.text.empty() ? "没有日程" : "：没有");
    if (q.next) events.resize(1);
    std::vector<std::string> items;
    for (const PhoneEvent& e : events) {
        std::string item = e.when + " " + e.title;
        if (!e.location.empty()) item += "（" + e.location + "）";
        items.push_back(item);
    }
    const std::string head = q.next ? "接下来：" : label + " " + std::to_string(events.size()) + " 项：";
    return fit(head, items, cap);
}

std::string reminders(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    std::vector<PhoneReminder> list;
    const LookupAccess a = lookup.reminders(q.text, list);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    if (list.empty()) return q.text.empty() ? "没有未完成的提醒事项" : "没有含“" + q.text + "”的提醒事项";
    std::vector<std::string> items;
    for (const PhoneReminder& r : list) items.push_back(r.due.empty() ? r.title : r.title + "（" + r.due + "）");
    return fit("未完成 " + std::to_string(list.size()) + " 项：", items, cap);
}

std::string contacts(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    if (q.text.empty()) return "要查哪位联系人？参数写 contacts <名字>";
    std::vector<PhoneContact> list;
    const LookupAccess a = lookup.contacts(q.text, q.want_phone, list);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    if (list.empty()) return "通讯录里没有“" + q.text + "”";
    std::vector<std::string> items;
    for (const PhoneContact& c : list) {
        std::string item = c.name;
        if (!c.org.empty()) item += "（" + c.org + "）";
        if (q.want_phone && !c.phone.empty()) item += " " + c.phone;
        items.push_back(item);
    }
    return fit("找到 " + std::to_string(list.size()) + " 位：", items, cap);
}

std::string device(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    PhoneDevice d;
    const LookupAccess a = lookup.device(d);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    std::vector<std::string> parts;
    std::string head = d.model;
    if (!d.os.empty()) head += (head.empty() ? "" : " ") + d.os;
    if (!head.empty()) parts.push_back(head);
    if (d.battery_percent >= 0) {
        parts.push_back("电量 " + std::to_string(d.battery_percent) + "%" + (d.charging ? "（充电中）" : ""));
    }
    if (d.low_power) parts.push_back("低电量模式");
    if (d.free_storage_gb >= 0) {
        char line[48];
        std::snprintf(line, sizeof(line), "可用存储 %.0f GB", d.free_storage_gb);
        parts.push_back(line);
    }
    if (!d.network.empty()) parts.push_back("网络 " + d.network);
    if (!d.thermal.empty()) parts.push_back("温度" + d.thermal);
    std::string out;
    for (const std::string& p : parts) out += (out.empty() ? "" : "，") + p;
    return out.substr(0, utf8_cut(out, cap));
}

// Now playing.
std::string music(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    PhoneMusic m;
    const LookupAccess a = lookup.music(m);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    if (m.title.empty()) return "现在没有在播放音乐";
    std::string out = (m.playing ? "正在播放：" : "暂停：") + m.title;
    if (!m.artist.empty()) out += " — " + m.artist;
    if (!m.album.empty()) out += "（" + m.album + "）";
    return out.substr(0, utf8_cut(out, cap));
}

// Today's activity and the current workout.
std::string health(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    PhoneHealth h;
    const LookupAccess a = lookup.health(h);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    std::vector<std::string> parts;
    if (h.steps_today >= 0) parts.push_back("今天 " + std::to_string(h.steps_today) + " 步");
    if (h.walking_distance_km >= 0) {
        char d[40];
        std::snprintf(d, sizeof(d), "步行 %.1f km", h.walking_distance_km);
        parts.push_back(d);
    }
    if (h.heart_rate_bpm > 0) parts.push_back("心率 " + std::to_string(h.heart_rate_bpm) + " bpm");
    if (h.resting_hr_bpm > 0) parts.push_back("静息 " + std::to_string(h.resting_hr_bpm) + " bpm");
    if (!h.workout.empty()) parts.push_back("运动中：" + h.workout);
    if (parts.empty()) return "健康数据暂时没有可读的";
    std::string out;
    for (const std::string& p : parts) out += (out.empty() ? "" : "，") + p;
    return out.substr(0, utf8_cut(out, cap));
}

// Places near the wearer.
std::string nearby(IPhoneLookup& lookup, const LookupQuery& q, std::size_t cap) {
    std::vector<PhoneNearby> list;
    const LookupAccess a = lookup.nearby(q.text, cap, list);
    if (a != LookupAccess::ok) return access_text(a, q.source);
    if (list.empty()) return q.text.empty() ? "附近没有找到地点" : "附近没有找到“" + q.text + "”";
    std::vector<std::string> items;
    for (const PhoneNearby& p : list) {
        std::string item = p.name;
        if (!p.category.empty()) item += "（" + p.category + "）";
        if (p.distance_m >= 0) item += " " + std::to_string(p.distance_m) + " m";
        items.push_back(item);
    }
    return fit("附近 " + std::to_string(list.size()) + " 处：", items, cap);
}

}  // namespace

std::size_t utf8_cut(const std::string& s, std::size_t n) {
    if (s.size() <= n) return s.size();
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return n;
}

LookupQuery parse_lookup(const std::string& arg) {
    LookupQuery q;
    std::string s = trim(lower_ascii(arg));
    if (take_prefix(s, {"calendar", "events", "event", "schedule", "日程", "日历", "安排"})) {
        q.source = LookupSource::calendar;
        if (s.empty() || take_prefix(s, {"today", "今天", "今日"})) {
            q.from_day = 0, q.days = 1;
        } else if (take_prefix(s, {"tomorrow", "明天"})) {
            q.from_day = 1, q.days = 1;
        } else if (take_prefix(s, {"后天"})) {
            q.from_day = 2, q.days = 1;
        } else if (take_prefix(s, {"week", "本周", "这周", "一周", "7 days", "7天"})) {
            q.from_day = 0, q.days = 7;
        } else if (take_prefix(s, {"next", "upcoming", "下一个", "接下来", "最近"})) {
            q.from_day = 0, q.days = 30, q.next = true;
        } else {
            q.from_day = 0, q.days = 30, q.text = s;
        }
    } else if (take_prefix(s, {"reminders", "reminder", "todo", "todos", "提醒事项", "提醒", "待办"})) {
        q.source = LookupSource::reminders;
        q.text = s;
    } else if (take_prefix(s, {"contacts", "contact", "联系人", "通讯录"})) {
        q.source = LookupSource::contacts;
        q.want_phone = remove_words(s, {"phone numbers", "phone number", "phone", "号码", "电话", "手机号"});
        q.text = s;
    } else if (take_prefix(s, {"device", "battery", "storage", "network", "设备", "电量", "存储", "网络"})) {
        q.source = LookupSource::device;
    } else if (take_prefix(s, {"music", "song", "now playing", "playing", "音乐", "歌", "在放", "正在放"})) {
        q.source = LookupSource::music;
    } else if (take_prefix(s, {"health", "steps", "heart", "workout", "健康", "步数", "心率", "运动"})) {
        q.source = LookupSource::health;
    } else if (take_prefix(s, {"nearby", "near", "places", "附近", "周围", "周边"})) {
        q.source = LookupSource::nearby;
        q.text = s;
    }
    return q;
}

std::string run_phone_lookup(IPhoneLookup& lookup, const std::string& arg, std::size_t cap) {
    const LookupQuery q = parse_lookup(arg);
    switch (q.source) {
        case LookupSource::calendar: return calendar(lookup, q, cap);
        case LookupSource::reminders: return reminders(lookup, q, cap);
        case LookupSource::contacts: return contacts(lookup, q, cap);
        case LookupSource::device: return device(lookup, q, cap);
        case LookupSource::music: return music(lookup, q, cap);
        case LookupSource::health: return health(lookup, q, cap);
        case LookupSource::nearby: return nearby(lookup, q, cap);
        case LookupSource::none: break;
    }
    return "用法：calendar today|tomorrow|week|next|<关键词>；reminders [关键词]；contacts <名字> [phone]；"
           "device；music；health；nearby [关键词]";
}

}  // namespace agent::link
