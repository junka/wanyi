#include "ancs.hpp"

#include <cstring>

namespace agent::link {
namespace {

const char* const kCategoryNames[kAncsCategoryCount] = {
    "other", "incoming_call", "missed_call", "voicemail", "social", "schedule",
    "email", "news", "health_fitness", "business_finance", "location", "entertainment",
};
const char* const kCategoryZh[kAncsCategoryCount] = {
    "其他", "来电", "未接来电", "语音留言", "社交消息", "日程提醒",
    "邮件", "新闻", "健康运动", "金融商务", "位置", "娱乐",
};

std::uint16_t le16(const std::uint8_t* p) noexcept { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
std::uint32_t le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
void put16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}
void put32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}

constexpr std::uint32_t kAnswerTimeoutMs = 2000;

}  // namespace

const char* ancs_category_name(AncsCategory c) noexcept {
    const auto i = static_cast<std::size_t>(c);
    return i < kAncsCategoryCount ? kCategoryNames[i] : "other";
}

const char* ancs_category_zh(AncsCategory c) noexcept {
    const auto i = static_cast<std::size_t>(c);
    return i < kAncsCategoryCount ? kCategoryZh[i] : "其他";
}

bool parse_ancs_category(const char* name, AncsCategory& out) noexcept {
    if (name == nullptr) return false;
    for (std::size_t i = 0; i < kAncsCategoryCount; ++i) {
        if (std::strcmp(name, kCategoryNames[i]) == 0) {
            out = static_cast<AncsCategory>(i);
            return true;
        }
    }
    return false;
}

bool parse_ancs_source(const std::uint8_t* d, std::size_t size, AncsSourceEvent& out) noexcept {
    if (d == nullptr || size < kAncsSourceSize || d[0] > 2) return false;
    out.event = static_cast<AncsEvent>(d[0]);
    out.flags = d[1];
    out.category = d[2] < kAncsCategoryCount ? static_cast<AncsCategory>(d[2]) : AncsCategory::other;
    out.category_count = d[3];
    out.uid = le32(d + 4);
    return true;
}

void write_ancs_source(const AncsSourceEvent& e, std::uint8_t out[kAncsSourceSize]) noexcept {
    out[0] = static_cast<std::uint8_t>(e.event);
    out[1] = e.flags;
    out[2] = static_cast<std::uint8_t>(e.category);
    out[3] = e.category_count;
    put32(out + 4, e.uid);
}

std::size_t ancs_get_notification_attributes(std::uint32_t uid, std::uint8_t* out, std::size_t cap) noexcept {
    // command, uid, app id, title(max), subtitle(max), message(max)
    constexpr std::size_t kSize = 1 + 4 + 1 + 3 + 3 + 3;
    if (out == nullptr || cap < kSize) return 0;
    std::size_t n = 0;
    out[n++] = static_cast<std::uint8_t>(AncsCommand::get_notification_attributes);
    put32(out + n, uid);
    n += 4;
    out[n++] = static_cast<std::uint8_t>(AncsAttr::app_identifier);
    out[n++] = static_cast<std::uint8_t>(AncsAttr::title);
    put16(out + n, kAncsTitleMax);
    n += 2;
    out[n++] = static_cast<std::uint8_t>(AncsAttr::subtitle);
    put16(out + n, kAncsSubtitleMax);
    n += 2;
    out[n++] = static_cast<std::uint8_t>(AncsAttr::message);
    put16(out + n, kAncsMessageMax);
    n += 2;
    return n;
}

std::size_t ancs_get_app_attributes(const char* app_id, std::uint8_t* out, std::size_t cap) noexcept {
    if (app_id == nullptr || out == nullptr) return 0;
    const std::size_t len = std::strlen(app_id);
    if (cap < 1 + len + 1 + 1) return 0;
    std::size_t n = 0;
    out[n++] = static_cast<std::uint8_t>(AncsCommand::get_app_attributes);
    std::memcpy(out + n, app_id, len);
    n += len;
    out[n++] = 0;
    out[n++] = kAncsAppDisplayName;
    return n;
}

// ---------------------------------------------------------------- client

void AncsClient::on_notification_source(const std::uint8_t* data, std::size_t size) noexcept {
    AncsSourceEvent e;
    if (!parse_ancs_source(data, size, e)) return;
    if (e.event == AncsEvent::removed) {
        // Drop it from the queue if it is still waiting.
        for (std::size_t i = 0; i < count_; ++i) {
            Pending& p = queue_[(head_ + i) % queue_.size()];
            if (p.source.uid == e.uid) p.source.event = AncsEvent::removed;
        }
        listener_.on_removed(e.uid);
        return;
    }
    if (skip_preexisting_ && (e.flags & kAncsPreExisting) != 0) return;
    if (count_ == queue_.size()) {
        ++dropped_;  // the oldest waiting one goes
        head_ = (head_ + 1) % queue_.size();
        --count_;
    }
    queue_[(head_ + count_) % queue_.size()].source = e;
    ++count_;
    send_next();
}

void AncsClient::send_next() noexcept {
    while (waiting_ == Waiting::none && count_ > 0) {
        const Pending p = queue_[head_];
        head_ = (head_ + 1) % queue_.size();
        --count_;
        if (p.source.event == AncsEvent::removed) continue;  // gone before we asked
        std::uint8_t cmd[32];
        const std::size_t n = ancs_get_notification_attributes(p.source.uid, cmd, sizeof(cmd));
        current_ = PhoneNotice{};
        current_.uid = p.source.uid;
        current_.category = p.source.category;
        current_.flags = p.source.flags;
        current_event_ = p.source.event;
        buffered_ = 0;
        if (!transport_.write_control(cmd, n)) {
            ++dropped_;
            continue;
        }
        waiting_ = Waiting::notification;
        sent_at_ = now_;
        timing_ = true;
    }
}

void AncsClient::on_data_source(const std::uint8_t* data, std::size_t size) noexcept {
    if (waiting_ == Waiting::none || data == nullptr) return;
    if (buffered_ + size > buffer_.size()) {  // larger than we asked for: give up on it
        ++dropped_;
        waiting_ = Waiting::none;
        buffered_ = 0;
        send_next();
        return;
    }
    std::memcpy(buffer_.data() + buffered_, data, size);
    buffered_ += size;
    const bool done = waiting_ == Waiting::notification ? parse_notification_response() : parse_app_response();
    if (done) finish();
}

// command(1) uid(4) then id(1) len(2) value... for the four attributes asked.
bool AncsClient::parse_notification_response() noexcept {
    const std::uint8_t* b = buffer_.data();
    if (buffered_ < 5) return false;
    if (b[0] != static_cast<std::uint8_t>(AncsCommand::get_notification_attributes) || le32(b + 1) != current_.uid) {
        buffered_ = 0;  // not ours; wait for the right one (or the timeout)
        return false;
    }
    std::size_t at = 5;
    int seen = 0;
    while (seen < 4) {
        if (at + 3 > buffered_) return false;
        const std::uint8_t id = b[at];
        const std::uint16_t len = le16(b + at + 1);
        if (at + 3 + len > buffered_) return false;
        const char* value = reinterpret_cast<const char*>(b + at + 3);
        switch (static_cast<AncsAttr>(id)) {
            case AncsAttr::app_identifier: current_.app_id.assign_prefix(value, len); break;
            case AncsAttr::title: current_.title.assign_prefix(value, len); break;
            case AncsAttr::subtitle: current_.subtitle.assign_prefix(value, len); break;
            case AncsAttr::message: current_.message.assign_prefix(value, len); break;
            default: break;
        }
        at += 3 + len;
        ++seen;
    }
    return true;
}

// command(1) app id\0 then id(1) len(2) display name.
bool AncsClient::parse_app_response() noexcept {
    const std::uint8_t* b = buffer_.data();
    if (buffered_ < 2) return false;
    if (b[0] != static_cast<std::uint8_t>(AncsCommand::get_app_attributes)) {
        buffered_ = 0;
        return false;
    }
    std::size_t at = 1;
    while (at < buffered_ && b[at] != 0) ++at;
    if (at >= buffered_) return false;
    ++at;
    if (at + 3 > buffered_) return false;
    const std::uint16_t len = le16(b + at + 1);
    if (at + 3 + len > buffered_) return false;
    AppName& slot = names_[next_name_];
    next_name_ = (next_name_ + 1) % names_.size();
    slot.app_id.assign_prefix(current_.app_id.c_str(), current_.app_id.size());
    slot.name.assign_prefix(reinterpret_cast<const char*>(b + at + 3), len);
    current_.app_name = slot.name;
    return true;
}

const char* AncsClient::cached_name(const char* app_id) const noexcept {
    for (const AppName& n : names_) {
        if (!n.app_id.empty() && n.app_id.equals(app_id)) return n.name.c_str();
    }
    return nullptr;
}

void AncsClient::finish() noexcept {
    buffered_ = 0;
    if (waiting_ == Waiting::notification && current_.app_name.empty() && !current_.app_id.empty()) {
        if (const char* name = cached_name(current_.app_id.c_str())) {
            current_.app_name.assign_prefix(name, std::strlen(name));
        } else {
            std::uint8_t cmd[80];
            const std::size_t n = ancs_get_app_attributes(current_.app_id.c_str(), cmd, sizeof(cmd));
            if (n > 0 && transport_.write_control(cmd, n)) {
                waiting_ = Waiting::app;
                sent_at_ = now_;
                return;
            }
        }
    }
    waiting_ = Waiting::none;
    timing_ = false;
    ++received_;
    listener_.on_notice(current_, current_event_);
    send_next();
}

void AncsClient::tick(std::uint32_t now_ms) noexcept {
    now_ = now_ms;
    if (waiting_ == Waiting::none || !timing_) return;
    if (now_ms - sent_at_ < kAnswerTimeoutMs) return;
    if (waiting_ == Waiting::app) {
        // No name: deliver with the app id alone.
        waiting_ = Waiting::none;
        ++received_;
        listener_.on_notice(current_, current_event_);
    } else {
        ++dropped_;
        waiting_ = Waiting::none;
    }
    buffered_ = 0;
    timing_ = false;
    send_next();
}

void AncsClient::on_control_error(std::uint8_t) noexcept {
    if (waiting_ == Waiting::none) return;
    buffered_ = 0;
    timing_ = false;
    if (waiting_ == Waiting::app) {
        waiting_ = Waiting::none;  // no display name: deliver with the app id
        ++received_;
        listener_.on_notice(current_, current_event_);
    } else {
        waiting_ = Waiting::none;
        ++dropped_;
    }
    send_next();
}

void AncsClient::reset() noexcept {
    head_ = count_ = 0;
    waiting_ = Waiting::none;
    buffered_ = 0;
    timing_ = false;
}

// ---------------------------------------------------------- phone model

std::string AncsPhoneModel::known_app_name(const std::string& id) {
    static const std::map<std::string, std::string> kNames = {
        {"com.apple.mobilephone", "电话"},  {"com.apple.MobileSMS", "信息"},
        {"com.apple.mobilecal", "日历"},    {"com.apple.reminders", "提醒事项"},
        {"com.apple.mobiletimer", "时钟"},  {"com.apple.mobilemail", "邮件"},
        {"com.tencent.xin", "微信"},         {"com.tencent.mqq", "QQ"},
        {"com.alipay.iphoneclient", "支付宝"}, {"com.taobao.taobao4iphone", "淘宝"},
        {"com.jingdong.app.mall", "京东"},   {"com.ss.iphone.ugc.Aweme", "抖音"},
        {"com.meituan.imeituan", "美团"},    {"com.sdu.didi.psnger", "滴滴出行"},
        {"com.xingin.discover", "小红书"},   {"com.burbn.instagram", "Instagram"},
    };
    const auto it = kNames.find(id);
    if (it != kNames.end()) return it->second;
    const std::size_t dot = id.rfind('.');
    return dot == std::string::npos ? id : id.substr(dot + 1);
}

std::uint32_t AncsPhoneModel::post(const Post& post) {
    const std::uint32_t uid = next_uid_++;
    Post p = post;
    if (p.app_name.empty()) p.app_name = known_app_name(p.app_id);
    live_[uid] = p;
    source(AncsEvent::added, uid, p);
    return uid;
}

void AncsPhoneModel::remove(std::uint32_t uid) {
    const auto it = live_.find(uid);
    if (it == live_.end()) return;
    const Post p = it->second;
    live_.erase(it);
    source(AncsEvent::removed, uid, p);
}

void AncsPhoneModel::announce_existing() {
    for (const auto& kv : live_) {
        Post p = kv.second;
        p.flags = static_cast<std::uint8_t>(p.flags | kAncsPreExisting);
        source(AncsEvent::added, kv.first, p);
    }
}

void AncsPhoneModel::source(AncsEvent event, std::uint32_t uid, const Post& post) {
    AncsSourceEvent e;
    e.event = event;
    e.flags = post.flags;
    e.category = post.category;
    e.category_count = static_cast<std::uint8_t>(live_.size() > 255 ? 255 : live_.size());
    e.uid = uid;
    Packet packet{Channel::notification_source, std::vector<std::uint8_t>(kAncsSourceSize)};
    write_ancs_source(e, packet.bytes.data());
    outbox_.push_back(std::move(packet));
}

void AncsPhoneModel::data(const std::vector<std::uint8_t>& answer) {
    for (std::size_t at = 0; at < answer.size(); at += mtu_) {
        const std::size_t n = answer.size() - at < mtu_ ? answer.size() - at : mtu_;
        outbox_.push_back({Channel::data_source, std::vector<std::uint8_t>(answer.begin() + at, answer.begin() + at + n)});
    }
}

void AncsPhoneModel::on_control(const std::uint8_t* d, std::size_t size) {
    if (d == nullptr || size < 1) return;
    std::vector<std::uint8_t> answer;
    const auto attr = [&answer](std::uint8_t id, const std::string& value, std::size_t max) {
        // iOS truncates to the requested length (it may cut a character; the
        // client re-cuts on a UTF-8 boundary).
        const std::size_t n = value.size() < max ? value.size() : max;
        answer.push_back(id);
        answer.push_back(static_cast<std::uint8_t>(n & 0xFF));
        answer.push_back(static_cast<std::uint8_t>(n >> 8));
        answer.insert(answer.end(), value.begin(), value.begin() + static_cast<std::ptrdiff_t>(n));
    };
    if (d[0] == static_cast<std::uint8_t>(AncsCommand::get_notification_attributes) && size >= 5) {
        const std::uint32_t uid = le32(d + 1);
        const auto it = live_.find(uid);
        if (it == live_.end()) return;  // iOS answers with an ATT error; nothing on Data Source
        answer.push_back(d[0]);
        answer.insert(answer.end(), d + 1, d + 5);
        for (std::size_t at = 5; at < size;) {
            const std::uint8_t id = d[at++];
            std::size_t max = 0xFFFF;
            const auto a = static_cast<AncsAttr>(id);
            const bool has_len = a == AncsAttr::title || a == AncsAttr::subtitle || a == AncsAttr::message;
            if (has_len) {
                if (at + 2 > size) break;
                max = le16(d + at);
                at += 2;
            }
            switch (a) {
                case AncsAttr::app_identifier: attr(id, it->second.app_id, max); break;
                case AncsAttr::title: attr(id, it->second.title, max); break;
                case AncsAttr::subtitle: attr(id, it->second.subtitle, max); break;
                case AncsAttr::message: attr(id, it->second.message, max); break;
                default: attr(id, "", 0); break;
            }
        }
        data(answer);
    } else if (d[0] == static_cast<std::uint8_t>(AncsCommand::get_app_attributes)) {
        std::size_t at = 1;
        while (at < size && d[at] != 0) ++at;
        if (at >= size) return;
        const std::string app_id(reinterpret_cast<const char*>(d + 1), at - 1);
        std::string name = known_app_name(app_id);
        for (const auto& kv : live_) {
            if (kv.second.app_id == app_id && !kv.second.app_name.empty()) name = kv.second.app_name;
        }
        answer.assign(d, d + at + 1);  // command + app id + \0
        attr(kAncsAppDisplayName, name, 0xFFFF);
        data(answer);
    }
}

bool AncsPhoneModel::take(Packet& packet) {
    if (outbox_.empty()) return false;
    packet = std::move(outbox_.front());
    outbox_.pop_front();
    return true;
}

}  // namespace agent::link
