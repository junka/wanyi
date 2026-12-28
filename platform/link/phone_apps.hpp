#pragma once

// Phone app foreground/background control (docs/phone-tools.md). A phone has
// no desktop window management: the equivalent of maximizing/minimizing is
// choosing which app is in the foreground and sending an app to the
// background (the home screen).
//
// The tool is one entry point, like phone_lookup:
//   open <app>        bring an app to the foreground (launch or resume)
//   background | home send the current app (this agent's app) to the background
//   list              list apps the platform can bring to the foreground
//
// The platform supplies IPhoneApps: iOS via URL schemes (openURL) and Android
// via PackageManager launch intents / moveTaskToBack; the simulator answers
// from its JSON. Wired into the phone's own chat (IOSToolExecutor /
// DeviceToolExecutor) and the glasses' delegated requests (PhoneContextEngine).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::link {

constexpr const char* kPhoneAppsTool = "phone_apps";
// Within kToolDescriptionCapacity (128 bytes) / kToolArgHintCapacity (64).
constexpr const char* kPhoneAppsDescription = "把手机上的应用切到前台或送回后台（桌面键）";
constexpr const char* kPhoneAppsHint = "open <应用> | background | list";

enum class AppsAction : std::uint8_t {
    none,
    open,        // bring an app to the foreground
    background,  // send the current app to the background (home)
    list,        // list apps that can be brought to the foreground
};

struct AppsQuery {
    AppsAction action = AppsAction::none;
    std::string name;  // open: app name, or a URL scheme ("dingtalk://...")
};

// "open 微信" / "打开 钉钉" / "background" / "home" / "回到桌面" / "list".
AppsQuery parse_apps_arg(const std::string& arg);

// The phone's app lifecycle. Implementations must be bounded (no waiting on
// UI): bring an app forward, send the agent's app to the background, or list
// the apps the platform knows how to open.
class IPhoneApps {
public:
    virtual ~IPhoneApps() = default;
    // Bring `name` to the foreground. `name` is an app name or a URL/URI
    // scheme ("weixin://"). Returns false with `error` naming why (unknown
    // app, system refused, permission missing).
    virtual bool foreground(const std::string& name, std::string& error) = 0;
    // Send the current app to the background (Android moveTaskToBack; iOS has
    // no API to go home, so implementations report false with a clear error).
    virtual bool background(std::string& error) {
        (void)error;
        return false;
    }
    // Apps this platform can bring to the foreground (may be empty when the
    // platform cannot enumerate apps).
    virtual std::vector<std::string> apps() { return {}; }
};

// Runs one phone_apps call, reply in at most cap bytes (kTextCapacity = 192),
// never cutting a UTF-8 character.
std::string run_phone_apps(IPhoneApps& apps, const std::string& arg, std::size_t cap);

// At most n bytes of s, not cutting a UTF-8 character (shared with
// phone_lookup).
std::size_t utf8_cut(const std::string& s, std::size_t n);

}  // namespace agent::link
