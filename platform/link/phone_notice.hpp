#pragma once

// Building a PhoneNotice from a notification a phone read itself, and keeping
// the uid it hands the glasses stable across updates.
//
// Android's NotificationListenerService reports a StatusBarNotification as
// package name + id + tag (+ a category hint + title/text). The glasses need
// the ANCS shape PhoneNotice carries (docs/phone-notify.md), so the JNI shim
// fills a PhoneNoticeDraft here and the pure mapping lives in C++, where it is
// unit-tested. The iOS side needs none of this: those notifications arrive
// already shaped, over ANCS.

#include "ancs.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace agent::link {

// A notification as Android reports it. Strings are unencoded UTF-8; the
// mapping truncates each to the PhoneNotice field it feeds, on a UTF-8
// boundary. Empty fields are fine except package_name.
struct PhoneNoticeDraft {
    std::string package_name;  // "com.tencent.mm"
    std::string app_name;      // "微信" (the launcher label, if the shim knows it)
    std::string title;         // the sender / subject
    std::string text;          // the body
    std::string subtext;       // optional summary line
    // Android Notification.category (as the string from
    // Notification.CATEGORY_*: "call", "msg", "email", "event", "alarm", ...).
    /// Empty falls back to a guess from the package name.
    std::string category;
    // Whether the notification is silent (no sound or vibration). Maps to the
    // ANCS silent flag, which the glasses cap at "show".
    bool silent = false;
    // High importance / the app marked it as a priority message. Maps to the
    // ANCS important flag, which can promote a line to an alert.
    bool high_importance = false;
};

// The ANCS category a notification belongs to. msg/social -> social, call ->
// incoming_call, email -> email, event/alarm -> schedule, and a WeChat / QQ
// voice or video call becomes incoming_call like it does over ANCS. An
// unrecognised category falls back to "other".
AncsCategory ancs_category_for(const PhoneNoticeDraft& draft) noexcept;

// Fills a PhoneNotice's display fields (category, flags, app, name, title,
// subtitle, message) from a draft. Returns false only when package_name is
// empty. The uid is left to the caller (see NoticeUidAllocator).
bool fill_notice(const PhoneNoticeDraft& draft, PhoneNotice& notice) noexcept;

// A stable uid per Android notification, so a "removed" can cancel the right
// ring. Android identifies a notification by package + id + tag; the glasses
// only see a uint32 uid, and every update of the same notification must reuse
// its uid. Bounded: once the table is full the least recently used entry's uid
// is handed to a new key (a notification that old is long gone).
class NoticeUidAllocator {
public:
    static constexpr std::size_t kCapacity = 64;

    // The uid previously handed to this key, or a fresh one. Copies the key.
    std::uint32_t uid_for(const std::string& key);
    // The key of a uid still tracked, or empty (unknown / already released).
    std::string key_of(std::uint32_t uid) const;
    // Release a uid after the phone posts "removed", so its key can go away.
    void release(std::uint32_t uid);

private:
    struct Entry {
        std::uint32_t uid = 0;
        std::uint32_t stamp = 0;
        std::string key;
    };
    Entry entries_[kCapacity];
    std::size_t count_ = 0;
    std::uint32_t next_uid_ = 1;
    std::uint32_t stamp_ = 0;
};

}  // namespace agent::link
