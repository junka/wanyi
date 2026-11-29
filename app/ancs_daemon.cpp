// wanyi_ancs: phone notifications over Bluetooth ANCS on the glasses' SoC
// (Linux + BlueZ; docs/phone-notify.md).
//
//   wanyi_ancs [--adapter hci0] [--name "Wanyi Glasses"] [--rules FILE.json]
//              [--session-bus] [--seconds N] [--display-yes-no]
//
// Advertises, pairs with the iPhone, subscribes to ANCS and filters every
// notification with the rules (the phone app's "通知转发" settings; JSON as
// in notify_filter.hpp). Each decision is one JSON line on stdout, for the
// process that drives the display / haptics / speech:
//
//   {"level":"ring","kind":"来电","app":"com.apple.mobilephone","line":"来电 妈妈","speech":"妈妈来电","reason":"分类"}
//   {"removed":17}
//   {"state":"ready"}
//
// Logs go to stderr. --session-bus talks to a mock BlueZ (sim/tools/mock_bluez.py).

#include "ancs_session.hpp"
#include "bluez_ancs.hpp"
#include "mini_json.hpp"
#include "notify_filter.hpp"

#include <csignal>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

using namespace agent;

volatile std::sig_atomic_t g_quit = 0;

std::string json_str(const std::string& s) {
    std::string out;
    claude::json::append_string(out, s);
    return out;
}

int local_minute() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    return tm.tm_hour * 60 + tm.tm_min;
}

class Printer final : public link::AncsClient::Listener {
public:
    link::NotifyFilter filter;
    bool worn = true;
    void on_notice(const link::PhoneNotice& n, link::AncsEvent event) override {
        if (event == link::AncsEvent::modified) return;
        const link::NoticeDecision d = filter.decide(n, linux_bt::BluezAncs::now_ms(), local_minute(), worn);
        std::cout << "{\"uid\":" << n.uid << ",\"level\":\"" << link::notice_level_name(d.level)
                  << "\",\"kind\":" << json_str(link::notice_kind_zh(d.kind)) << ",\"app\":" << json_str(n.app_id.c_str())
                  << ",\"name\":" << json_str(n.app_name.c_str()) << ",\"line\":" << json_str(d.line.c_str())
                  << ",\"speech\":" << json_str(d.speech.c_str()) << ",\"reason\":" << json_str(d.reason) << "}"
                  << std::endl;
    }
    void on_removed(std::uint32_t uid) override { std::cout << "{\"removed\":" << uid << "}" << std::endl; }
};

}  // namespace

int main(int argc, char** argv) {
    linux_bt::BluezAncsConfig config;
    std::string rules_path;
    double seconds = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool v = i + 1 < argc;
        if (a == "--adapter" && v) config.adapter = argv[++i];
        else if (a == "--name" && v) config.name = argv[++i];
        else if (a == "--rules" && v) rules_path = argv[++i];
        else if (a == "--seconds" && v) seconds = std::atof(argv[++i]);
        else if (a == "--session-bus") config.session_bus = true;
        else if (a == "--display-yes-no") config.agent_capability = "DisplayYesNo";
        else {
            std::cerr << "usage: " << argv[0]
                      << " [--adapter hci0] [--name NAME] [--rules FILE.json] [--session-bus] [--seconds N]"
                         " [--display-yes-no]\n";
            return 2;
        }
    }
    Printer printer;
    if (!rules_path.empty()) {
        std::ifstream in(rules_path);
        std::stringstream text;
        text << in.rdbuf();
        claude::json::Value v;
        std::string error;
        link::NotifyRules rules = link::NotifyRules::defaults();
        if (!in || !claude::json::parse(text.str(), v, error) || !link::read_notify_rules(v, rules)) {
            std::cerr << "cannot read rules " << rules_path << " " << error << '\n';
            return 2;
        }
        printer.filter.set_rules(rules);
    }

    linux_bt::BluezAncs ble(config, [](const std::string& line) { std::cerr << line << std::endl; });
    std::string error;
    if (!ble.open(error)) {
        std::cerr << "BlueZ: " << error << '\n';
        return 1;
    }
    ble.set_passkey_handler([](unsigned code) { std::cout << "{\"passkey\":" << code << "}" << std::endl; });
    link::AncsSession session(ble, printer);
    ble.attach(&session);
    std::signal(SIGINT, [](int) { g_quit = 1; });
    std::signal(SIGTERM, [](int) { g_quit = 1; });

    const std::uint32_t start = linux_bt::BluezAncs::now_ms();
    session.start(start);
    link::AncsSession::State last = link::AncsSession::State::stopped;
    while (g_quit == 0) {
        ble.iterate(100);
        const std::uint32_t now = linux_bt::BluezAncs::now_ms();
        session.tick(now);
        if (session.state() != last) {
            last = session.state();
            std::cout << "{\"state\":\"" << link::AncsSession::state_name(last) << "\"}" << std::endl;
        }
        if (seconds > 0 && now - start > static_cast<std::uint32_t>(seconds * 1000)) break;
    }
    session.stop();
    for (int i = 0; i < 5; ++i) ble.iterate(20);  // let the unregister go out
    return 0;
}
