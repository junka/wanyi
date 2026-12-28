#import "AGTPhoneApps.h"

#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <string>
#include <utility>
#include <vector>

#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
#endif

namespace {

// Display name -> URL scheme for common apps. A scheme can also be passed
// directly ("weixin://..." or "dingtalk"). Ordered pairs, matched
// case-insensitively on the name.
struct KnownApp {
    const char* name;
    const char* scheme;
};

constexpr KnownApp kKnownApps[] = {
    {"微信", "weixin://"},       {"weixin", "weixin://"},     {"WeChat", "weixin://"},
    {"钉钉", "dingtalk://"},     {"dingtalk", "dingtalk://"},
    {"支付宝", "alipays://"},    {"alipay", "alipays://"},
    {"淘宝", "taobao://"},       {"taobao", "taobao://"},
    {"QQ", "mqq://"},            {"qq", "mqq://"},
    {"微博", "sinaweibo://"},    {"weibo", "sinaweibo://"},
    {"高德地图", "iosamap://"},  {"amap", "iosamap://"},
    {"地图", "maps://"},         {"maps", "maps://"},
    {"电话", "tel://"},          {"phone", "tel://"},
    {"短信", "sms://"},          {"messages", "sms://"},
    {"设置", "App-prefs://"},    {"settings", "App-prefs://"},
    {"相机", "camera://"},       {"camera", "camera://"},
    {"照片", "photos-redirect://"}, {"photos", "photos-redirect://"},
    {"日历", "calshow://"},      {"calendar", "calshow://"},
    {"备忘录", "mobilenotes://"}, {"notes", "mobilenotes://"},
    {"音乐", "music://"},        {"music", "music://"},
    {"浏览器", "https://"},      {"safari", "https://"},
};

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

// Resolves a name to a URL: a scheme-like argument passes through as-is;
// a known name maps; otherwise empty.
std::string resolve_url(const std::string& name) {
    const std::string t = trim(name);
    if (t.find("://") != std::string::npos) return t;
    const std::string needle = lower_ascii(t);
    for (const KnownApp& app : kKnownApps) {
        if (lower_ascii(app.name) == needle) return app.scheme;
    }
    return {};
}

}  // namespace

struct agent::apple::PhoneApps::Impl {};

namespace agent::apple {

PhoneApps::PhoneApps() : impl_(std::make_unique<Impl>()) {}
PhoneApps::~PhoneApps() = default;

bool PhoneApps::foreground(const std::string& name, std::string& error) {
    const std::string url_text = resolve_url(name);
    if (url_text.empty()) {
        error = "不认识的应用：" + trim(name) + "（可用 URL scheme 如 weixin://，或 open list 查看）";
        return false;
    }
#if TARGET_OS_IOS
    NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:url_text.c_str()]];
    if (url == nil) {
        error = "无效的地址：" + url_text;
        return false;
    }
    __block bool opened = false;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_main_queue(), ^{
        [[UIApplication sharedApplication] openURL:url
                                            options:@{}
                                  completionHandler:^(BOOL success) {
                                      opened = success;
                                      dispatch_semaphore_signal(done);
                                  }];
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC)) != 0) {
        error = "系统没有响应打开请求";
        return false;
    }
    if (!opened) {
        error = "系统拒绝打开（目标应用未安装，或 Info.plist 未声明该 scheme 的 LSApplicationQueriesSchemes）";
        return false;
    }
    return true;
#else
    error = "只能在 iOS 设备上打开应用";
    return false;
#endif
}

bool PhoneApps::background(std::string& error) {
    // iOS gives third-party apps no API to return to the home screen.
    error = "iOS 不允许应用主动退到后台（请用系统手势回到桌面）";
    return false;
}

std::vector<std::string> PhoneApps::apps() {
    std::vector<std::string> out;
    for (const KnownApp& app : kKnownApps) {
        // Skip lowercase aliases and duplicates: list display names only.
        if (app.name[0] >= 'a' && app.name[0] <= 'z') continue;
        bool dup = false;
        for (const std::string& existing : out) {
            if (existing == app.name) dup = true;
        }
        if (!dup) out.push_back(app.name);
    }
    return out;
}

PhoneApps& shared_phone_apps() {
    static PhoneApps apps;
    return apps;
}

}  // namespace agent::apple
