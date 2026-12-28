#pragma once

// Phone app foreground/background control behind the phone_apps tool
// (platform/link/phone_apps.hpp, docs/phone-tools.md):
//
//   open <app>       iOS: UIApplication openURL. A URL/URI scheme opens the
//                    app directly (LSApplicationQueriesSchemes must declare
//                    it); a display name is resolved from a small built-in
//                    map of common apps (微信 -> weixin://, 钉钉 -> dingtalk://,
//                    支付宝 -> alipays://, ...). An unknown app reports why.
//   background       iOS gives no API to go to the home screen: reports an
//                    error (use the system gesture).
//   list             the common app names the map knows.
//
// Android's equivalent is PhoneAppsProvider (Kotlin: startActivity /
// moveTaskToBack). The simulator answers from its JSON phone.

#include "phone_apps.hpp"

#include <memory>

namespace agent::apple {

class PhoneApps final : public link::IPhoneApps {
public:
    PhoneApps();
    ~PhoneApps() override;
    bool foreground(const std::string& name, std::string& error) override;
    bool background(std::string& error) override;
    std::vector<std::string> apps() override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// One instance for the app: the phone's own chat and the glasses' requests.
PhoneApps& shared_phone_apps();

}  // namespace agent::apple
