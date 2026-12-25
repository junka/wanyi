#include "os_primitives.hpp"

#include "hooks.hpp"
#include "mini_json.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <functional>
#include <initializer_list>
#include <vector>
#include <fstream>
#include <sstream>
#include <vector>

namespace agent::host {
namespace {
namespace json = agent::claude::json;

bool capture_window_screen(const std::string& target, ScreenShot& out);

std::string trim(std::string text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\n' || text[b] == '\r')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\n' ||
                     text[e - 1] == '\r')) {
        --e;
    }
    return text.substr(b, e - b);
}

std::string read_file(const std::string& path) {
    std::ifstream in(path);
    if (!in) return {};
    std::stringstream buffer;
    buffer << in.rdbuf();
    return trim(buffer.str());
}

std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else if (c == '\n' || c == '\r') out += ' ';
        else out += c;
    }
    out += "'";
    return out;
}

std::string program_of(const std::string& command) {
    const std::size_t sp = command.find(' ');
    return sp == std::string::npos ? command : command.substr(0, sp);
}

bool have(const char* program) {
    const std::string probe = std::string("command -v ") + program + " >/dev/null 2>&1";
    return std::system(probe.c_str()) == 0;
}

// Runs a shell command with a short timeout and returns trimmed stdout, at
// most `max_bytes` (a screenshot's base64 is ~100 KB, so callers that stream
// image data raise the cap).
std::string capture(const std::string& command, int timeout_s =3,
                    std::size_t max_bytes = 65536) {
    // PATH may include tool chains from the caller (dws lives under ~/.nvm):
    // pass the current PATH through sh explicitly, since popen's shell starts
    // from a clean environment on some hosts.
    const char* path_env = getenv("PATH");
    const std::string path_prefix = path_env != nullptr && *path_env != '\0'
                                        ? std::string("PATH='") + path_env + "' "
                                        : std::string();
    const std::string full = path_prefix + "timeout " + std::to_string(timeout_s) +
                             " sh -c " + shell_quote(command) + " 2>/dev/null";
    FILE* pipe = popen(full.c_str(), "r");
    if (pipe == nullptr) return {};
    std::string out;
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0) {
        out.append(buffer, got);
        if (out.size() >= max_bytes) break;
    }
    pclose(pipe);
    return trim(out);
}

std::string local_time_string() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char text[64];
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z", &local);
    return text;
}

std::string timezone_string() {
    std::error_code ec;
    const std::filesystem::path link = std::filesystem::read_symlink("/etc/localtime", ec);
    if (!ec) {
        const std::string s = link.string();
        const std::size_t pos = s.find("zoneinfo/");
        if (pos != std::string::npos) return s.substr(pos + 9);
    }
    char buffer[128] = {};
    if (getenv("TZ") != nullptr) return getenv("TZ");
    return buffer;
}

std::string format_uptime() {
    std::ifstream in("/proc/uptime");
    double seconds = 0;
    if (!(in >> seconds)) return {};
    const long total = static_cast<long>(seconds);
    const long days = total / 86400;
    const long hours = (total % 86400) / 3600;
    const long minutes = (total % 3600) / 60;
    std::string out;
    if (days > 0) out += std::to_string(days) + "d ";
    out += std::to_string(hours) + "h " + std::to_string(minutes) + "m";
    return out;
}

struct CpuSample {
    double user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    double total() const { return user + nice + system + idle + iowait + irq + softirq + steal; }
    double idle_all() const { return idle + iowait; }
};

bool read_cpu_sample(CpuSample& out) {
    std::ifstream in("/proc/stat");
    std::string label;
    if (!(in >> label) || label != "cpu") return false;
    double v[10] = {};
    for (double& x : v) {
        if (!(in >> x)) x = 0;
    }
    out = CpuSample{};
    out.user = v[0];
    out.nice = v[1];
    out.system = v[2];
    out.idle = v[3];
    out.iowait = v[4];
    out.irq = v[5];
    out.softirq = v[6];
    out.steal = v[7];
    return true;
}

// Instantaneous CPU busy percentage from two /proc/stat samples ~150 ms apart,
// and the top commands from a two-pass `top` (second sample is instantaneous),
// aggregated by command name and capped to `limit`.
std::string cpu_busy_line(std::string& top_cpu, std::size_t top_limit = 5) {
    CpuSample first, second;
    if (!read_cpu_sample(first)) return {};
    usleep(150000);
    if (!read_cpu_sample(second)) return {};
    const double dt = second.total() - first.total();
    if (dt <= 0) return {};
    const auto pct = [dt](double delta) { return delta / dt * 100.0; };
    const double user = pct((second.user - first.user) + (second.nice - first.nice));
    const double system = pct((second.system - first.system) + (second.irq - first.irq) +
                              (second.softirq - first.softirq));
    const double wait = pct(second.iowait - first.iowait);
    const double idle = pct(second.idle - first.idle);
    // Busy excludes both fully-idle and iowait, matching how top reports idle.
    const double busy = 100.0 - idle - wait;
    char line[160];
    std::snprintf(line, sizeof(line),
                  "%.1f%% (user %.1f%%, sys %.1f%%, wait %.1f%%, idle %.1f%%)", busy, user,
                  system, wait, idle);

    // Top processes: top -bn2 -d 0.2, parse the second report block.
    const std::string output = capture("top -bn2 -d 0.2 -w 160");
    std::vector<std::pair<double, std::string>> rows;
    std::istringstream lines(output);
    std::string text;
    while (std::getline(lines, text)) {
        const std::string t = trim(text);
        if (t.rfind("PID ", 0) != 0) continue;
        // Parse the process rows following this header until a blank line.
        rows.clear();
        while (std::getline(lines, text)) {
            const std::string row = trim(text);
            if (row.empty()) break;
            std::istringstream is(row);
            std::vector<std::string> tokens;
            std::string token;
            while (is >> token) tokens.push_back(token);
            if (tokens.size() < 12) continue;
            const std::string& cpu = tokens[8];
            char* end = nullptr;
            const double value = std::strtod(cpu.c_str(), &end);
            if (end == cpu.c_str() || *end != '\0') continue;  // header row: %CPU
            std::string command = tokens[11];
            for (std::size_t i = 12; i < tokens.size(); ++i) command += " " + tokens[i];
            if (command == "top") continue;  // the sampler itself
            rows.emplace_back(value, command);
        }
    }
    if (!rows.empty()) {
        // Aggregate by command name.
        std::vector<std::pair<double, std::string>> merged;
        for (const auto& row : rows) {
            bool found = false;
            for (auto& item : merged) {
                if (item.second == row.second) {
                    item.first += row.first;
                    found = true;
                    break;
                }
            }
            if (!found) merged.push_back(row);
        }
        std::sort(merged.begin(), merged.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        for (std::size_t i = 0; i < merged.size() && i < top_limit; ++i) {
            if (merged[i].first <= 0.0) break;
            char item[96];
            std::snprintf(item, sizeof(item), "%.1f%% %s", merged[i].first,
                          merged[i].second.c_str());
            if (!top_cpu.empty()) top_cpu += ", ";
            top_cpu += item;
        }
    }
    if (top_cpu.empty()) {
        // Fallback: ps reports lifetime averages; still better than nothing.
        const std::string ps = capture("ps -eo pcpu=,comm= --sort=-pcpu | head -5");
        std::istringstream is(ps);
        std::string row;
        while (std::getline(is, row)) {
            const std::string t = trim(row);
            if (t.empty()) continue;
            if (!top_cpu.empty()) top_cpu += ", ";
            top_cpu += t;
        }
    }
    return line;
}

// Minimal vCard reader: returns name / org / phone lines around each BEGIN:VCARD.
std::string find_contacts(const std::filesystem::path& root, const std::string& query,
                          std::size_t max_results) {
    namespace fs = std::filesystem;
    std::string out;
    std::size_t found = 0;
    std::string needle = query;
    for (char& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto consider = [&](const fs::path& file) {
        std::ifstream in(file);
        if (!in) return;
        std::string line, name, org, phone;
        const auto flush = [&]() {
            if (name.empty() && org.empty() && phone.empty()) return;
            const std::string hay = name + " " + org + " " + phone;
            std::string lower = hay;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (!needle.empty() && lower.find(needle) == std::string::npos) return;
            if (found >= max_results) return;
            if (!out.empty()) out += "\n";
            out += name.empty() ? "(no name)" : name;
            if (!org.empty()) out += " - " + org;
            if (!phone.empty()) out += " / " + phone;
            ++found;
        };
        const auto field = [](const std::string& l, const char* prefix) {
            const std::string p = prefix;
            if (l.rfind(p, 0) != 0) return false;
            return true;
        };
        while (std::getline(in, line)) {
            const std::string upper = [&] {
                std::string u = line;
                for (char& c : u) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                return u;
            }();
            if (upper.rfind("BEGIN:VCARD", 0) == 0) {
                name.clear();
                org.clear();
                phone.clear();
            } else if (upper.rfind("FN:", 0) == 0 || upper.rfind("FN;", 0) == 0) {
                const std::size_t colon = line.find(':');
                if (colon != std::string::npos) name = trim(line.substr(colon + 1));
            } else if (upper.rfind("ORG:", 0) == 0 || upper.rfind("ORG;", 0) == 0) {
                const std::size_t colon = line.find(':');
                if (colon != std::string::npos) org = trim(line.substr(colon + 1));
            } else if (upper.rfind("TEL", 0) == 0) {
                const std::size_t colon = line.find(':');
                if (colon != std::string::npos && phone.empty()) phone = trim(line.substr(colon + 1));
            } else if (upper.rfind("END:VCARD", 0) == 0) {
                flush();
            }
        }
        flush();
        (void)field;
    };
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end && found < max_results; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string ext = it->path().extension().string();
        if (ext == ".vcf" || ext == ".vcard") consider(it->path());
    }
    return out;
}

// Minimal ICS reader: returns VEVENT summary / DTSTART / LOCATION lines whose
// text matches query (empty = all upcoming lines in the file).
std::string find_calendar(const std::filesystem::path& root, const std::string& query,
                          std::size_t max_results) {
    namespace fs = std::filesystem;
    std::string out;
    std::size_t found = 0;
    std::string needle = query;
    for (char& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto consider = [&](const fs::path& file) {
        std::ifstream in(file);
        if (!in) return;
        std::string line, summary, when, where;
        bool in_event = false;
        const auto flush = [&]() {
            if (summary.empty()) return;
            const std::string hay = summary + " " + where + " " + when;
            std::string lower = hay;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (!needle.empty() && lower.find(needle) == std::string::npos) return;
            if (found >= max_results) return;
            if (!out.empty()) out += "\n";
            out += when;
            out += " ";
            out += summary;
            if (!where.empty()) out += " (" + where + ")";
            ++found;
        };
        const auto value = [](const std::string& l) {
            const std::size_t colon = l.find(':');
            return colon == std::string::npos ? std::string() : trim(l.substr(colon + 1));
        };
        while (std::getline(in, line)) {
            const std::string t = trim(line);
            if (t.rfind("BEGIN:VEVENT", 0) == 0) {
                in_event = true;
                summary.clear();
                when.clear();
                where.clear();
            } else if (t.rfind("END:VEVENT", 0) == 0) {
                flush();
                in_event = false;
            } else if (in_event) {
                if (t.rfind("SUMMARY", 0) == 0) summary = value(t);
                else if (t.rfind("DTSTART", 0) == 0) when = value(t);
                else if (t.rfind("LOCATION", 0) == 0) where = value(t);
            }
        }
        flush();
    };
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end && found < max_results; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        if (it->path().extension() == ".ics") consider(it->path());
    }
    return out;
}

// --- Screen capture and desktop input (X11) ---------------------------------
//
// Capture: python3 with Pillow's ImageGrab (X11) renders the display, resizes
// it so the longest edge is at most `kMaxEdge` pixels, encodes JPEG and prints
// the base64. No xwd/xwud pipeline and no temp files; a missing python3/PIL
// reports an explicit error.
//
// Input: libX11 + libXtst loaded with dlopen (no link-time -lXtst, so a host
// without XTest still builds). XTestFakeMotionEvent / XTestFakeButtonEvent /
// XTestFakeKeyEvent drive the pointer and keyboard; typing maps ASCII to
// XStringToKeysym names and uses XKeysymToKeycode. Coordinates are in the
// screenshot's pixel space and scaled to the display before injection.

constexpr int kMaxEdge = 1280;

// Layout of Xlib's XClientMessageEvent, filled field by field for a
// dlopen'd libX11 XSendEvent (we do not link X11 headers here).
struct XClientMessageEventLayout {
    int type;
    int pad0;
    unsigned long serial;
    int send_event;
    int pad1;
    void* display;
    unsigned long window;
    unsigned long message_type;
    int format;
    int pad2;
    long data[5];
};
static_assert(sizeof(XClientMessageEventLayout) == 96, "XClientMessageEvent layout");

struct XTestApi {
    void* x11 = nullptr;
    void* xtst = nullptr;
    void* (*open_display)(const char*) = nullptr;
    int (*close_display)(void*) = nullptr;
    int (*flush)(void*) = nullptr;
    void (*motion)(void*, int, int, int, unsigned long) = nullptr;
    void (*button)(void*, unsigned int, int, unsigned long) = nullptr;
    void (*key)(void*, unsigned int, int, unsigned long) = nullptr;
    unsigned long (*keysym_to_keycode)(void*, unsigned long) = nullptr;
    unsigned long (*string_to_keysym)(const char*) = nullptr;
    // Window restacking/focusing (optional, used before pointer fallbacks).
    void (*raise_win)(void*, unsigned long) = nullptr;
    void (*set_focus)(void*, unsigned long, int, unsigned long) = nullptr;
    // Returns the parent window (client windows live under a WM frame in
    // reparenting window managers, so raising the client alone does nothing).
    int (*query_tree)(void*, unsigned long, unsigned long*, unsigned long*, unsigned long**,
                      unsigned int*) = nullptr;
    int (*send_event)(void*, unsigned long, int, long, void*) = nullptr;
    unsigned long (*intern_atom)(void*, const char*, int) = nullptr;
    int (*free_mem)(void*) = nullptr;

    bool load() {
        if (x11 != nullptr) return true;
        x11 = dlopen("libX11.so.6", RTLD_LAZY);
        xtst = dlopen("libXtst.so.6", RTLD_LAZY);
        if (x11 == nullptr || xtst == nullptr) return false;
        open_display = reinterpret_cast<decltype(open_display)>(dlsym(x11, "XOpenDisplay"));
        close_display = reinterpret_cast<decltype(close_display)>(dlsym(x11, "XCloseDisplay"));
        flush = reinterpret_cast<decltype(flush)>(dlsym(x11, "XFlush"));
        motion = reinterpret_cast<decltype(motion)>(dlsym(xtst, "XTestFakeMotionEvent"));
        button = reinterpret_cast<decltype(button)>(dlsym(xtst, "XTestFakeButtonEvent"));
        key = reinterpret_cast<decltype(key)>(dlsym(xtst, "XTestFakeKeyEvent"));
        keysym_to_keycode =
            reinterpret_cast<decltype(keysym_to_keycode)>(dlsym(x11, "XKeysymToKeycode"));
        string_to_keysym =
            reinterpret_cast<decltype(string_to_keysym)>(dlsym(x11, "XStringToKeysym"));
        raise_win = reinterpret_cast<decltype(raise_win)>(dlsym(x11, "XRaiseWindow"));
        set_focus = reinterpret_cast<decltype(set_focus)>(dlsym(x11, "XSetInputFocus"));
        query_tree = reinterpret_cast<decltype(query_tree)>(dlsym(x11, "XQueryTree"));
        send_event = reinterpret_cast<decltype(send_event)>(dlsym(x11, "XSendEvent"));
        intern_atom = reinterpret_cast<decltype(intern_atom)>(dlsym(x11, "XInternAtom"));
        free_mem = reinterpret_cast<decltype(free_mem)>(dlsym(x11, "XFree"));
        return usable();
    }
    bool usable() const {
        return open_display != nullptr && close_display != nullptr && flush != nullptr &&
               motion != nullptr && button != nullptr && key != nullptr &&
               keysym_to_keycode != nullptr && string_to_keysym != nullptr;
    }
};

XTestApi& xtest_api() {
    static XTestApi api;
    static bool tried = false;
    if (!tried) {
        tried = true;
        (void)api.load();
    }
    return api;
}

std::string read_binary(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// A key name for XStringToKeysym: single characters map to their literal name
// (letters, digits, punctuation); named keys are passed through (Return, Tab,
// Escape, BackSpace, Left, Right, Up, Down, space, ctrl+..., etc.).
std::string keysym_name(const std::string& key) {
    if (key.size() == 1) return key;
    if (key == " ") return "space";
    if (key == "enter") return "Return";
    if (key == "tab") return "Tab";
    if (key == "esc") return "Escape";
    if (key == "backspace") return "BackSpace";
    if (key == "delete") return "Delete";
    if (key == "left") return "Left";
    if (key == "right") return "Right";
    if (key == "up") return "Up";
    if (key == "down") return "Down";
    if (key == "home") return "Home";
    if (key == "end") return "End";
    if (key == "pageup") return "Prior";
    if (key == "pagedown") return "Next";
    // Modifier aliases (XStringToKeysym wants the full keysym names).
    if (key == "ctrl" || key == "control") return "Control_L";
    if (key == "alt") return "Alt_L";
    if (key == "shift") return "Shift_L";
    if (key == "super" || key == "win" || key == "meta") return "Super_L";
    return key;
}

}  // namespace

std::string LinuxOs::notify(const std::string& title, const std::string& text) const {
    return linux_notify(title, text);
}

std::string LinuxOs::get_clipboard() const {
    for (const char* cmd : {"wl-paste --no-newline", "xclip -selection clipboard -o",
                            "xsel --clipboard --output"}) {
        if (!have(program_of(cmd).c_str())) continue;
        const std::string value = capture(cmd);
        if (!value.empty()) return value;
    }
    // Fallback: Tk owns a real X11 selection when python3-tk is installed.
    const std::string value = capture(
        "python3 -c \"import tkinter as tk; r=tk.Tk(); r.withdraw(); "
        "print(r.clipboard_get(), end='')\"");
    return value;
}

std::string LinuxOs::set_clipboard(const std::string& text) const {
    // Feed the text via stdin to whichever clipboard tool is available.
    for (const char* cmd : {"wl-copy", "xclip -selection clipboard", "xsel --clipboard --input"}) {
        if (!have(program_of(cmd).c_str())) continue;
        const std::string full = "printf %s " + shell_quote(text) + " | timeout 2 " + cmd;
        (void)capture(full);
        return "copied";
    }
    // Fallback: Tk serves the selection until it exits (a 1 s loop lets a
    // paste arrive; X clipboard managers keep it afterwards).
    const std::string script =
        "import sys,tkinter as tk; r=tk.Tk(); r.withdraw(); r.clipboard_clear(); "
        "r.clipboard_append(sys.argv[1]); r.update(); r.after(1000, r.destroy); "
        "r.mainloop(); print('ok')";
    const std::string out = capture("python3 -c " + shell_quote(script) + " " + shell_quote(text));
    if (!out.empty() && out.find("ok") != std::string::npos) return "copied (via X11/tk)";
    return "no clipboard tool available (install xclip, xsel, wl-clipboard or python3-tk)";
}

std::string LinuxOs::open_url(const std::string& url) const {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        return "only http(s) URLs can be opened";
    }
    if (!have("xdg-open")) return "xdg-open not available";
    const pid_t pid = fork();
    if (pid == 0) {
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("xdg-open", "xdg-open", url.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    return pid > 0 ? "opened" : "failed to start xdg-open";
}

std::string LinuxOs::system_info(SystemStatus* out_status) const {
    SystemStatus s;
    utsname name{};
    if (uname(&name) == 0) {
        s.hostname = name.nodename;
        s.os = std::string(name.sysname) + " " + name.release;
    }
    s.time_local = local_time_string();
    s.timezone = timezone_string();
    s.uptime = format_uptime();
    std::ifstream load("/proc/loadavg");
    (void)(load >> s.load_1m);
    s.cpu_count = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    {
        std::ifstream mem("/proc/meminfo");
        std::string key;
        double total_kb = 0, available_kb = 0, value = 0;
        std::string unit;
        while (mem >> key >> value >> unit) {
            if (key == "MemTotal:") total_kb = value;
            else if (key == "MemAvailable:") available_kb = value;
        }
        if (total_kb > 0) {
            char line[64];
            std::snprintf(line, sizeof(line), "%.1f / %.1f GB",
                          (total_kb - available_kb) / 1048576.0, total_kb / 1048576.0);
            s.memory = line;
        }
    }
    {
        const std::string df = capture("df -h / | tail -1");
        std::istringstream is(df);
        std::string dev, total, used, avail, pct, mount;
        if (is >> dev >> total >> used >> avail >> pct >> mount) {
            s.disk = used + " / " + total + " (" + pct + ") on /";
        }
    }
    for (const char* bat : {"/sys/class/power_supply/BAT0", "/sys/class/power_supply/BAT1"}) {
        const std::string capacity = read_file(std::string(bat) + "/capacity");
        if (!capacity.empty()) {
            s.battery_percent = std::atoi(capacity.c_str());
            s.battery_state = read_file(std::string(bat) + "/status");
            break;
        }
    }
    std::string networks;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net", ec)) {
        const std::string iface = entry.path().filename().string();
        if (iface == "lo") continue;
        if (read_file(entry.path().string() + "/operstate") == "up") {
            if (!networks.empty()) networks += ", ";
            networks += iface;
        }
    }
    s.network = networks;
    for (int i = 0; i < 8; ++i) {
        const std::string temp =
            read_file("/sys/class/thermal/thermal_zone" + std::to_string(i) + "/temp");
        if (!temp.empty()) {
            const double c = std::atof(temp.c_str()) / 1000.0;
            char line[32];
            std::snprintf(line, sizeof(line), "%.1fC", c);
            s.temperature_c = line;
            break;
        }
    }
    s.cpu_busy = cpu_busy_line(s.top_cpu);
    std::string summary = "host " + s.hostname + " (" + s.os + "), " + s.time_local +
                          " [" + s.timezone + "]\n";
    summary += "uptime " + s.uptime + ", load " + std::to_string(s.load_1m).substr(0, 4) +
               ", " + std::to_string(s.cpu_count) + " CPUs\n";
    if (!s.memory.empty()) summary += "memory " + s.memory + "\n";
    if (!s.disk.empty()) summary += "disk " + s.disk + "\n";
    if (s.battery_percent >= 0) {
        summary += "battery " + std::to_string(s.battery_percent) + "%" +
                   (s.battery_state.empty() ? "" : " (" + s.battery_state + ")") + "\n";
    }
    if (!s.network.empty()) summary += "network " + s.network + "\n";
    if (!s.cpu_busy.empty()) summary += "cpu " + s.cpu_busy + "\n";
    if (!s.top_cpu.empty()) summary += "top cpu: " + s.top_cpu + "\n";
    if (!s.temperature_c.empty()) summary += "temp " + s.temperature_c;
    if (out_status != nullptr) *out_status = s;
    return trim(summary);
}

std::string LinuxOs::calendar_lookup(const std::string& query) const {
    namespace fs = std::filesystem;
    const fs::path home = home_.empty() ? fs::path(getenv("HOME") != nullptr ? getenv("HOME") : "")
                                        : fs::path(home_);
    std::string out = find_calendar(home / ".local/share/evolution/calendar", query, 6);
    if (out.empty() && have("khal")) {
        out = capture("khal list today 7d" + (query.empty() ? "" : " " + shell_quote(query)));
    }
    return out;
}

std::string LinuxOs::contacts_lookup(const std::string& query) const {
    namespace fs = std::filesystem;
    const fs::path home = home_.empty() ? fs::path(getenv("HOME") != nullptr ? getenv("HOME") : "")
                                        : fs::path(home_);
    return find_contacts(home / ".local/share/evolution/addressbook", query, 6);
}

std::string LinuxOs::location() const {
    // Exact location for os_lookup: geolocation first (city + coordinates),
    // then the raw timezone. Shares the wifi-SSID cache with location_reading.
    const LocationReading reading = location_reading();
    std::string out;
    if (!reading.city.empty()) {
        out = "place: " + reading.city + (reading.country.empty() ? "" : ", " + reading.country);
        if (reading.has_coords) {
            char coords[64];
            std::snprintf(coords, sizeof(coords), " (%.4f, %.4f)", reading.latitude,
                          reading.longitude);
            out += coords;
        }
        out += "\n";
        out += "source: " + (reading.source.empty() ? std::string("none") : reading.source);
        if (!reading.ssid.empty()) out += " (wifi:" + reading.ssid + ")";
        out += "\n";
    } else if (!reading.place.empty()) {
        out += "network: " + reading.place + " (no geolocation: offline or lookup failed)\n";
    }
    out += "timezone: " + timezone_string();
    if (have("geoclue")) {
        const std::string info = capture("geoclue -t 2 2>/dev/null || true");
        if (!info.empty()) out += "\n" + info;
    }
    return out;
}

namespace {

// Public-IP geolocation (city level). Uses ip-api.com's free endpoint; returns
// false when offline, rate-limited or the reply is not a success.
bool ip_geolocate(std::string& city, std::string& country, double& lat, double& lon) {
    const std::string reply = capture(
        "curl -fsS -m 4 'http://ip-api.com/json/?fields=status,country,city,lat,lon' 2>/dev/null",
        5);
    if (reply.empty()) return false;
    agent::claude::json::Value root;
    std::string error;
    if (!json::parse(reply, root, error) || root.kind != json::Value::Kind::object) return false;
    const agent::claude::json::Value* status = root.get("status");
    if (status == nullptr || status->str() != "success") return false;
    if (root.get("city") != nullptr) city = root.get("city")->str();
    if (root.get("country") != nullptr) country = root.get("country")->str();
    if (root.get("lat") != nullptr) lat = root.get("lat")->number;
    if (root.get("lon") != nullptr) lon = root.get("lon")->number;
    return !city.empty();
}

// Linux has no GPS: a caching geolocation by wifi SSID. The first time a
// network is seen the IP city is looked up and stored in
// ~/.wanyi-host/locations.json (TTL 7 days), so the same wifi resolves to a
// stable place without a network call on every turn or every prompt.
struct CachedPlace {
    std::string city;
    std::string country;
    double lat = 0;
    double lon = 0;
    std::int64_t at_ms = 0;
};

std::string locations_path(const std::string& home) {
    return (home.empty() ? std::string(getenv("HOME") != nullptr ? getenv("HOME") : "") : home) +
           "/.wanyi-host/locations.json";
}

bool load_cached_place(const std::string& home, const std::string& ssid, CachedPlace& out) {
    const std::string path = locations_path(home);
    std::ifstream in(path);
    if (!in) return false;
    std::stringstream buffer;
    buffer << in.rdbuf();
    json::Value root;
    std::string error;
    if (!json::parse(buffer.str(), root, error) || root.kind != json::Value::Kind::object) {
        return false;
    }
    const agent::claude::json::Value* entry = root.get(ssid.c_str());
    if (entry == nullptr || entry->kind != agent::claude::json::Value::Kind::object) return false;
    const agent::claude::json::Value* at = entry->get("at_ms");
    const agent::claude::json::Value* city = entry->get("city");
    if (city == nullptr || city->str().empty()) return false;
    out.city = city->str();
    out.country = entry->get("country") != nullptr ? entry->get("country")->str() : "";
    out.lat = entry->get("lat") != nullptr ? entry->get("lat")->number : 0;
    out.lon = entry->get("lon") != nullptr ? entry->get("lon")->number : 0;
    out.at_ms = at != nullptr ? static_cast<std::int64_t>(at->number) : 0;
    return true;
}

void save_cached_place(const std::string& home, const std::string& ssid, const CachedPlace& place) {
    namespace fs = std::filesystem;
    const std::string path = locations_path(home);
    json::Value root;
    std::string error;
    {
        std::ifstream in(path);
        if (in) {
            std::stringstream buffer;
            buffer << in.rdbuf();
            json::Value parsed;
            if (json::parse(buffer.str(), parsed, error) &&
                parsed.kind == json::Value::Kind::object) {
                root = std::move(parsed);
            }
        }
    }
    json::Value entry;
    entry.kind = json::Value::Kind::object;
    entry.object["city"].kind = json::Value::Kind::string;
    entry.object["city"].string = place.city;
    entry.object["country"].kind = json::Value::Kind::string;
    entry.object["country"].string = place.country;
    entry.object["lat"].kind = json::Value::Kind::number;
    entry.object["lat"].number = place.lat;
    entry.object["lon"].kind = json::Value::Kind::number;
    entry.object["lon"].number = place.lon;
    entry.object["at_ms"].kind = json::Value::Kind::number;
    entry.object["at_ms"].number = static_cast<double>(place.at_ms);
    root.kind = json::Value::Kind::object;
    root.object[ssid] = std::move(entry);
    std::error_code ec;
    const fs::path parent = fs::path(path).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    std::string text;
    json::write(text, root);
    out << text;
}

}  // namespace

LocationReading LinuxOs::location_reading() const {
    // A desktop has no GPS: the place comes from the network, in order of
    // precision:
    //   1. wifi SSID -> cached geolocation (looked up once per network from
    //      the public IP, then stored in ~/.wanyi-host/locations.json);
    //   2. public IP -> city (ip-api.com) for a network not seen before;
    //   3. the network name alone (wifi/wired/offline).
    // A BSSID-based look could refine this to a street block with a provider
    // key (WANYI_BSSID_API); without a key the SSID/IP pair is what a
    // desktop can know.
    LocationReading reading;
    const std::string ssid = capture(
        "nmcli -t -f active,ssid dev wifi 2>/dev/null | sed -n 's/^yes://p' | head -1", 2);
    reading.ssid = ssid;
    std::string network_label;
    if (!ssid.empty()) {
        network_label = "wifi:" + ssid;
    } else {
        const std::string route = capture("ip route get 1.1.1.1 2>/dev/null | head -1", 1);
        network_label = route.find(" wlp") != std::string::npos || route.find(" en") != std::string::npos
                            ? "wired"
                            : "offline";
    }
    // Moving: a cellular/mobile interface up means transit; the desktop has no
    // motion sensor.
    std::string networks;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net", ec)) {
        const std::string iface = entry.path().filename().string();
        if (iface == "lo" || iface == "docker0") continue;
        if (read_file(entry.path().string() + "/operstate") != "up") continue;
        if (!networks.empty()) networks += ",";
        networks += iface;
        if (iface.rfind("ww", 0) == 0 || iface.rfind("rmnet", 0) == 0) reading.moving = true;
    }
    // Geolocation from the wifi SSID cache, else a fresh IP lookup.
    const bool can_geolocate = network_label != "offline";
    CachedPlace cached;
    bool have_geo = false;
    // Allow a test/override directory for the cache (WANYI_HOST_HOME).
    const std::string cache_home = getenv("WANYI_HOST_HOME") != nullptr
                                       ? std::string(getenv("WANYI_HOST_HOME"))
                                       : home_;
    if (can_geolocate && !ssid.empty() && load_cached_place(cache_home, ssid, cached)) {
        const std::int64_t now_ms = static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        constexpr std::int64_t kTtlMs = 7LL * 24 * 3600 * 1000;
        if (cached.at_ms == 0 || now_ms - cached.at_ms < kTtlMs) {
            have_geo = true;
            reading.source = "wifi-cache";
        }
    }
    if (can_geolocate && !have_geo) {
        double lat = 0, lon = 0;
        std::string city, country;
        if (ip_geolocate(city, country, lat, lon)) {
            have_geo = true;
            reading.source = "ip";
            cached.city = city;
            cached.country = country;
            cached.lat = lat;
            cached.lon = lon;
            cached.at_ms = static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
            if (!ssid.empty()) save_cached_place(cache_home, ssid, cached);
        }
    }
    if (have_geo) {
        reading.city = cached.city;
        reading.country = cached.country;
        reading.latitude = cached.lat;
        reading.longitude = cached.lon;
        reading.has_coords = cached.lat != 0 || cached.lon != 0;
    } else {
        reading.source = "none";
    }
    // place: "City, Country / wifi:SSID" when geolocated, else the network.
    if (!reading.city.empty()) {
        reading.place = reading.city + (reading.country.empty() ? "" : ", " + reading.country) +
                        " / " + network_label;
    } else {
        reading.place = network_label;
    }
    reading.detail = "net:" + (networks.empty() ? std::string("none") : networks);
    if (reading.has_coords) {
        char coords[64];
        std::snprintf(coords, sizeof(coords), " %.4f,%.4f", reading.latitude, reading.longitude);
        reading.detail += std::string("; geo:") + reading.source + coords;
    } else if (!reading.source.empty()) {
        reading.detail += "; geo:" + reading.source;
    }
    return reading;
}

bool LinuxOs::capture_screen(const std::string& target, ScreenShot& out) const {
    if (!trim(target).empty()) return capture_window_screen(target, out);
    out = ScreenShot{};
    if (getenv("DISPLAY") == nullptr && getenv("WAYLAND_DISPLAY") == nullptr) {
        out.error = "no DISPLAY/WAYLAND_DISPLAY for screen capture";
        return false;
    }
    // Capture, resize to at most kMaxEdge, JPEG-encode on stdout. Pillow's
    // ImageGrab works on X11; the display comes from $DISPLAY. The capture is
    // also kept as a JPEG file so UI inspection (OCR) can read it back.
    static unsigned shot_seq = 0;
    const std::string image =
        "/tmp/wanyi_host_shot_" + std::to_string(getpid()) + "_" +
        std::to_string(shot_seq++) + ".jpg";
    const std::string path = "/tmp/wanyi_host_shot_" + std::to_string(getpid()) + ".py";
    {
        std::ofstream script_file(path);
        if (!script_file) {
            out.error = "cannot write capture script";
            return false;
        }
        script_file << "import base64, io\n"
               "from PIL import ImageGrab\n"
               "im = ImageGrab.grab()\n"
               "sw, sh = im.size\n"
               "im.thumbnail(("
            << kMaxEdge << ", " << kMaxEdge << "))\n"
               "buf = io.BytesIO()\n"
               "im.save(buf, format='JPEG', quality=75)\n"
               "open('"
            << image << "', 'wb').write(buf.getvalue())\n"
               "print(im.size[0], im.size[1], sw, sh)\n"
               "print(base64.b64encode(buf.getvalue()).decode())\n";
    }
    const std::string output = capture("python3 " + shell_quote(path), 8, 2 * 1024 * 1024);
    std::remove(path.c_str());
    const std::size_t nl = output.find('\n');
    if (nl == std::string::npos) {
        out.error = output.empty() ? "screen capture produced no output (is python3 Pillow installed?)"
                                   : "screen capture failed: " + output.substr(0, 120);
        return false;
    }
    std::istringstream header(output.substr(0, nl));
    if (!(header >> out.width >> out.height >> out.screen_width >> out.screen_height) ||
        out.width <= 0 || out.height <= 0) {
        out.error = "screen capture returned an unexpected header";
        return false;
    }
    out.base64 = trim(output.substr(nl + 1));
    out.media_type = "image/jpeg";
    if (out.base64.empty()) {
        out.error = "screen capture returned no image bytes";
        return false;
    }
    if (access(image.c_str(), R_OK) == 0) out.image_path = image;
    return true;
}

bool LinuxOs::capture_camera(CameraFrame& out) const {
    out = CameraFrame{};
    // A video4linux device is a fixed-placement camera: /dev/video0 is normally
    // the built-in webcam (video1 is often its metadata node). The device name
    // comes from sysfs; ffmpeg grabs one frame, scales to 640 wide and encodes
    // JPEG. No device -> explicit "no camera".
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string device = "/dev/video0";
    std::string name;
    for (int index = 0; index < 8; ++index) {
        const std::string candidate = "/dev/video" + std::to_string(index);
        if (!fs::exists(candidate, ec)) continue;
        const std::string label =
            read_file("/sys/class/video4linux/video" + std::to_string(index) + "/name");
        // Prefer a node with a real name (skip metadata-only nodes).
        if (label.empty()) continue;
        device = candidate;
        name = label;
        break;
    }
    if (name.empty()) {
        out.error = "no camera device found (/dev/video*)";
        return false;
    }
    if (!have("ffmpeg")) {
        out.error = "ffmpeg not available for camera capture";
        return false;
    }
    const std::string path = "/tmp/wanyi_host_cam_" + std::to_string(getpid()) + ".jpg";
    const std::string command = "timeout 8 ffmpeg -hide_banner -loglevel error -f v4l2 -i " +
                                shell_quote(device) +
                                " -frames:v 1 -vf 'scale=640:-2' -q:v 5 -y " + shell_quote(path);
    (void)capture(command, 10);
    const std::string bytes = read_binary(path);
    std::remove(path.c_str());
    if (bytes.empty()) {
        out.error = "camera captured no frame from " + device;
        return false;
    }
    // Image size: parse the JPEG SOF marker (ffmpeg's scale keeps the aspect
    // ratio, and webcam resolutions vary).
    int width = 0, height = 0;
    for (std::size_t i = 0; i + 9 < bytes.size(); ++i) {
        if (static_cast<unsigned char>(bytes[i]) != 0xFF) continue;
        const unsigned char marker = static_cast<unsigned char>(bytes[i + 1]);
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 &&
            marker != 0xCC) {
            height = (static_cast<unsigned char>(bytes[i + 5]) << 8) |
                     static_cast<unsigned char>(bytes[i + 6]);
            width = (static_cast<unsigned char>(bytes[i + 7]) << 8) |
                    static_cast<unsigned char>(bytes[i + 8]);
            break;
        }
    }
    if (width <= 0 || height <= 0) {
        out.error = "camera frame has no JPEG dimensions";
        return false;
    }
    // base64-encode in C++ (avoid shell pipelines / extra processes).
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    out.base64.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    while (i + 2 < bytes.size()) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
        out.base64 += kTable[(v >> 18) & 63];
        out.base64 += kTable[(v >> 12) & 63];
        out.base64 += kTable[(v >> 6) & 63];
        out.base64 += kTable[v & 63];
        i += 3;
    }
    if (i + 1 == bytes.size()) {
        const unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
        out.base64 += kTable[(v >> 18) & 63];
        out.base64 += kTable[(v >> 12) & 63];
        out.base64 += "==";
    } else if (i + 2 == bytes.size()) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8);
        out.base64 += kTable[(v >> 18) & 63];
        out.base64 += kTable[(v >> 12) & 63];
        out.base64 += kTable[(v >> 6) & 63];
        out.base64 += '=';
    }
    out.width = width;
    out.height = height;
    out.device = device;
    out.name = name;
    out.media_type = "image/jpeg";
    return true;
}

namespace {

struct WindowInfo {
    std::string id;
    std::string title;
    std::string wm_class;
    int x = 0, y = 0, width = 0, height = 0;
    bool viewable = false;
};

std::string lower_str(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Finds a top-level X11 window by id ("0x...") or by title / WM_CLASS
// substring (case-insensitive). Uses xwininfo -root -tree (works without
// focus and for occluded windows; window capture itself reads the window's
// pixmap). Prefers the largest matching viewable window.
bool find_window(const std::string& target, WindowInfo& out) {
    if (getenv("DISPLAY") == nullptr) return false;
    const std::string needle = lower_str(trim(target));
    if (needle.empty()) return false;
    const std::string tree = capture("xwininfo -root -tree", 3, 256 * 1024);
    if (tree.empty()) return false;
    std::istringstream lines(tree);
    std::string line;
    WindowInfo best;
    int best_area = -1;
    int best_score = 0;
    while (std::getline(lines, line)) {
        const std::size_t id_pos = line.find("0x");
        if (id_pos == std::string::npos || id_pos > 8) continue;
        WindowInfo win;
        const std::size_t id_end = line.find(' ', id_pos);
        if (id_end == std::string::npos) continue;
        win.id = line.substr(id_pos, id_end - id_pos);
        const std::size_t quote1 = line.find('"', id_end);
        const std::size_t quote2 = quote1 == std::string::npos ? std::string::npos
                                                               : line.find('"', quote1 + 1);
        if (quote1 != std::string::npos && quote2 != std::string::npos) {
            win.title = line.substr(quote1 + 1, quote2 - quote1 - 1);
        }
        const std::size_t paren = line.find('(', quote2 == std::string::npos ? 0 : quote2);
        std::string geometry_text = paren == std::string::npos ? line : line.substr(paren);
        const std::size_t gpos = geometry_text.find("  ");
        if (gpos != std::string::npos) {
            std::istringstream gs(geometry_text.substr(gpos));
            std::string dims, abs;
            if (gs >> dims) {
                int w = 0, h = 0, dx = 0, dy = 0;
                if (std::sscanf(dims.c_str(), "%dx%d+%d+%d", &w, &h, &dx, &dy) == 4) {
                    win.width = w;
                    win.height = h;
                    if (gs >> abs) {
                        int ax = 0, ay = 0;
                        if (std::sscanf(abs.c_str(), "+%d+%d", &ax, &ay) == 2) {
                            win.x = ax;
                            win.y = ay;
                        }
                    }
                }
            }
        }
        // WM_CLASS is the second string in ("class" "instance"); read both.
        std::string classes;
        if (paren != std::string::npos) {
            const std::size_t p2 = line.find(')', paren);
            classes = lower_str(line.substr(paren, p2 == std::string::npos ? std::string::npos
                                                                           : p2 - paren));
        }
        // Mutter's window-frame wrapper carries the client title too; skip it
        // so the capture and coordinates refer to the application window.
        if (classes.find("mutter-x11-frames") != std::string::npos) continue;
        // Matching priority: exact window id, exact title, WM_CLASS match,
        // title substring. A window titled "钉钉 CLI - Chrome" must not beat
        // the app window titled exactly "钉钉".
        int score = 0;
        if (lower_str(win.id) == needle) score = 4;
        else if (!win.title.empty() && lower_str(win.title) == needle) score = 3;
        else if (classes.find(needle) != std::string::npos) score = 2;
        else if (!win.title.empty() && lower_str(win.title).find(needle) != std::string::npos) {
            score = 1;
        }
        if (score == 0 || win.width <= 0 || win.height <= 0) continue;
        if (win.width * win.height < 100 * 100) continue;
        const int area = win.width * win.height;
        if (score > best_score || (score == best_score && area > best_area)) {
            best = win;
            best_score = score;
            best_area = area;
        }
    }
    if (best.id.empty()) return false;
    const std::string info = capture("xwininfo -id " + shell_quote(best.id), 3, 16 * 1024);
    if (!info.empty()) {
        std::istringstream is(info);
        std::string row;
        while (std::getline(is, row)) {
            int a = 0, b = 0;
            if (row.find("Map State:") != std::string::npos) {
                best.viewable = row.find("IsViewable") != std::string::npos;
            } else if (row.find("Absolute upper-left X:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &a) == 1) {
                best.x = a;
            } else if (row.find("Absolute upper-left Y:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &b) == 1) {
                best.y = b;
            } else if (row.find("Width:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &a) == 1) {
                best.width = a;
            } else if (row.find("Height:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &b) == 1) {
                best.height = b;
            }
        }
    }
    out = best;
    return true;
}

// JPEG SOF marker dimensions; 0 when not a JPEG.
bool jpeg_size(const std::string& bytes, int& width, int& height) {
    for (std::size_t i = 0; i + 9 < bytes.size(); ++i) {
        if (static_cast<unsigned char>(bytes[i]) != 0xFF) continue;
        const unsigned char marker = static_cast<unsigned char>(bytes[i + 1]);
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 &&
            marker != 0xCC) {
            height = (static_cast<unsigned char>(bytes[i + 5]) << 8) |
                     static_cast<unsigned char>(bytes[i + 6]);
            width = (static_cast<unsigned char>(bytes[i + 7]) << 8) |
                    static_cast<unsigned char>(bytes[i + 8]);
            return width > 0 && height > 0;
        }
    }
    return false;
}

void base64_string(const std::string& bytes, std::string& out, std::size_t max_bytes) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    out.clear();
    std::size_t n = bytes.size() < max_bytes ? bytes.size() : max_bytes;
    out.reserve((n + 2) / 3 * 4);
    std::size_t i = 0;
    while (i + 2 < n) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += kTable[(v >> 6) & 63];
        out += kTable[v & 63];
        i += 3;
    }
    if (i + 1 == n) {
        const unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == n) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8);
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += kTable[(v >> 6) & 63];
        out += '=';
    }
}

}  // namespace

// Path to the bundled UI inspection helper script (platform/host/ui_inspect.py).
std::string ui_script_path() {
    const char* env = getenv("WANYI_UI_SCRIPT");
    if (env != nullptr && *env != '\0') return env;
#ifdef WANYI_HOST_UI_SCRIPT_PATH
    if (access(WANYI_HOST_UI_SCRIPT_PATH, R_OK) == 0) return WANYI_HOST_UI_SCRIPT_PATH;
#endif
    const char* source = getenv("WANYI_SOURCE_DIR");
    if (source != nullptr && *source != '\0') {
        const std::string candidate = std::string(source) + "/platform/host/ui_inspect.py";
        if (access(candidate.c_str(), R_OK) == 0) return candidate;
    }
    const char* home = getenv("HOME");
    if (home != nullptr && *home != '\0') {
        const std::string candidate = std::string(home) + "/.wanyi-host/ui_inspect.py";
        if (access(candidate.c_str(), R_OK) == 0) return candidate;
    }
    return "platform/host/ui_inspect.py";
}

namespace {

unsigned win_counter() {
    static unsigned counter = 0;
    return counter++;
}

// Reads _NET_WM_PID from a window; 0 when the property is absent.
int window_pid(const std::string& id) {
    const std::string out = capture("xprop -id " + shell_quote(id) + " _NET_WM_PID", 2, 4096);
    const std::size_t eq = out.find('=');
    if (eq == std::string::npos) return 0;
    return std::atoi(out.c_str() + eq + 1);
}

bool capture_window_screen(const std::string& target, ScreenShot& out) {
    out = ScreenShot{};
    if (getenv("DISPLAY") == nullptr) {
        out.error = "no DISPLAY for window capture";
        return false;
    }
    WindowInfo win;
    if (!find_window(target, win)) {
        out.error = "no window matching '" + target + "'";
        return false;
    }
    if (!win.viewable) {
        out.error = "window '" + win.title + "' (" + win.id + ") is not viewable (minimized?)";
        return false;
    }
    if (!have("ffmpeg")) {
        out.error = "ffmpeg not available for window capture";
        return false;
    }
    const double scale = std::min(1.0, static_cast<double>(kMaxEdge) /
                                           std::max(1, std::max(win.width, win.height)));
    int scaled_width = static_cast<int>(win.width * scale);
    if ((scaled_width & 1) != 0) ++scaled_width;
    const std::string path = "/tmp/wanyi_host_win_" + std::to_string(getpid()) + "_" +
                             std::to_string(win_counter()) + ".jpg";
    const std::string command =
        "timeout 8 ffmpeg -hide_banner -loglevel error -f x11grab -window_id " +
        shell_quote(win.id) + " -framerate 1 -i " + shell_quote(getenv("DISPLAY")) +
        " -frames:v 1 -vf 'scale=" + std::to_string(scaled_width) + ":-2' -q:v 5 -y " +
        shell_quote(path);
    (void)capture(command, 10, 4 * 1024);
    const std::string bytes = read_binary(path);
    if (bytes.empty()) {
        out.error = "window capture produced no image for '" + win.title + "'";
        return false;
    }
    int width = 0, height = 0;
    if (!jpeg_size(bytes, width, height)) {
        std::remove(path.c_str());
        out.error = "window capture has no JPEG dimensions";
        return false;
    }
    base64_string(bytes, out.base64, 4 * 1024 * 1024);
    out.width = width;
    out.height = height;
    out.screen_width = win.width;
    out.screen_height = win.height;
    out.origin_x = win.x;
    out.origin_y = win.y;
    out.window = win.title.empty() ? win.id : win.title;
    out.window_id = win.id;
    out.pid = window_pid(win.id);
    out.image_path = path;
    out.media_type = "image/jpeg";
    return true;
}

}  // namespace

bool LinuxOs::inspect_ui(const std::string& target, UiSnapshot& out) const {
    out = UiSnapshot{};
    out.target = trim(target);
    // 1. Capture the screen/window first: its geometry drives the rect query
    // and its image is attached to the model alongside the element list.
    if (!capture_screen(out.target, out.shot)) {
        out.error = out.shot.error.empty() ? "UI inspection capture failed" : out.shot.error;
        return false;
    }
    const ScreenShot& shot = out.shot;
    const std::string script = ui_script_path();
    if (access(script.c_str(), R_OK) != 0) {
        out.error = "UI inspection helper missing: " + script;
        return false;
    }
    // 2. Run the helper over the captured image: accessibility tree first,
    // vision (OCR + rectangle/placeholder) fallback. Coordinates come back in
    // image space, matching desktop_control and the attached screenshot.
    const int rect_x = shot.origin_x;
    const int rect_y = shot.origin_y;
    const int rect_w = shot.screen_width;
    const int rect_h = shot.screen_height;
    const char* py_env = getenv("WANYI_UI_PYTHON");
    const std::string python = py_env != nullptr && *py_env != '\0' ? py_env : "python3";
    std::string command = shell_quote(python) + " " + shell_quote(script) + " --rect " +
                          std::to_string(rect_x) + " " + std::to_string(rect_y) + " " +
                          std::to_string(rect_w) + " " + std::to_string(rect_h) + " --mode auto";
    if (!out.target.empty()) {
        if (shot.pid > 0) command += " --pid " + std::to_string(shot.pid);
    } else {
        command += " --full";
    }
    if (!shot.image_path.empty() && access(shot.image_path.c_str(), R_OK) == 0) {
        command += " --image " + shell_quote(shot.image_path) + " --space image --origin " +
                   std::to_string(shot.origin_x) + " " + std::to_string(shot.origin_y) +
                   " --scale " + std::to_string(shot.scale_x()) + " " +
                   std::to_string(shot.scale_y());
    }
    if (const char* ocr = getenv("WANYI_OCR_DIR"); ocr != nullptr && *ocr != '\0') {
        command += " --models " + shell_quote(ocr);
    }
    const std::string output = capture(command, 25, 256 * 1024);
    if (output.empty()) {
        out.error = "UI inspection returned no elements";
        return false;
    }
    std::istringstream lines(output);
    std::string line;
    out.source = "none";
    while (std::getline(lines, line)) {
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (line.find("accessibility+vision") != std::string::npos) {
                out.source = "accessibility+vision";
            } else if (line.find("accessibility") != std::string::npos) {
                out.source = "accessibility";
            } else if (line.find("vision") != std::string::npos) {
                out.source = "vision";
            }
            continue;
        }
        // kind \t role \t x \t y \t w \t h \t flags \t label
        std::vector<std::string> fields;
        std::size_t pos = 0;
        for (int i = 0; i < 7; ++i) {
            const std::size_t tab = line.find('\t', pos);
            if (tab == std::string::npos) break;
            fields.push_back(line.substr(pos, tab - pos));
            pos = tab + 1;
        }
        if (fields.size() < 7) continue;
        UiElement element;
        element.kind = fields[0];
        element.role = fields[1];
        element.x = std::atoi(fields[2].c_str());
        element.y = std::atoi(fields[3].c_str());
        element.width = std::atoi(fields[4].c_str());
        element.height = std::atoi(fields[5].c_str());
        element.flags = fields[6];
        element.label = pos <= line.size() ? line.substr(pos) : std::string();
        if (element.label.size() > 200) element.label.resize(200);
        out.elements.push_back(std::move(element));
    }
    if (out.elements.empty()) {
        out.error = "no readable, editable or button elements found";
        return false;
    }
    if (out.source == "none") out.source = "unknown";
    return true;
}

bool LinuxOs::ui_action(const UiActionRequest& request, UiActionResult& out) const {
    out = UiActionResult{};
    const UiElement& element = request.element;
    const std::string action = trim(request.action);
    if (action.empty()) {
        out.error = "missing UI action";
        return false;
    }
    if (action != "click" && action != "right_click" && action != "double_click" &&
        action != "activate" && action != "focus" && action != "set_text" &&
        action != "type") {
        out.error = "unknown UI action '" + action + "'";
        return false;
    }
    if (element.disabled() && action != "focus") {
        out.error = "element is disabled: " + element.label;
        return false;
    }
    // The executor passes screen-pixel coordinates. 1. Try the element's own
    // accessibility action (AT-SPI do_action / grab_focus / set_text_contents)
    // when the helper and accessibility are available.
    const std::string script = ui_script_path();
    const char* py_env = getenv("WANYI_UI_PYTHON");
    const std::string python = py_env != nullptr && *py_env != '\0' ? py_env : "python3";
    if (access(script.c_str(), R_OK) == 0) {
        std::string command = shell_quote(python) + " " + shell_quote(script) + " --rect " +
                              std::to_string(request.x) + " " + std::to_string(request.y) + " " +
                              std::to_string(request.width) + " " + std::to_string(request.height) +
                              " --act " + shell_quote(action) + " --elem-rect " +
                              std::to_string(element.x) + " " + std::to_string(element.y) + " " +
                              std::to_string(element.width) + " " +
                              std::to_string(element.height) + " --elem-role " +
                              shell_quote(element.role) + " --elem-label " +
                              shell_quote(element.label) + " --text " + shell_quote(request.text);
        if (request.pid > 0) command += " --pid " + std::to_string(request.pid);
        if (request.window.empty()) command += " --full";
        const std::string output = capture(command, 12, 16 * 1024);
        // Answer: "yes\t<how>\t<detail>" or "no\t<how>\t<reason>".
        if (output.rfind("yes\t", 0) == 0) {
            const std::size_t t1 = output.find('\t');
            const std::size_t t2 = output.find('\t', t1 + 1);
            out.ok = true;
            out.how = t2 == std::string::npos ? output.substr(t1 + 1)
                                              : output.substr(t1 + 1, t2 - t1 - 1);
            out.detail = t2 == std::string::npos ? std::string() : output.substr(t2 + 1);
            return true;
        }
    }
    // 2. Fallback: pointer/keyboard input at the element's center. Bring the
    // inspected window to the front and give it focus first when known, so
    // the typed text / click reaches it even if it was behind another window.
    XTestApi& api = xtest_api();
    if (!api.load() || !api.usable()) {
        out.error = "XTest unavailable (libX11 or libXtst missing)";
        return false;
    }
    const char* display_env = getenv("DISPLAY");
    if (display_env == nullptr) {
        out.error = "no DISPLAY for UI action";
        return false;
    }
    void* display = api.open_display(display_env);
    if (display == nullptr) {
        out.error = "cannot open X display";
        return false;
    }
    const auto focus_window = [&]() {
        if (request.window_id.empty()) return;
        const unsigned long wid = std::strtoul(request.window_id.c_str(), nullptr, 0);
        if (wid == 0) return;
        // Reparenting window managers wrap each client in a frame window, so
        // the top-level window to raise is the client's outermost ancestor.
        unsigned long top = wid;
        if (api.query_tree != nullptr) {
            for (int depth = 0; depth < 8; ++depth) {
                unsigned long root = 0, parent = 0;
                unsigned long* children = nullptr;
                unsigned int count = 0;
                if (!api.query_tree(display, top, &root, &parent, &children, &count)) break;
                if (children != nullptr && api.free_mem != nullptr) api.free_mem(children);
                if (parent == 0 || parent == root) break;
                top = parent;
            }
        }
        if (api.raise_win != nullptr) api.raise_win(display, top);
        if (api.set_focus != nullptr) api.set_focus(display, wid, 2 /* RevertToParent */, 0);
        // Ask the window manager to activate the window too: raise alone does
        // not move keyboard focus or the WM's active-window bookkeeping.
        if (api.send_event != nullptr && api.intern_atom != nullptr) {
            unsigned long root = 0, parent = 0;
            unsigned long* children = nullptr;
            unsigned int count = 0;
            if (api.query_tree(display, wid, &root, &parent, &children, &count) && root != 0) {
                if (children != nullptr && api.free_mem != nullptr) api.free_mem(children);
            }
            const unsigned long atom =
                api.intern_atom(display, "_NET_ACTIVE_WINDOW", 0 /* False */);
            if (atom != 0 && root != 0) {
                XClientMessageEventLayout ev{};
                ev.type = 33;  // ClientMessage
                ev.send_event = 0;
                ev.display = display;
                ev.window = wid;
                ev.message_type = atom;
                ev.format = 32;
                ev.data[0] = 1;  // source indication: application
                ev.data[1] = 0;  // CurrentTime
                const long mask = (1L << 20) | (1L << 19);  // SubstructureRedirect | Notify
                (void)api.send_event(display, root, 0 /* False */, mask, &ev);
            }
        }
        api.flush(display);
        usleep(80000);
    };
    const int cx = element.center_x();
    const int cy = element.center_y();
    const auto press_key = [&](const std::string& name) {
        const std::string key_name = keysym_name(name);
        const unsigned long sym = api.string_to_keysym(key_name.c_str());
        if (sym == 0) return false;
        const unsigned long code = api.keysym_to_keycode(display, sym);
        if (code == 0) return false;
        api.key(display, static_cast<unsigned int>(code), 1, 0);
        api.key(display, static_cast<unsigned int>(code), 0, 0);
        api.flush(display);
        usleep(15000);
        return true;
    };
    // Type text via the X clipboard when the target is an editable field:
    // synthesizing Unicode codepoints through XStringToKeysym only covers
    // Latin-1. Falls back to per-character key events when no clipboard tool
    // is installed.
    const auto type_text = [&](const std::string& text) {
        if (text.empty()) return true;
        bool ascii = true;
        for (unsigned char c : text) {
            if (c < 0x20 || c > 0x7E) {
                ascii = false;
                break;
            }
        }
        if (!ascii) {
            const std::string previous = get_clipboard();
            const std::string copied = set_clipboard(text);
            if (copied.rfind("copied", 0) == 0) {
                // ctrl+c is the paste chord on X11/XTerm/GTK/Qt/CEF.
                const std::string ctrl = keysym_name("ctrl");
                const std::string v = keysym_name("v");
                const unsigned long ctrl_sym = api.string_to_keysym(ctrl.c_str());
                const unsigned long v_sym = api.string_to_keysym(v.c_str());
                const unsigned long ctrl_code =
                    ctrl_sym != 0 ? api.keysym_to_keycode(display, ctrl_sym) : 0;
                const unsigned long v_code =
                    v_sym != 0 ? api.keysym_to_keycode(display, v_sym) : 0;
                if (ctrl_code != 0 && v_code != 0) {
                    api.key(display, static_cast<unsigned int>(ctrl_code), 1, 0);
                    api.flush(display);
                    api.key(display, static_cast<unsigned int>(v_code), 1, 0);
                    api.key(display, static_cast<unsigned int>(v_code), 0, 0);
                    api.flush(display);
                    api.key(display, static_cast<unsigned int>(ctrl_code), 0, 0);
                    api.flush(display);
                    usleep(120000);
                    if (!previous.empty()) (void)set_clipboard(previous);
                    return true;
                }
                if (!previous.empty()) (void)set_clipboard(previous);
            }
        }
        for (char c : text) {
            if (!press_key(c == ' ' ? "space" : std::string(1, c))) {
                // Non-ASCII fallback: skip characters X cannot map.
            }
        }
        return true;
    };
    const auto select_all_and_delete = [&]() {
        const std::string ctrl = keysym_name("ctrl");
        const std::string a = keysym_name("a");
        const unsigned long ctrl_sym = api.string_to_keysym(ctrl.c_str());
        const unsigned long a_sym = api.string_to_keysym(a.c_str());
        const unsigned long ctrl_code =
            ctrl_sym != 0 ? api.keysym_to_keycode(display, ctrl_sym) : 0;
        const unsigned long a_code = a_sym != 0 ? api.keysym_to_keycode(display, a_sym) : 0;
        if (ctrl_code != 0 && a_code != 0) {
            api.key(display, static_cast<unsigned int>(ctrl_code), 1, 0);
            api.flush(display);
            api.key(display, static_cast<unsigned int>(a_code), 1, 0);
            api.key(display, static_cast<unsigned int>(a_code), 0, 0);
            api.flush(display);
            api.key(display, static_cast<unsigned int>(ctrl_code), 0, 0);
            api.flush(display);
            usleep(20000);
            press_key("BackSpace");
        }
    };
    const auto click_at = [&](const int x, const int y, const unsigned button, const int clicks) {
        api.motion(display, -1, x, y, 0);
        api.flush(display);
        usleep(30000);
        for (int i = 0; i < clicks; ++i) {
            api.button(display, button, 1, 0);
            api.button(display, button, 0, 0);
            api.flush(display);
            usleep(50000);
        }
    };
    focus_window();
    if (action == "click" || action == "activate") {
        click_at(cx, cy, 1, 1);
        out.ok = true;
        out.how = "pointer";
        out.detail = "click at " + std::to_string(cx) + "," + std::to_string(cy);
    } else if (action == "right_click") {
        click_at(cx, cy, 3, 1);
        out.ok = true;
        out.how = "pointer";
        out.detail = "right click at " + std::to_string(cx) + "," + std::to_string(cy);
    } else if (action == "double_click") {
        click_at(cx, cy, 1, 2);
        out.ok = true;
        out.how = "pointer";
        out.detail = "double click at " + std::to_string(cx) + "," + std::to_string(cy);
    } else if (action == "focus") {
        click_at(cx, cy, 1, 1);
        out.ok = true;
        out.how = "pointer";
        out.detail = "click to focus at " + std::to_string(cx) + "," + std::to_string(cy);
    } else if (action == "set_text") {
        click_at(cx, cy, 1, 1);
        usleep(80000);
        select_all_and_delete();
        type_text(request.text);
        out.ok = true;
        out.how = "keyboard";
        out.detail = "click, select-all, type " + std::to_string(request.text.size()) + " bytes at " +
                     std::to_string(cx) + "," + std::to_string(cy);
    } else if (action == "type") {
        click_at(cx, cy, 1, 1);
        usleep(80000);
        type_text(request.text);
        out.ok = true;
        out.how = "keyboard";
        out.detail = "click and type " + std::to_string(request.text.size()) + " bytes at " +
                     std::to_string(cx) + "," + std::to_string(cy);
    }
    api.close_display(display);
    return out.ok;
}

std::string LinuxOs::desktop_input(const std::string& command) const {
    XTestApi& api = xtest_api();
    if (!api.load() || !api.usable()) return "XTest unavailable (libX11 or libXtst missing)";
    const char* display_env = getenv("DISPLAY");
    if (display_env == nullptr) return "no DISPLAY for desktop input";
    void* display = api.open_display(display_env);
    if (display == nullptr) return "cannot open X display";
    // Parse the command: first word is the action.
    std::istringstream is(command);
    std::string action;
    is >> action;
    std::string result = "done";
    if (action == "move") {
        double x = 0, y = 0;
        if (!(is >> x >> y)) result = "usage: move x y";
        else {
            api.motion(display, -1, static_cast<int>(x), static_cast<int>(y), 0);
            api.flush(display);
        }
    } else if (action == "click") {
        double x = 0, y = 0;
        std::string button = "left";
        if (!(is >> x >> y)) result = "usage: click x y [left|right|double]";
        else {
            is >> button;
            api.motion(display, -1, static_cast<int>(x), static_cast<int>(y), 0);
            api.flush(display);
            usleep(30000);
            const unsigned btn = button == "right" ? 3 : 2;
            const int clicks = button == "double" ? 2 : 1;
            for (int i = 0; i < clicks; ++i) {
                api.button(display, btn, 1, 0);
                api.button(display, btn, 0, 0);
                api.flush(display);
                usleep(50000);
            }
        }
    } else if (action == "drag") {
        double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        if (!(is >> x1 >> y1 >> x2 >> y2)) result = "usage: drag x1 y1 x2 y2";
        else {
            api.motion(display, -1, static_cast<int>(x1), static_cast<int>(y1), 0);
            api.flush(display);
            usleep(30000);
            api.button(display, 1, 1, 0);
            api.flush(display);
            for (int step = 1; step <= 10; ++step) {
                const double t = step / 10.0;
                api.motion(display, -1, static_cast<int>(x1 + (x2 - x1) * t),
                           static_cast<int>(y1 + (y2 - y1) * t), 0);
                api.flush(display);
                usleep(15000);
            }
            api.button(display, 1, 0, 0);
            api.flush(display);
        }
    } else if (action == "scroll") {
        std::string direction = "down";
        int count = 3;
        if (!(is >> direction)) result = "usage: scroll up|down [n]";
        else {
            is >> count;
            count = std::max(1, std::min(count, 20));
            const unsigned btn = direction == "up" ? 4 : 5;
            for (int i = 0; i < count; ++i) {
                api.button(display, btn, 1, 0);
                api.button(display, btn, 0, 0);
                api.flush(display);
                usleep(20000);
            }
        }
    } else if (action == "type") {
        std::string text;
        std::getline(is, text);
        if (!text.empty() && text[0] == ' ') text.erase(0, 1);
        if (text.empty()) result = "usage: type <text>";
        else {
            for (char c : text) {
                const std::string name = c == ' ' ? "space" : std::string(1, c);
                const unsigned long keysym = api.string_to_keysym(name.c_str());
                if (keysym == 0) continue;
                const unsigned long keycode = api.keysym_to_keycode(display, keysym);
                if (keycode == 0) continue;
                api.key(display, static_cast<unsigned int>(keycode), 1, 0);
                api.key(display, static_cast<unsigned int>(keycode), 0, 0);
                api.flush(display);
                usleep(15000);
            }
        }
    } else if (action == "key") {
        std::string name;
        if (!(is >> name)) result = "usage: key <name>";
        else {
            // Comma-separated combination, e.g. "ctrl+l": hold modifiers.
            std::vector<std::string> parts;
            std::istringstream ks(name);
            std::string part;
            while (std::getline(ks, part, '+')) parts.push_back(part);
            std::vector<unsigned int> codes;
            for (const std::string& p : parts) {
                const std::string key_name = keysym_name(p);
                const unsigned long sym = api.string_to_keysym(key_name.c_str());
                const unsigned long code = sym != 0 ? api.keysym_to_keycode(display, sym) : 0;
                if (code != 0) codes.push_back(static_cast<unsigned int>(code));
            }
            for (unsigned int code : codes) {
                api.key(display, code, 1, 0);
                api.flush(display);
            }
            for (auto it = codes.rbegin(); it != codes.rend(); ++it) {
                api.key(display, *it, 0, 0);
                api.flush(display);
            }
        }
    } else {
        result = "usage: move x y | click x y [left|right|double] | drag x1 y1 x2 y2 | "
                 "scroll up|down [n] | type <text> | key <name>";
    }
    api.close_display(display);
    return result;
}

std::string LinuxOs::system_action(const std::string& action) const {
    do {
        if (action == "lock") {
            if (have("loginctl")) return capture("loginctl lock-session") + "locked";
            return "loginctl not available";
        }
        if (action == "suspend") {
            if (have("systemctl")) return capture("systemctl suspend");
            return "systemctl not available";
        }
        if (action == "volume up") {
            if (have("amixer")) return capture("amixer set Master 5%+");
            return "amixer not available";
        }
        if (action == "volume down") {
            if (have("amixer")) return capture("amixer set Master 5%-");
            return "amixer not available";
        }
        if (action == "mute") {
            if (have("amixer")) return capture("amixer set Master toggle");
            return "amixer not available";
        }
        if (action == "brightness up") {
            if (have("brightnessctl")) return capture("brightnessctl set +10%");
            return "brightnessctl not available";
        }
        if (action == "brightness down") {
            if (have("brightnessctl")) return capture("brightnessctl set 10%-");
            return "brightnessctl not available";
        }
    } while (false);
    return "usage: lock | suspend | volume up|down|mute | brightness up|down";
}

namespace {

// Runs `dws` with a timeout and returns its JSON stdout (empty on failure).
// `error` carries the CLI's error message, or why it could not run.
std::string dws_json(const std::string& args, std::string& error) {
    if (!have("dws")) {
        error = "dws CLI not installed (DingTalk Workspace CLI) - install it and run `dws auth login`";
        return {};
    }
    // dws writes JSON errors to stderr; capture both streams.
    const std::string output = capture("dws " + args + " --format json 2>&1", 30, 256 * 1024);
    if (output.empty()) {
        error = "dws returned no output";
        return {};
    }
    // dws reports failures as {"error":{...}} or {"ok":false,"error":{...}}.
    json::Value root;
    std::string parse_error;
    if (json::parse(output, root, parse_error) &&
        root.kind == json::Value::Kind::object) {
        const json::Value* err = root.get("error");
        if (err != nullptr && err->kind == json::Value::Kind::object) {
            const json::Value* message = err->get("message");
            error = message != nullptr && !message->str().empty()
                        ? message->str()
                        : output.substr(0, 160);
            const std::size_t hint = error.find("\n  hint:");
            if (hint != std::string::npos) error.resize(hint);
            if (error.find("access token") != std::string::npos ||
                error.find("not logged") != std::string::npos ||
                error.find("未登录") != std::string::npos) {
                error = "DingTalk CLI not logged in: run `dws auth login` first";
            }
            return {};
        }
        const json::Value* ok = root.get("ok");
        if (ok != nullptr && ok->kind == json::Value::Kind::boolean && !ok->boolean) {
            error = "dws reported failure";
            return {};
        }
    }
    return output;
}

std::string format_dws_items(const std::string& json_text, const char* const* keys,
                             std::size_t key_count,
                             const std::function<std::string(const json::Value&)>& format,
                             std::size_t limit) {
    json::Value root;
    std::string error;
    if (!json::parse(json_text, root, error) || root.kind != json::Value::Kind::object) {
        return {};
    }
    const json::Value* list = nullptr;
    for (std::size_t i = 0; i < key_count && list == nullptr; ++i) {
        const json::Value* v = root.get(keys[i]);
        if (v != nullptr && v->kind == json::Value::Kind::array) list = v;
    }
    if (list == nullptr) {
        const json::Value* result = root.get("result");
        if (result != nullptr && result->kind == json::Value::Kind::object) {
            for (std::size_t i = 0; i < key_count && list == nullptr; ++i) {
                const json::Value* v = result->get(keys[i]);
                if (v != nullptr && v->kind == json::Value::Kind::array) list = v;
            }
        }
    }
    if (list == nullptr) return {};
    std::string out;
    std::size_t count = 0;
    for (const json::Value& item : list->array) {
        if (count >= limit) break;
        const std::string line = format(item);
        if (line.empty()) continue;
        if (!out.empty()) out += "\n";
        out += line;
        ++count;
    }
    return out;
}

std::string field_str(const json::Value& item, std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        const json::Value* v = item.get(key);
        if (v != nullptr && v->kind == json::Value::Kind::string && !v->str().empty()) {
            return v->str();
        }
    }
    return {};
}

std::string clip_text(std::string text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return text;
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
    return text.substr(0, cut) + "...";
}

}  // namespace

namespace {

// Path to the bundled IMAP/SMTP helper script (platform/host/mail_imap.py).
std::string mail_script_path() {
    const char* env = getenv("WANYI_MAIL_SCRIPT");
    if (env != nullptr && *env != '\0') return env;
    // Host builds copy the script beside the binary (CMake configure_file);
    // tests and other callers may override WANYI_MAIL_SCRIPT.
#ifdef WANYI_HOST_MAIL_SCRIPT_PATH
    if (access(WANYI_HOST_MAIL_SCRIPT_PATH, R_OK) == 0) return WANYI_HOST_MAIL_SCRIPT_PATH;
#endif
    const char* source = getenv("WANYI_SOURCE_DIR");
    if (source != nullptr && *source != '\0') {
        const std::string candidate = std::string(source) + "/platform/host/mail_imap.py";
        if (access(candidate.c_str(), R_OK) == 0) return candidate;
    }
    return "platform/host/mail_imap.py";
}

std::string mail_config_path() {
    const char* env = getenv("WANYI_MAIL_CONFIG");
    if (env != nullptr && *env != '\0') return env;
    const char* home = getenv("HOME");
    if (home != nullptr && *home != '\0') {
        return std::string(home) + "/.wanyi-host/mail.json";
    }
    return {};
}

// Runs the IMAP/SMTP helper if a config file exists. Returns empty when no
// config is present (caller falls back to dws).
std::string mail_via_imap(const std::string& args_line, bool& used) {
    used = false;
    const std::string config = mail_config_path();
    if (config.empty() || access(config.c_str(), R_OK) != 0) return {};
    if (!have("python3")) return {};
    used = true;
    const std::string script = mail_script_path();
    const std::string cmd = "python3 " + shell_quote(script) + " " + shell_quote(config) + " " +
                            args_line;
    std::string output = capture(cmd, 25, 64 * 1024);
    return trim(output);
}

// DingTalk outgoing webhook fallback: ~/.wanyi-host/dingtalk.json with
// {"webhook": "https://oapi.dingtalk.com/robot/send?access_token=...",
//  "secret": "SEC..."} (secret optional, HMAC-SHA256 sign). Sends a plain text
// message when chat send has no dws login.
std::string dingtalk_webhook_path() {
    const char* env = getenv("WANYI_DINGTALK_CONFIG");
    if (env != nullptr && *env != '\0') return env;
    const char* home = getenv("HOME");
    if (home != nullptr && *home != '\0') {
        return std::string(home) + "/.wanyi-host/dingtalk.json";
    }
    return {};
}

}  // namespace

std::string LinuxOs::messaging(const std::string& command) const {
    const auto split = [](const std::string& text, std::size_t count) {
        std::vector<std::string> parts;
        std::size_t pos = 0;
        while (parts.size() + 1 < count) {
            const std::size_t sp = text.find(' ', pos);
            if (sp == std::string::npos) break;
            parts.push_back(trim(text.substr(pos, sp - pos)));
            pos = sp + 1;
        }
        if (pos <= text.size()) parts.push_back(trim(text.substr(pos)));
        while (parts.size() < count) parts.push_back({});
        return parts;
    };
    const std::string trim_command = trim(command);
    std::string error;
    const std::size_t sp = trim_command.find(' ');
    const std::string kind = sp == std::string::npos ? trim_command : trim_command.substr(0, sp);
    const std::string rest = sp == std::string::npos ? std::string() : trim(trim_command.substr(sp + 1));

    const auto mail_format = [](const json::Value& item) {
        const std::string subject = field_str(item, {"subject", "title"});
        const std::string from = field_str(item, {"from", "sender", "fromName", "senderName"});
        const std::string date = field_str(item, {"date", "time", "receivedTime", "lastModifiedDateTime"});
        const std::string id = field_str(item, {"messageId", "id", "threadId"});
        std::string line = subject.empty() ? "(no subject)" : subject;
        if (!from.empty()) line += " - " + from;
        if (!date.empty()) line += " (" + date + ")";
        if (!id.empty()) line += " id:" + id;
        return line;
    };
    const auto chat_format = [](const json::Value& item) {
        const std::string title = field_str(item, {"title", "name", "conversationName", "senderName"});
        const std::string text = field_str(item, {"content", "text", "lastMessage"});
        const std::string time = field_str(item, {"time", "createTime", "sentTime", "lastMessageTime"});
        const std::string id = field_str(item, {"openConversationId", "conversationId", "id",
                                                "messageId"});
        std::string line;
        if (!title.empty()) line += title + ": ";
        line += clip_text(text, 120);
        if (!time.empty()) line += " (" + time + ")";
        if (!id.empty()) line += " id:" + id;
        return line.empty() ? std::string("(empty message)") : line;
    };

    if (kind == "mail") {
        std::string sub, rest2;
        {
            const std::size_t sp2 = rest.find(' ');
            sub = sp2 == std::string::npos ? rest : rest.substr(0, sp2);
            rest2 = sp2 == std::string::npos ? std::string() : trim(rest.substr(sp2 + 1));
        }
        // Preferred backend: IMAP/SMTP over Python stdlib when a mail.json is
        // configured (no vendor CLI or dws login needed). Falls back to dws.
        if (sub == "unread" || sub == "recent" || sub == "search" || sub == "read" ||
            sub == "send") {
            std::string args_line;
            if (sub == "send") {
                const auto parts = split(rest2, 3);
                if (parts[0].empty() || parts[1].empty() || parts[2].empty()) {
                    return "usage: mail send <to> | <subject> | <content>";
                }
                args_line = "send " + shell_quote(parts[0]) + " " + shell_quote(parts[1]) + " " +
                            shell_quote(parts[2]);
            } else if (sub == "search") {
                if (rest2.empty()) return "usage: mail search <query>";
                args_line = "search " + shell_quote(rest2);
            } else if (sub == "read") {
                if (rest2.empty()) return "usage: mail read <messageId>";
                args_line = "read " + shell_quote(rest2);
            } else {
                args_line = sub + " " + shell_quote(rest2.empty() ? "5" : rest2);
            }
            bool used = false;
            const std::string imap_result = mail_via_imap(args_line, used);
            if (used) {
                return imap_result.empty() ? "mail failed (no output from IMAP helper)" : imap_result;
            }
        }
        if (sub == "unread" || sub == "recent") {
            const int requested = rest2.empty() ? 5 : std::atoi(rest2.c_str());
            const std::size_t limit = static_cast<std::size_t>(std::max(1, std::min(8, requested)));
            const std::string args = sub == "unread"
                                         ? "mail +unread-mail --size " + std::to_string(limit)
                                         : "mail +recent-mail --limit " + std::to_string(limit);
            const std::string output = dws_json(args, error);
            if (output.empty()) return "mail failed: " + error;
            const char* keys[] = {"items", "messages", "threads", "emails", "result"};
            const std::string lines = format_dws_items(output, keys, 5, mail_format, limit);
            if (lines.empty()) {
                json::Value root;
                std::string parse_error;
                if (json::parse(output, root, parse_error)) {
                    const json::Value* err = root.get("error");
                    if (err != nullptr) {
                        const std::string message = field_str(*err, {"message"});
                        return "mail failed: " + (message.empty() ? output.substr(0, 160) : message);
                    }
                }
                return "(no " + sub + " mail)";
            }
            return lines;
        }
        if (sub == "search") {
            if (rest2.empty()) return "usage: mail search <query>";
            const std::string output = dws_json("mail +search-mail --query " + shell_quote(rest2), error);
            if (output.empty()) return "mail search failed: " + error;
            const char* keys[] = {"items", "messages", "emails", "result"};
            const std::string lines = format_dws_items(output, keys, 4, mail_format, 8);
            return lines.empty() ? "(no matching mail)" : lines;
        }
        if (sub == "read") {
            if (rest2.empty()) return "usage: mail read <messageId>";
            const std::string output = dws_json("mail +message --id " + shell_quote(rest2), error);
            if (output.empty()) return "mail read failed: " + error;
            json::Value root;
            std::string parse_error;
            if (!json::parse(output, root, parse_error)) return "mail read failed: bad output";
            const json::Value* subject = root.get("subject");
            const json::Value* body = root.get("content");
            if (body == nullptr) body = root.get("body");
            if (body == nullptr) body = root.get("text");
            if (body != nullptr && body->kind == json::Value::Kind::object) body = body->get("content");
            std::string out;
            if (subject != nullptr) out = "Subject: " + subject->str() + "\n";
            if (body != nullptr && body->kind == json::Value::Kind::string) {
                out += body->str();
            } else {
                out += output.substr(0, 400);
            }
            return out;
        }
        if (sub == "send") {
            const auto parts = split(rest2, 3);
            const std::string to = parts[0];
            const std::string subject = parts[1];
            const std::string content = parts[2];
            if (to.empty() || subject.empty() || content.empty()) {
                return "usage: mail send <to> | <subject> | <content>";
            }
            const std::string output =
                dws_json("mail message send --to " + shell_quote(to) + " --subject " +
                             shell_quote(subject) + " --content " + shell_quote(content),
                         error);
            if (output.empty()) return "mail send failed: " + error;
            json::Value root;
            std::string parse_error;
            if (json::parse(output, root, parse_error)) {
                const json::Value* err = root.get("error");
                if (err != nullptr) {
                    const std::string message = field_str(*err, {"message"});
                    return "mail send failed: " + (message.empty() ? output.substr(0, 160) : message);
                }
            }
            return "mail sent";
        }
        return "usage: mail unread|recent [n] | mail search <q> | mail read <id> | "
               "mail send <to> | <subject> | <content>";
    }
    if (kind == "chat") {
        std::string sub, rest2;
        {
            const std::size_t sp2 = rest.find(' ');
            sub = sp2 == std::string::npos ? rest : rest.substr(0, sp2);
            rest2 = sp2 == std::string::npos ? std::string() : trim(rest.substr(sp2 + 1));
        }
        if (sub == "unread") {
            const std::string output = dws_json("chat +unread-chats", error);
            if (output.empty()) return "chat failed: " + error;
            const char* keys[] = {"chats", "items", "result"};
            const std::string lines = format_dws_items(output, keys, 3, chat_format, 8);
            return lines.empty() ? "(no unread chats)" : lines;
        }
        if (sub == "messages") {
            const auto parts = split(rest2, 2);
            if (parts[0].empty()) return "usage: chat messages <group|user> [limit]";
            const int limit = parts[1].empty() ? 5 : std::max(1, std::min(20, std::atoi(parts[1].c_str())));
            const std::string output = dws_json(
                "chat +chat-messages --group " + shell_quote(parts[0]) + " --limit " +
                    std::to_string(limit),
                error);
            if (output.empty()) return "chat messages failed: " + error;
            const char* keys[] = {"messages", "items", "result"};
            const std::string lines = format_dws_items(output, keys, 3, chat_format,
                                                       static_cast<std::size_t>(limit));
            return lines.empty() ? "(no messages or group not found)" : lines;
        }
        if (sub == "send") {
            const auto parts = split(rest2, 2);
            if (parts[0].empty() || parts[1].empty()) {
                return "usage: chat send <to> | <content>";
            }
            const std::string output =
                dws_json("chat +dm --to " + shell_quote(parts[0]) + " --content " +
                             shell_quote(parts[1]),
                         error);
            if (output.empty()) {
                // Fallback: an outgoing robot webhook when configured. (Reading
                // desktop chats without dws is done visually via screenshot +
                // desktop_control, not through this endpoint.)
                const std::string hook_path = dingtalk_webhook_path();
                std::ifstream hook_in(hook_path);
                std::string hook_json;
                if (hook_in) {
                    std::stringstream buffer;
                    buffer << hook_in.rdbuf();
                    hook_json = trim(buffer.str());
                }
                json::Value hook;
                std::string hook_error;
                if (!hook_json.empty() &&
                    json::parse(hook_json, hook, hook_error) && hook.get("webhook") != nullptr) {
                    const std::string url = hook.get("webhook")->str();
                    if (url.rfind("http", 0) == 0) {
                        const std::string text = parts[0] + ": " + parts[1];
                        std::string req = "{\"msgtype\":\"text\",\"text\":{\"content\":";
                        json::append_string(req, text);
                        req += "}}";
                        const std::string out = capture(
                            "curl -fsS -m 8 -H 'content-type: application/json' -d " +
                                shell_quote(req) + " " + shell_quote(url),
                            10, 8 * 1024);
                        if (!out.empty() && out.find("errcode\":0") != std::string::npos) {
                            return "message sent to " + parts[0] + " (via robot webhook)";
                        }
                        return "chat send failed: " + error +
                               " (robot webhook failed: " + clip_text(out, 80) + ")";
                    }
                }
                return "chat send failed: " + error;
            }
            json::Value root;
            std::string parse_error;
            if (json::parse(output, root, parse_error) && root.get("error") != nullptr) {
                const std::string message = field_str(*root.get("error"), {"message"});
                return "chat send failed: " + (message.empty() ? output.substr(0, 160) : message);
            }
            return "message sent to " + parts[0];
        }
        return "usage: chat unread | chat messages <group|user> [limit] | chat send <to> | <content>";
    }
    return "usage: messaging mail unread|recent|search|read|send | chat unread|messages|send";
}

}  // namespace agent::host
