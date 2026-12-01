#include "phone_notice.hpp"

#include "phone_lookup.hpp"  // utf8_cut

#include <cstring>

namespace agent::link {
namespace {

// Assign, cutting on a UTF-8 boundary instead of failing on an over-long field:
// a long body must still show, trimmed, not vanish.
template <std::size_t N>
void assign_cut(FixedText<N>& out, const std::string& text) noexcept {
    out.assign_prefix(text.c_str(), utf8_cut(text, out.capacity()));
}

// A WeChat / QQ voice or video call arrives as an ordinary message over ANCS;
// Android reports it under the chat category too, so look for the same words.
bool looks_like_im_call(const PhoneNoticeDraft& draft) noexcept {
    static const char* const kWords[] = {"语音通话", "视频通话", "邀请你通话", "voice call",
                                         "video call"};
    const std::string text = draft.title + " " + draft.text;
    for (const char* word : kWords) {
        if (text.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_chat_package(const std::string& package) noexcept {
    return package.find("com.tencent.mm") != std::string::npos ||
           package.find("com.tencent.mobileqq") != std::string::npos;
}

}  // namespace

AncsCategory ancs_category_for(const PhoneNoticeDraft& draft) noexcept {
    const std::string& category = draft.category;
    if (category == "call" || category == "missed_call" || category == "incomingcall") {
        return category == "missed_call" ? AncsCategory::missed_call
                                         : AncsCategory::incoming_call;
    }
    if (category == "msg" || category == "social" || category == "im") {
        if (is_chat_package(draft.package_name) && looks_like_im_call(draft)) {
            return AncsCategory::incoming_call;
        }
        return AncsCategory::social;
    }
    if (category == "email") {
        return AncsCategory::email;
    }
    if (category == "event" || category == "alarm" || category == "reminder") {
        return AncsCategory::schedule;
    }
    if (category == "voicemail") {
        return AncsCategory::voicemail;
    }
    if (category == "transport" || category == "sys") {
        return AncsCategory::other;
    }
    // No (or an unknown) hint: guess from the package like the filter does.
    if (is_chat_package(draft.package_name)) {
        return looks_like_im_call(draft) ? AncsCategory::incoming_call
                                         : AncsCategory::social;
    }
    return AncsCategory::other;
}

bool fill_notice(const PhoneNoticeDraft& draft, PhoneNotice& notice) noexcept {
    notice = PhoneNotice{};
    // A missing or over-long package is a shim bug, not a notification to
    // guess at: fail rather than send a frame the glasses would reject.
    if (draft.package_name.empty() ||
        !notice.app_id.assign(draft.package_name.c_str(), draft.package_name.size())) {
        return false;
    }
    notice.category = ancs_category_for(draft);
    if (draft.silent) {
        notice.flags = static_cast<std::uint8_t>(notice.flags | kAncsSilent);
    }
    if (draft.high_importance) {
        notice.flags = static_cast<std::uint8_t>(notice.flags | kAncsImportant);
    }
    assign_cut(notice.app_name, draft.app_name);
    assign_cut(notice.title, draft.title);
    assign_cut(notice.subtitle, draft.subtext);
    assign_cut(notice.message, draft.text);
    return true;
}

std::uint32_t NoticeUidAllocator::uid_for(const std::string& key) {
    for (std::size_t i = 0; i < count_; ++i) {
        if (entries_[i].key == key) {
            entries_[i].stamp = ++stamp_;
            return entries_[i].uid;
        }
    }
    Entry entry;
    entry.key = key;
    entry.stamp = ++stamp_;
    if (count_ < kCapacity) {
        entry.uid = next_uid_++;
        entries_[count_++] = std::move(entry);
        return entries_[count_ - 1].uid;
    }
    // Full: recycle the least recently used uid (never 0).
    std::size_t oldest = 0;
    for (std::size_t i = 1; i < count_; ++i) {
        if (entries_[i].stamp < entries_[oldest].stamp) {
            oldest = i;
        }
    }
    entry.uid = entries_[oldest].uid;
    entries_[oldest] = std::move(entry);
    return entry.uid;
}

std::string NoticeUidAllocator::key_of(std::uint32_t uid) const {
    for (std::size_t i = 0; i < count_; ++i) {
        if (entries_[i].uid == uid) {
            return entries_[i].key;
        }
    }
    return {};
}

void NoticeUidAllocator::release(std::uint32_t uid) {
    for (std::size_t i = 0; i < count_; ++i) {
        if (entries_[i].uid == uid) {
            entries_[i] = entries_[--count_];
            return;
        }
    }
}

}  // namespace agent::link
