#include "phone_apps.hpp"

#include "phone_lookup.hpp"  // utf8_cut

#include <cctype>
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

}  // namespace

AppsQuery parse_apps_arg(const std::string& arg) {
    AppsQuery q;
    std::string s = trim(lower_ascii(arg));
    if (s.empty()) return q;
    if (take_prefix(s, {"open", "launch", "start", "foreground", "switch", "打开", "启动", "切到",
                        "切换到", "前台"})) {
        q.action = AppsAction::open;
        q.name = s;
    } else if (take_prefix(s, {"background", "home", "leave", "minimize", "后台", "退到后台",
                               "回到桌面", "桌面", "主屏幕"})) {
        q.action = AppsAction::background;
    } else if (take_prefix(s, {"list", "apps", "列表", "应用"})) {
        q.action = AppsAction::list;
    }
    return q;
}

std::string run_phone_apps(IPhoneApps& apps, const std::string& arg, std::size_t cap) {
    const AppsQuery q = parse_apps_arg(arg);
    std::string out;
    switch (q.action) {
        case AppsAction::open: {
            if (q.name.empty()) return "要打开哪个应用？参数写 open <应用名>";
            std::string error;
            if (apps.foreground(q.name, error)) {
                out = "已把 " + q.name + " 切到前台";
            } else {
                out = "无法切到前台：" + (error.empty() ? q.name : error);
            }
            break;
        }
        case AppsAction::background: {
            std::string error;
            if (apps.background(error)) {
                out = "已退到后台";
            } else {
                out = "无法退到后台：" + (error.empty() ? std::string("设备不支持") : error);
            }
            break;
        }
        case AppsAction::list: {
            const std::vector<std::string> names = apps.apps();
            if (names.empty()) {
                out = "这台设备不能列出可打开的应用";
                break;
            }
            out = "可打开 " + std::to_string(names.size()) + " 个：";
            for (std::size_t i = 0; i < names.size(); ++i) {
                const std::string piece = (i == 0 ? "" : "、") + names[i];
                if (out.size() + piece.size() + 8 > cap) {
                    out += "…等 " + std::to_string(names.size()) + " 个";
                    break;
                }
                out += piece;
            }
            break;
        }
        case AppsAction::none:
            return "用法：open <应用名>；background；list";
    }
    return out.substr(0, utf8_cut(out, cap));
}

}  // namespace agent::link
