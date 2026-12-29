#include "os_primitives.hpp"

#include "hooks.hpp"
#include "mini_json.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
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

bool capture_window_screen(const std::string& target, bool native, ScreenShot& out);

struct MonitorInfo {
    std::string name;  // e.g. eDP-1
    int x = 0, y = 0, width = 0, height = 0;
    bool primary = false;
};
std::vector<MonitorInfo> monitor_list();
bool find_monitor(const std::vector<MonitorInfo>& monitors, const std::string& which,
                  MonitorInfo& out);

bool spawn_detached_argv(const std::vector<std::string>& argv) {
    if (argv.empty()) return false;
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        const pid_t grandchild = fork();
        if (grandchild != 0) _exit(0);
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const std::string& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    int status = 0;
    (void)waitpid(pid, &status, 0);
    return true;
}

std::string trim(std::string text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\n' || text[b] == '\r')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\n' ||
                     text[e - 1] == '\r')) {
        --e;
    }
    return text.substr(b, e - b);
}

std::string lower_str(std::string text);

bool is_number(const std::string& text) {
    if (text.empty()) return false;
    char* end = nullptr;
    (void)std::strtod(text.c_str(), &end);
    return end != text.c_str() && *end == '\0';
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

// Layouts of Xlib's XKeyEvent / XButtonEvent / XMotionEvent (all 96 bytes)
// for background input: synthetic events delivered with XSendEvent directly
// to a target window, bypassing the pointer and keyboard focus. Field offsets
// match Xlib on 64-bit X11 (type, serial, send_event, display, window, root,
// subwindow, time, x, y, x_root, y_root, state, keycode/button/is_hint,
// same_screen).
struct XInputEventLayout {
    int type;
    int pad0;
    unsigned long serial;
    int send_event;
    int pad1;
    void* display;
    unsigned long window;
    unsigned long root;
    unsigned long subwindow;
    unsigned long time;
    int x;
    int y;
    int x_root;
    int y_root;
    unsigned int state;
    unsigned int detail;  // keycode / button / is_hint
    int same_screen;
};
static_assert(sizeof(XInputEventLayout) == 96, "XInputEvent layout");
static_assert(offsetof(XInputEventLayout, display) == 24, "display offset");
static_assert(offsetof(XInputEventLayout, state) == 80, "state offset");
static_assert(offsetof(XInputEventLayout, detail) == 84, "detail offset");
static_assert(offsetof(XInputEventLayout, same_screen) == 88, "same_screen offset");

// Layout of Xlib's XExposeEvent (64 bytes): a synthetic Expose asks an
// obscured window to repaint its XComposite backing pixmap before capture.
struct XExposeEventLayout {
    int type;
    int pad0;
    unsigned long serial;
    int send_event;
    int pad1;
    void* display;
    unsigned long window;
    int x;
    int y;
    int width;
    int height;
    int count;
    int pad2;
};
static_assert(sizeof(XExposeEventLayout) == 64, "XExposeEvent layout");
static_assert(offsetof(XExposeEventLayout, window) == 32, "expose window offset");
static_assert(offsetof(XExposeEventLayout, width) == 48, "expose width offset");

// Offsets of the XImage fields read from an XGetImage result (libX11 is
// dlopen'd, so Xlib.h is not included). Matches Xlib on 64-bit X11.
struct XImageLayout {
    int width;
    int height;
    int xoffset;
    int format;
    void* data;
    int byte_order;
    int bitmap_unit;
    int bitmap_bit_order;
    int bitmap_pad;
    int depth;
    int bytes_per_line;
    int bits_per_pixel;
    unsigned long red_mask;
    unsigned long green_mask;
    unsigned long blue_mask;
};
static_assert(sizeof(XImageLayout) == 80, "XImage layout size");
static_assert(offsetof(XImageLayout, data) == 16, "XImage data offset");
static_assert(offsetof(XImageLayout, byte_order) == 24, "XImage byte_order offset");
static_assert(offsetof(XImageLayout, bytes_per_line) == 44, "XImage stride offset");
static_assert(offsetof(XImageLayout, bits_per_pixel) == 48, "XImage bpp offset");
static_assert(offsetof(XImageLayout, red_mask) == 56, "XImage mask offset");
static_assert(offsetof(XImageLayout, blue_mask) == 72, "XImage mask end");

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
    // XkbKeycodeToKeysym(display, keycode, group, level): which keysym a
    // keycode produces at shift level 0 or 1, to decide whether a character
    // needs Shift held.
    unsigned long (*keycode_to_keysym)(void*, unsigned int, int, int) = nullptr;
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
    // XSetErrorHandler: Xlib's default handler exits the process on protocol
    // errors (e.g. XSetInputFocus on an override-redirect window); install a
    // no-op handler for the duration of a best-effort activation.
    void* (*set_error_handler)(void*) = nullptr;
    // Returns a pointer to a static no-op error handler function.
    // Minimizing (ICCCM WM_CHANGE_STATE): XIconifyWindow needs the screen.
    int (*default_screen)(void*) = nullptr;
    int (*iconify_window)(void*, unsigned long, int) = nullptr;
    // Extra X11 calls for background input / offscreen capture.
    int (*translate_coords)(void*, unsigned long, unsigned long, int, int, int*, int*,
                            unsigned long*) = nullptr;
    int (*get_geometry)(void*, unsigned long, unsigned long*, int*, int*, unsigned int*,
                        unsigned int*, unsigned int*, unsigned int*) = nullptr;
    void (*sync)(void*, int) = nullptr;
    // Direct window geometry (fallback when no EWMH window manager answers).
    int (*move_window)(void*, unsigned long, int, int) = nullptr;
    int (*resize_window)(void*, unsigned long, unsigned int, unsigned int) = nullptr;
    // XImage accessors (XGetImage / XFreePixmap / XDestroyImage).
    void* (*get_image)(void*, unsigned long, int, int, unsigned int, unsigned int,
                       unsigned long, int) = nullptr;
    int (*free_pixmap)(void*, unsigned long) = nullptr;
    unsigned long (*default_root_window)(void*) = nullptr;
    int (*destroy_image)(void*) = nullptr;

    bool load() {
        if (x11 != nullptr) return true;
        x11 = dlopen("libX11.so.6", RTLD_LAZY);
        if (x11 == nullptr) return false;
        xtst = dlopen("libXtst.so.6", RTLD_LAZY);
        open_display = reinterpret_cast<decltype(open_display)>(dlsym(x11, "XOpenDisplay"));
        close_display = reinterpret_cast<decltype(close_display)>(dlsym(x11, "XCloseDisplay"));
        flush = reinterpret_cast<decltype(flush)>(dlsym(x11, "XFlush"));
        if (xtst != nullptr) {
            motion = reinterpret_cast<decltype(motion)>(dlsym(xtst, "XTestFakeMotionEvent"));
            button = reinterpret_cast<decltype(button)>(dlsym(xtst, "XTestFakeButtonEvent"));
            key = reinterpret_cast<decltype(key)>(dlsym(xtst, "XTestFakeKeyEvent"));
        }
        keysym_to_keycode =
            reinterpret_cast<decltype(keysym_to_keycode)>(dlsym(x11, "XKeysymToKeycode"));
        string_to_keysym =
            reinterpret_cast<decltype(string_to_keysym)>(dlsym(x11, "XStringToKeysym"));
        keycode_to_keysym =
            reinterpret_cast<decltype(keycode_to_keysym)>(dlsym(x11, "XkbKeycodeToKeysym"));
        raise_win = reinterpret_cast<decltype(raise_win)>(dlsym(x11, "XRaiseWindow"));
        set_focus = reinterpret_cast<decltype(set_focus)>(dlsym(x11, "XSetInputFocus"));
        query_tree = reinterpret_cast<decltype(query_tree)>(dlsym(x11, "XQueryTree"));
        send_event = reinterpret_cast<decltype(send_event)>(dlsym(x11, "XSendEvent"));
        intern_atom = reinterpret_cast<decltype(intern_atom)>(dlsym(x11, "XInternAtom"));
        free_mem = reinterpret_cast<decltype(free_mem)>(dlsym(x11, "XFree"));
        set_error_handler =
            reinterpret_cast<decltype(set_error_handler)>(dlsym(x11, "XSetErrorHandler"));
        default_screen = reinterpret_cast<decltype(default_screen)>(dlsym(x11, "XDefaultScreen"));
        iconify_window = reinterpret_cast<decltype(iconify_window)>(dlsym(x11, "XIconifyWindow"));
        translate_coords =
            reinterpret_cast<decltype(translate_coords)>(dlsym(x11, "XTranslateCoordinates"));
        get_geometry = reinterpret_cast<decltype(get_geometry)>(dlsym(x11, "XGetGeometry"));
        sync = reinterpret_cast<decltype(sync)>(dlsym(x11, "XSync"));
        move_window = reinterpret_cast<decltype(move_window)>(dlsym(x11, "XMoveWindow"));
        resize_window = reinterpret_cast<decltype(resize_window)>(dlsym(x11, "XResizeWindow"));
        get_image = reinterpret_cast<decltype(get_image)>(dlsym(x11, "XGetImage"));
        free_pixmap = reinterpret_cast<decltype(free_pixmap)>(dlsym(x11, "XFreePixmap"));
        default_root_window =
            reinterpret_cast<decltype(default_root_window)>(dlsym(x11, "XDefaultRootWindow"));
        destroy_image = reinterpret_cast<decltype(destroy_image)>(dlsym(x11, "XDestroyImage"));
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

// libXcomposite (optional): redirects a window's rendering into an offscreen
// pixmap so a window can be captured even when it is obscured by other
// windows or unfocused. Loaded with dlopen; absent -> capture falls back to
// ffmpeg x11grab.
struct XCompositeApi {
    void* lib = nullptr;
    int (*redirect_window)(void*, unsigned long, int) = nullptr;
    void (*unredirect_window)(void*, unsigned long, int) = nullptr;
    unsigned long (*name_window_pixmap)(void*, unsigned long) = nullptr;

    bool load() {
        if (lib != nullptr) return usable();
        lib = dlopen("libXcomposite.so.1", RTLD_LAZY);
        if (lib == nullptr) return false;
        redirect_window = reinterpret_cast<decltype(redirect_window)>(
            dlsym(lib, "XCompositeRedirectWindow"));
        unredirect_window = reinterpret_cast<decltype(unredirect_window)>(
            dlsym(lib, "XCompositeUnredirectWindow"));
        name_window_pixmap = reinterpret_cast<decltype(name_window_pixmap)>(
            dlsym(lib, "XCompositeNameWindowPixmap"));
        return usable();
    }
    bool usable() const {
        return redirect_window != nullptr && unredirect_window != nullptr &&
               name_window_pixmap != nullptr;
    }
};

XCompositeApi& xcomposite_api() {
    static XCompositeApi api;
    return api;
}

// Xlib protocol-error handler that ignores everything: used around
// best-effort focus/activate calls so a BadMatch (e.g. XSetInputFocus on an
// override-redirect Qt window) does not terminate the process.
int ignore_x_error(void*, void*) { return 0; }

// Installs the no-op handler and returns the previous one (nullptr when the
// symbol is unavailable), so the caller can restore it.
void* push_ignore_x_errors(XTestApi& api) {
    if (api.set_error_handler == nullptr) return nullptr;
    return api.set_error_handler(reinterpret_cast<void*>(&ignore_x_error));
}

void pop_x_errors(XTestApi& api, void* previous) {
    if (api.set_error_handler != nullptr && previous != nullptr) {
        (void)api.set_error_handler(previous);
    }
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
    // Function keys are F1..F12 in X keysym names; models/scripts write "f3".
    if (key.size() >= 2 && key.size() <= 3 && (key[0] == 'f' || key[0] == 'F') &&
        std::isdigit(static_cast<unsigned char>(key[1]))) {
        bool digits = true;
        for (std::size_t i = 1; i < key.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(key[i]))) digits = false;
        }
        if (digits) {
            const int n = std::atoi(key.c_str() + 1);
            if (n >= 1 && n <= 24) return "F" + std::to_string(n);
        }
    }
    return key;
}

// Resolves one printable ASCII character to a keycode and whether Shift must
// be held on the active layout. An X keysym for ASCII is its codepoint, so
// XKeysymToKeycode handles letters, digits and punctuation alike (punct has
// no XStringToKeysym name); XkbKeycodeToKeysym tells which shift level
// produces it (e.g. 'A' and '!' are level 1 of the same key as 'a' and '1').
bool key_for_char(XTestApi& api, void* display, unsigned char ch, unsigned int& code,
                  bool& shift) {
    if (ch < 0x20 || ch > 0x7E) return false;
    const unsigned long sym = static_cast<unsigned long>(ch);
    const unsigned long kc = api.keysym_to_keycode(display, sym);
    if (kc == 0) return false;
    code = static_cast<unsigned int>(kc);
    shift = false;
    if (api.keycode_to_keysym != nullptr) {
        const unsigned long level0 = api.keycode_to_keysym(display, code, 0, 0);
        const unsigned long level1 = api.keycode_to_keysym(display, code, 0, 1);
        shift = level0 != sym && level1 == sym;
    }
    return true;
}

// Presses one printable ASCII character, holding Shift when the layout puts
// it on the shifted level.
bool xtest_press_char(XTestApi& api, void* display, unsigned char ch) {
    unsigned int code = 0;
    bool shift = false;
    if (!key_for_char(api, display, ch, code, shift)) return false;
    unsigned int shift_code = 0;
    if (shift) {
        const unsigned long sym = api.string_to_keysym("Shift_L");
        if (sym != 0) {
            shift_code = static_cast<unsigned int>(api.keysym_to_keycode(display, sym));
        }
    }
    if (shift_code != 0) {
        api.key(display, shift_code, 1, 0);
        api.flush(display);
    }
    api.key(display, code, 1, 0);
    api.key(display, code, 0, 0);
    api.flush(display);
    if (shift_code != 0) {
        api.key(display, shift_code, 0, 0);
        api.flush(display);
    }
    usleep(15000);
    return true;
}

// Holds a modifier and taps a key (e.g. ctrl+v): press modifier, tap key,
// release modifier. Returns false when either keycode is unknown.
bool xtest_chord(XTestApi& api, void* display, const char* modifier, const char* key) {
    const unsigned long mod_sym = api.string_to_keysym(keysym_name(modifier).c_str());
    const unsigned long key_sym = api.string_to_keysym(keysym_name(key).c_str());
    if (mod_sym == 0 || key_sym == 0) return false;
    const unsigned long mod_code = api.keysym_to_keycode(display, mod_sym);
    const unsigned long key_code = api.keysym_to_keycode(display, key_sym);
    if (mod_code == 0 || key_code == 0) return false;
    api.key(display, static_cast<unsigned int>(mod_code), 1, 0);
    api.flush(display);
    api.key(display, static_cast<unsigned int>(key_code), 1, 0);
    api.key(display, static_cast<unsigned int>(key_code), 0, 0);
    api.flush(display);
    api.key(display, static_cast<unsigned int>(mod_code), 0, 0);
    api.flush(display);
    usleep(120000);
    return true;
}

// Types text through XTest. Printable ASCII is sent key by key (with Shift);
// text outside ASCII cannot be synthesized as keysyms on most layouts, so it
// goes through the X clipboard (paste chord) when a clipboard writer is
// available, restoring the previous clipboard afterwards.
bool xtest_type_text(XTestApi& api, void* display, const std::string& text,
                     const std::function<std::string()>& read_clip,
                     const std::function<std::string(const std::string&)>& write_clip) {
    if (text.empty()) return true;
    bool ascii = true;
    for (unsigned char c : text) {
        if (c < 0x20 || c > 0x7E) {
            ascii = false;
            break;
        }
    }
    if (!ascii && read_clip && write_clip) {
        const std::string previous = read_clip();
        const std::string copied = write_clip(text);
        if (copied.rfind("copied", 0) == 0) {
            if (xtest_chord(api, display, "ctrl", "v")) {
                if (!previous.empty()) (void)write_clip(previous);
                return true;
            }
            if (!previous.empty()) (void)write_clip(previous);
        }
    }
    for (unsigned char c : text) {
        if (c == '\n' || c == '\r') {
            const unsigned long sym = api.string_to_keysym("Return");
            const unsigned long kc = sym != 0 ? api.keysym_to_keycode(display, sym) : 0;
            if (kc != 0) {
                api.key(display, static_cast<unsigned int>(kc), 1, 0);
                api.key(display, static_cast<unsigned int>(kc), 0, 0);
                api.flush(display);
                usleep(15000);
            }
            continue;
        }
        // Characters X cannot map on this layout are skipped rather than
        // typed as something else.
        (void)xtest_press_char(api, display, c);
    }
    return true;
}

// --- Background (window-targeted) input -------------------------------------
//
// Synthetic key/button/motion events delivered with XSendEvent straight to a
// target window. Unlike XTest (which injects into the X server's pointer and
// input focus), this leaves the real pointer and the focused window alone and
// works while the target is hidden behind other windows or on another
// workspace. Modifier state is carried in each event's `state` field (the X
// server does not track our synthetic key downs), so chords and keydown/keyup
// are tracked locally.
struct WindowInput {
    XTestApi& api;
    void* display = nullptr;
    unsigned long root = 0;
    unsigned long win = 0;
    int win_x = 0, win_y = 0;   // client origin on screen
    int px = 0, py = 0;         // last pointer position, window-local
    unsigned mods = 0;          // ShiftMask / ControlMask / Mod1Mask / Mod4Mask
    unsigned long clock_ms = 0;  // monotonic synthetic event time (ms)
    unsigned long last_time = 0;

    static constexpr unsigned kShift = 1;
    static constexpr unsigned kControl = 4;
    static constexpr unsigned kMod1 = 8;
    static constexpr unsigned kMod4 = 64;

    // Translates a screen-space point from the last screenshot into window
    // coordinates.
    void to_local(int sx, int sy, int& lx, int& ly) const {
        lx = sx - win_x;
        ly = sy - win_y;
        if (api.translate_coords != nullptr && display != nullptr && root != 0) {
            int dx = 0, dy = 0;
            unsigned long child = 0;
            if (api.translate_coords(display, root, win, sx, sy, &dx, &dy, &child)) {
                lx = dx;
                ly = dy;
            }
        }
    }
    bool send_input(int type, int mask, unsigned detail, unsigned state) {
        if (api.send_event == nullptr) return false;
        // Monotonic time: apps such as Blender's GHOST dedupe presses whose
        // (keycode, time) match the previous release (key auto-repeat), so a
        // constant 0 timestamp drops repeated characters like "aa" or "))".
        clock_ms += 10;
        const unsigned long stamp =
            last_time == 0 ? clock_ms
                           : (last_time + 1 > clock_ms ? last_time + 1 : clock_ms);
        last_time = stamp;
        XInputEventLayout ev{};
        ev.type = type;
        ev.display = display;
        ev.window = win;
        ev.root = root;
        ev.time = stamp;
        ev.x = px;
        ev.y = py;
        ev.x_root = win_x + px;
        ev.y_root = win_y + py;
        ev.state = state;
        ev.detail = detail;
        ev.same_screen = 1;
        (void)api.send_event(display, win, 1, mask, &ev);
        api.flush(display);
        return true;
    }
    void motion(int x, int y, unsigned state) {
        px = x;
        py = y;
        send_input(6 /* MotionNotify */, 64 /* PointerMotionMask */, 0, state);
        usleep(15000);
    }
    void button(unsigned btn, int press, unsigned state) {
        send_input(press ? 4 : 5, press ? 4 : 8, btn, state);
        usleep(30000);
    }
    void key(unsigned keycode, int press, unsigned state) {
        send_input(press ? 2 : 3, press ? 1 : 2, keycode, state);
        usleep(20000);
    }
    // Resolves a key name/combo part to a keycode (0 if unknown).
    unsigned keycode_of(const std::string& name) const {
        const std::string key_name = keysym_name(name);
        const unsigned long sym = api.string_to_keysym(key_name.c_str());
        const unsigned long code = sym != 0 ? api.keysym_to_keycode(display, sym) : 0;
        return static_cast<unsigned>(code);
    }
    // Modifier mask a key name contributes while held.
    unsigned modifier_mask(const std::string& name) const {
        const std::string key_name = keysym_name(name);
        if (key_name == "Shift_L" || key_name == "Shift_R") return kShift;
        if (key_name == "Control_L" || key_name == "Control_R") return kControl;
        if (key_name == "Alt_L" || key_name == "Alt_R") return kMod1;
        if (key_name == "Super_L" || key_name == "Super_R") return kMod4;
        return 0;
    }
    void tap_keycode(unsigned code) {
        if (code == 0) return;
        key(code, 1, mods);
        key(code, 0, mods);
    }
    // Presses a modifier and taps `code` with the updated state, then
    // releases the modifier.
    void chord(unsigned mod_code, unsigned mod_mask, unsigned code) {
        key(mod_code, 1, mods);
        mods |= mod_mask;
        key(code, 1, mods);
        key(code, 0, mods);
        key(mod_code, 0, mods);
        mods &= ~mod_mask;
    }
    bool press_char(unsigned char c) {
        unsigned code = 0;
        bool shift = false;
        if (!key_for_char(api, display, c, code, shift)) return false;
        unsigned shift_code = 0;
        if (shift) {
            const unsigned long sym = api.string_to_keysym("Shift_L");
            if (sym != 0) {
                shift_code = static_cast<unsigned>(api.keysym_to_keycode(display, sym));
            }
        }
        if (shift_code != 0) {
            key(shift_code, 1, mods);
            mods |= kShift;
        }
        key(code, 1, mods);
        key(code, 0, mods);
        if (shift_code != 0) {
            key(shift_code, 0, mods);
            mods &= ~kShift;
        }
        return true;
    }
    bool type_text(const std::string& text,
                   const std::function<std::string()>& read_clip,
                   const std::function<std::string(const std::string&)>& write_clip) {
        if (text.empty()) return true;
        bool ascii = true;
        for (unsigned char c : text) {
            if (c < 0x20 || c > 0x7E) {
                ascii = false;
                break;
            }
        }
        if (!ascii && read_clip && write_clip) {
            const std::string previous = read_clip();
            const std::string copied = write_clip(text);
            if (copied.rfind("copied", 0) == 0) {
                const unsigned ctrl = keycode_of("ctrl");
                const unsigned v = keycode_of("v");
                if (ctrl != 0 && v != 0) {
                    chord(ctrl, kControl, v);
                    usleep(80000);
                    if (!previous.empty()) (void)write_clip(previous);
                    return true;
                }
                if (!previous.empty()) (void)write_clip(previous);
            }
        }
        for (unsigned char c : text) {
            if (c == '\n' || c == '\r') {
                tap_keycode(keycode_of("Return"));
                continue;
            }
            (void)press_char(c);
            usleep(5000);
        }
        return true;
    }
};

// Tracked key-down state for background `keydown`/`keyup` across the actions
// of one call: modifier masks are local to the window sender, mirroring what
// the X server would track for XTest.
void window_key_action(WindowInput& in, const std::string& action, const std::string& name) {
    std::vector<std::string> parts;
    std::istringstream ks(name);
    std::string part;
    while (std::getline(ks, part, '+')) parts.push_back(part);
    const int down = action == "keydown" ? 1 : 0;
    if (!down) {
        // Release in reverse order so modifiers come up after the keys they
        // modified.
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            const unsigned code = in.keycode_of(*it);
            if (code == 0) continue;
            in.key(code, 0, in.mods);
            in.mods &= ~in.modifier_mask(*it);
        }
        return;
    }
    for (const std::string& p : parts) {
        const unsigned code = in.keycode_of(p);
        if (code == 0) continue;
        in.key(code, 1, in.mods);
        in.mods |= in.modifier_mask(p);
    }
}

// Applies one desktop_control action to a background window. Coordinates are
// screen pixels (already mapped by the executor); the sender converts them to
// window-local coordinates. Returns "done" or a short usage/error line.
std::string window_desktop_action(WindowInput& in, const std::string& command,
                                  const std::function<std::string()>& read_clip,
                                  const std::function<std::string(const std::string&)>& write_clip) {
    std::istringstream is(command);
    std::string action;
    is >> action;
    std::string result = "done";
    if (action == "move") {
        double sx = 0, sy = 0;
        if (!(is >> sx >> sy)) {
            result = "usage: move x y";
        } else {
            int lx = 0, ly = 0;
            in.to_local(static_cast<int>(sx), static_cast<int>(sy), lx, ly);
            in.motion(lx, ly, 0);
        }
    } else if (action == "click") {
        double sx = 0, sy = 0;
        std::string button = "left";
        if (!(is >> sx >> sy)) {
            result = "usage: click x y [left|right|middle|double]";
        } else {
            is >> button;
            int lx = 0, ly = 0;
            in.to_local(static_cast<int>(sx), static_cast<int>(sy), lx, ly);
            in.motion(lx, ly, 0);
            usleep(20000);
            const std::string kind = lower_str(button);
            const unsigned btn = x11_button_number(kind);
            const int clicks = kind == "double" ? 2 : 1;
            for (int i = 0; i < clicks; ++i) {
                in.button(btn, 1, 0);
                in.button(btn, 0, 0);
                usleep(40000);
            }
        }
    } else if (action == "drag") {
        double sx1 = 0, sy1 = 0, sx2 = 0, sy2 = 0;
        if (!(is >> sx1 >> sy1 >> sx2 >> sy2)) {
            result = "usage: drag x1 y1 x2 y2";
        } else {
            int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            in.to_local(static_cast<int>(sx1), static_cast<int>(sy1), x1, y1);
            in.to_local(static_cast<int>(sx2), static_cast<int>(sy2), x2, y2);
            in.motion(x1, y1, 0);
            in.button(1, 1, 0);
            for (int step = 1; step <= 10; ++step) {
                const double t = step / 10.0;
                in.motion(static_cast<int>(x1 + (x2 - x1) * t),
                          static_cast<int>(y1 + (y2 - y1) * t), 256 /* Button1Mask */);
            }
            in.button(1, 0, 256);
        }
    } else if (action == "scroll") {
        std::string first;
        is >> first;
        std::string direction = first;
        if (!first.empty() && is_number(first)) {
            double sy = 0;
            if (!(is >> sy >> direction)) {
                result = "usage: scroll [x y] up|down|left|right [n]";
                direction.clear();
            } else {
                int lx = 0, ly = 0;
                in.to_local(static_cast<int>(std::strtod(first.c_str(), nullptr)),
                            static_cast<int>(sy), lx, ly);
                in.motion(lx, ly, 0);
            }
        } else if (first.empty()) {
            result = "usage: scroll [x y] up|down|left|right [n]";
            direction.clear();
        }
        if (!direction.empty()) {
            int count = 3;
            is >> count;
            count = std::max(1, std::min(count, 20));
            const std::string dir = lower_str(direction);
            const unsigned btn = (dir == "up") ? 4 : (dir == "down") ? 5 : (dir == "left") ? 6
                                 : (dir == "right") ? 7 : 0;
            if (btn == 0) {
                result = "usage: scroll [x y] up|down|left|right [n]";
            } else {
                for (int i = 0; i < count; ++i) {
                    in.button(btn, 1, 0);
                    in.button(btn, 0, 0);
                    usleep(15000);
                }
            }
        }
    } else if (action == "type") {
        std::string text;
        std::getline(is, text);
        if (!text.empty() && text[0] == ' ') text.erase(0, 1);
        if (text.empty()) {
            result = "usage: type <text>";
        } else {
            in.type_text(text, read_clip, write_clip);
        }
    } else if (action == "keydown" || action == "keyup") {
        std::string name;
        if (!(is >> name)) {
            result = "usage: " + action + " <key>";
        } else {
            window_key_action(in, action, name);
        }
    } else if (action == "key") {
        std::string name;
        if (!(is >> name)) {
            result = "usage: key <name>";
        } else {
            std::vector<std::string> parts;
            std::istringstream ks(name);
            std::string part;
            while (std::getline(ks, part, '+')) parts.push_back(part);
            if (parts.size() == 1 && parts[0].size() == 1 &&
                static_cast<unsigned char>(parts[0][0]) >= 0x21 &&
                static_cast<unsigned char>(parts[0][0]) <= 0x7E) {
                if (!in.press_char(static_cast<unsigned char>(parts[0][0]))) {
                    result = "unknown key '" + name + "'";
                }
            } else {
                std::vector<unsigned> codes;
                std::vector<unsigned> masks;
                std::string unknown;
                for (const std::string& p : parts) {
                    const unsigned code = in.keycode_of(p);
                    if (code != 0) {
                        codes.push_back(code);
                        masks.push_back(in.modifier_mask(p));
                    } else if (unknown.empty()) {
                        unknown = p;
                    }
                }
                if (!unknown.empty() || codes.empty()) {
                    result = "unknown key '" + name + "'";
                } else {
                    // Modifiers in the combo are reflected in every event's
                    // state (the X server does not track synthetic key
                    // downs); all keys press in order and release in reverse.
                    unsigned chord_mods = in.mods;
                    for (unsigned mask : masks) chord_mods |= mask;
                    for (unsigned code : codes) in.key(code, 1, chord_mods);
                    for (std::size_t i = codes.size(); i-- > 0;) {
                        in.key(codes[i], 0, chord_mods);
                    }
                }
            }
        }
    } else {
        result = "usage: move x y | click x y [left|right|middle|double] | drag x1 y1 x2 y2 | "
                 "scroll [x y] up|down|left|right [n] | type <text> | key <name> | "
                 "keydown|keyup <key>";
    }
    return result;
}

}  // namespace

unsigned x11_button_number(const std::string& name) {
    const std::string kind = lower_str(trim(name));
    if (kind == "right") return 3;
    if (kind == "middle") return 2;
    return 1;
}

std::string x11_keysym_name(const std::string& key) { return keysym_name(key); }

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
    // Fallback without xclip/xsel/wl-copy: a detached Tk process owns the
    // X11 CLIPBOARD selection and serves paste requests for a while. Exiting
    // immediately loses the selection when no clipboard manager is running,
    // so it stays alive until another program takes ownership (it checks the
    // selection owner) or the hold timeout passes. A quick Tk read confirms
    // the value is visible before returning.
    const std::string holder =
        "import sys, time, tkinter as tk\n"
        "r = tk.Tk(); r.withdraw()\n"
        "r.clipboard_clear(); r.clipboard_append(sys.argv[1]); r.update()\n"
        "try:\n"
        "    import ctypes\n"
        "    x = ctypes.CDLL('libX11.so.6')\n"
        "    x.XOpenDisplay.restype = ctypes.c_void_p\n"
        "    x.XInternAtom.restype = ctypes.c_ulong\n"
        "    x.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]\n"
        "    x.XGetSelectionOwner.restype = ctypes.c_ulong\n"
        "    x.XGetSelectionOwner.argtypes = [ctypes.c_void_p, ctypes.c_ulong]\n"
        "    d = x.XOpenDisplay(None)\n"
        "    atom = x.XInternAtom(d, b'CLIPBOARD', 0)\n"
        "    mine = x.XGetSelectionOwner(d, atom)\n"
        "except Exception:\n"
        "    mine = 0; atom = 0; d = None; x = None\n"
        "deadline = time.time() + float(sys.argv[2])\n"
        "while time.time() < deadline:\n"
        "    r.update(); time.sleep(0.05)\n"
        "    if x is not None:\n"
        "        try:\n"
        "            if x.XGetSelectionOwner(d, atom) != mine: break\n"
        "        except Exception: pass\n";
    const std::string reader =
        "import sys, tkinter as tk; r=tk.Tk(); r.withdraw(); "
        "print('ok' if r.clipboard_get() == sys.argv[1] else 'no')";
    // Start the detached holder, then verify from a second process that the
    // selection really serves the text.
    (void)spawn_detached_argv({"python3", "-c", holder, text, "60"});
    usleep(350000);
    const std::string check = capture("python3 -c " + shell_quote(reader) + " " +
                                          shell_quote(text) + " 2>/dev/null",
                                      3, 1024);
    if (check == "ok") return "copied (via X11/tk)";
    return "no clipboard tool available (install xclip, xsel, wl-clipboard or python3-tk)";
}

std::string LinuxOs::open_url(const std::string& url) const {
    const std::string target = trim(url);
    if (target.empty()) return "usage: open_url <http(s) URL | file:// URL | local path>";
    const bool scheme = target.rfind("http://", 0) == 0 || target.rfind("https://", 0) == 0 ||
                        target.rfind("file://", 0) == 0 || target.rfind("mailto:", 0) == 0;
    if (!scheme) {
        // A local path: must exist (file or directory) so a typo is reported
        // instead of handing xdg-open an argument it would treat as a URL.
        if (target.find("://") != std::string::npos || target.find(":") != std::string::npos) {
            return "only http(s)/file URLs or local paths can be opened";
        }
        std::error_code ec;
        if (!std::filesystem::exists(target, ec)) {
            return "path does not exist: " + target;
        }
    }
    if (!have("xdg-open")) return "xdg-open not available";
    const pid_t pid = fork();
    if (pid == 0) {
        setsid();
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("xdg-open", "xdg-open", target.c_str(), static_cast<char*>(nullptr));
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

// Captures one screen region with Pillow: origin/size in virtual-desktop
// pixels; `max_edge` bounds the saved image's longest side (<= 0 keeps the
// native resolution, used when small UI text must stay readable).
bool capture_region_screen(const MonitorInfo& region, int max_edge, ScreenShot& out) {
    out = ScreenShot{};
    if (getenv("DISPLAY") == nullptr && getenv("WAYLAND_DISPLAY") == nullptr) {
        out.error = "no DISPLAY/WAYLAND_DISPLAY for screen capture";
        return false;
    }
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
        script_file << "import base64, io, sys\n"
               "from PIL import ImageGrab\n"
               "x0, y0, x1, y1, max_edge = [int(v) for v in sys.argv[1:6]]\n"
               "im = ImageGrab.grab(bbox=(x0, y0, x1, y1), all_screens=True)\n"
               "sw, sh = im.size\n"
               "if max_edge > 0:\n"
               "    im.thumbnail((max_edge, max_edge))\n"
               "buf = io.BytesIO()\n"
               "im.save(buf, format='JPEG', quality=75)\n"
               "open('"
            << image << "', 'wb').write(buf.getvalue())\n"
               "print(im.size[0], im.size[1], sw, sh)\n"
               "print(base64.b64encode(buf.getvalue()).decode())\n";
    }
    std::string script_args = "python3 " + shell_quote(path) + " " +
                              std::to_string(region.x) + " " + std::to_string(region.y) + " " +
                              std::to_string(region.x + region.width) + " " +
                              std::to_string(region.y + region.height) + " " +
                              std::to_string(max_edge);
    const std::string output = capture(script_args, 8, 4 * 1024 * 1024);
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
    out.origin_x = region.x;
    out.origin_y = region.y;
    if (access(image.c_str(), R_OK) == 0) out.image_path = image;
    return true;
}

bool LinuxOs::capture_screen(const std::string& target, ScreenShot& out) const {
    std::string t = trim(target);
    bool native = false;
    // Screenshot grammar (all forms share one primitive):
    //   "" | "screen"            the whole virtual desktop
    //   "monitor <name|index>"   one connected monitor (see window_control monitors)
    //   "region x y w h"         a rectangle in screen pixels
    //   "<window title|id>"      one application window
    // "native" anywhere keeps the source resolution instead of scaling the
    // longest edge to kMaxEdge.
    std::vector<std::string> tokens;
    {
        std::istringstream is(t);
        std::string word;
        while (is >> word) tokens.push_back(word);
    }
    for (auto it = tokens.begin(); it != tokens.end();) {
        if (lower_str(*it) == "native") {
            native = true;
            it = tokens.erase(it);
        } else {
            ++it;
        }
    }
    if (!tokens.empty() && lower_str(tokens[0]) == "monitor") {
        if (tokens.size() < 2) {
            out = ScreenShot{};
            out.error = "usage: screenshot monitor <name|index> (see window_control monitors)";
            return false;
        }
        std::string which = tokens[1];
        for (std::size_t i = 2; i < tokens.size(); ++i) which += " " + tokens[i];
        const std::vector<MonitorInfo> monitors = monitor_list();
        MonitorInfo m;
        if (!find_monitor(monitors, which, m)) {
            out = ScreenShot{};
            out.error = "no monitor matching '" + which + "'";
            return false;
        }
        return capture_region_screen(m, native ? 0 : kMaxEdge, out);
    }
    if (!tokens.empty() && lower_str(tokens[0]) == "region") {
        if (tokens.size() != 5 || !is_number(tokens[1]) || !is_number(tokens[2]) ||
            !is_number(tokens[3]) || !is_number(tokens[4])) {
            out = ScreenShot{};
            out.error = "usage: screenshot region x y w h [native]";
            return false;
        }
        MonitorInfo region;
        region.x = std::atoi(tokens[1].c_str());
        region.y = std::atoi(tokens[2].c_str());
        region.width = std::atoi(tokens[3].c_str());
        region.height = std::atoi(tokens[4].c_str());
        if (region.width <= 0 || region.height <= 0) {
            out = ScreenShot{};
            out.error = "screenshot region needs a positive width and height";
            return false;
        }
        return capture_region_screen(region, native ? 0 : kMaxEdge, out);
    }
    if (tokens.size() == 1 && lower_str(tokens[0]) == "screen") tokens.clear();
    if (!tokens.empty()) {
        std::string window_target;
        for (const std::string& w : tokens) {
            if (!window_target.empty()) window_target += " ";
            window_target += w;
        }
        return capture_window_screen(window_target, native, out);
    }
    const std::vector<MonitorInfo> monitors = monitor_list();
    MonitorInfo full;
    if (!monitors.empty()) {
        // The virtual desktop is the bounding box of all monitors.
        int min_x = monitors[0].x, min_y = monitors[0].y;
        int max_x = monitors[0].x + monitors[0].width;
        int max_y = monitors[0].y + monitors[0].height;
        for (const MonitorInfo& m : monitors) {
            min_x = std::min(min_x, m.x);
            min_y = std::min(min_y, m.y);
            max_x = std::max(max_x, m.x + m.width);
            max_y = std::max(max_y, m.y + m.height);
        }
        full.x = min_x;
        full.y = min_y;
        full.width = max_x - min_x;
        full.height = max_y - min_y;
    } else {
        full.width = 0;
        full.height = 0;
    }
    if (full.width > 0 && full.height > 0) {
        return capture_region_screen(full, native ? 0 : kMaxEdge, out);
    }
    // No monitor information: grab the whole screen without a bbox.
    out = ScreenShot{};
    static unsigned shot_seq = 0;
    const std::string image = "/tmp/wanyi_host_shot_" + std::to_string(getpid()) + "_" +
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
               "if " << (native ? 0 : kMaxEdge) << " > 0:\n"
               "    im.thumbnail((" << (native ? 0 : kMaxEdge) << ", "
            << (native ? 0 : kMaxEdge) << "))\n"
               "buf = io.BytesIO()\n"
               "im.save(buf, format='JPEG', quality=75)\n"
               "open('" << image << "', 'wb').write(buf.getvalue())\n"
               "print(im.size[0], im.size[1], sw, sh)\n"
               "print(base64.b64encode(buf.getvalue()).decode())\n";
    }
    const std::string output = capture("python3 " + shell_quote(path), 8, 4 * 1024 * 1024);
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

// Strips one pair of matching surrounding single/double quotes (models often
// pass window titles like "Blender File View" with quotes).
std::string unquote_target(std::string text) {
    text = trim(text);
    if (text.size() >= 2 &&
        ((text.front() == '"' && text.back() == '"') ||
         (text.front() == '\'' && text.back() == '\''))) {
        text = trim(text.substr(1, text.size() - 2));
    }
    return text;
}

// Finds a top-level X11 window by id ("0x...") or by title / WM_CLASS
// substring (case-insensitive). Uses xwininfo -root -tree (works without
// focus and for occluded windows; window capture itself reads the window's
// pixmap). Prefers the largest matching viewable window.
bool find_window(const std::string& target, WindowInfo& out) {
    if (getenv("DISPLAY") == nullptr) return false;
    const std::string needle = lower_str(unquote_target(target));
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
        // WM_CLASS is ("instance" "class"); keep the class name as the
        // canonical app label (window titles vary per document/save state).
        std::string classes;
        std::string app_class;
        if (paren != std::string::npos) {
            const std::size_t p2 = line.find(')', paren);
            const std::string raw = line.substr(paren, p2 == std::string::npos
                                                             ? std::string::npos
                                                             : p2 - paren);
            classes = lower_str(raw);
            const std::size_t q1 = raw.find('"');
            if (q1 != std::string::npos) {
                const std::size_t q2 = raw.find('"', q1 + 1);
                const std::size_t q3 = q2 == std::string::npos ? std::string::npos
                                                               : raw.find('"', q2 + 1);
                const std::size_t q4 = q3 == std::string::npos ? std::string::npos
                                                               : raw.find('"', q3 + 1);
                if (q3 != std::string::npos && q4 != std::string::npos) {
                    app_class = raw.substr(q3 + 1, q4 - q3 - 1);
                } else if (q2 != std::string::npos) {
                    app_class = raw.substr(q1 + 1, q2 - q1 - 1);
                }
            }
        }
        // Mutter's window-frame wrapper carries the client title too; skip it
        // so the capture and coordinates refer to the application window.
        if (classes.find("mutter-x11-frames") != std::string::npos) continue;
        win.wm_class = app_class;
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

// --- Installed applications (desktop entries) -------------------------------
//
// Finds apps from XDG desktop entries and starts them. A desktop entry is a
// .ini file ([Desktop Entry] Name/Exec/Keywords/...); the same entry's name,
// id, keywords, comment, Exec and StartupWMClass are matched so the model can
// say "open DingTalk" / "打开浏览器" in any language the entry describes.
// Launching uses `gio launch <file>` (handles Terminal=true, %F/%U, working
// directory) and falls back to running the parsed Exec detached.

namespace {

struct DesktopEntry {
    std::string id;          // file name without .desktop, e.g. com.alibabainc.dingtalk
    std::string path;        // full .desktop path
    std::string name;        // display Name (locale-preferred)
    std::string name_default;
    std::vector<std::string> names;   // Name, localized Name[xx], GenericName
    std::vector<std::string> keywords; // Keywords= (semicolon-separated)
    std::string comment;
    std::string exec;
    std::string wm_class;
    std::string try_exec;
    bool terminal = false;
    bool hidden = false;
    bool no_display = false;
    bool is_application = true;
};

std::string unescape_desktop(std::string text) {
    // Desktop Entry spec string escapes (\s \n \t \r \\).
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            const char n = text[i + 1];
            if (n == 's') out += ' ';
            else if (n == 'n') out += '\n';
            else if (n == 't') out += '\t';
            else if (n == 'r') out += '\r';
            else if (n == '\\') out += '\\';
            else out += n;
            ++i;
        } else {
            out += text[i];
        }
    }
    return out;
}

bool parse_desktop_entry(const std::string& path, const std::string& id, DesktopEntry& out) {
    std::ifstream in(path);
    if (!in) return false;
    out = DesktopEntry{};
    out.path = path;
    out.id = id;
    bool in_main = false;
    bool saw_type = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        if (t.front() == '[' && t.back() == ']') {
            in_main = t == "[Desktop Entry]";
            continue;
        }
        if (!in_main) continue;
        const std::size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(t.substr(0, eq));
        const std::string value = unescape_desktop(trim(t.substr(eq + 1)));
        // Locale suffix: prefer zh_CN/en, but collect all names for matching.
        if (key.rfind("Name[", 0) == 0) {
            if (!value.empty()) out.names.push_back(value);
        } else if (key == "Name") {
            out.name_default = value;
        } else if (key == "GenericName") {
            if (!value.empty()) out.names.push_back(value);
        } else if (key.rfind("GenericName[", 0) == 0) {
            if (!value.empty()) out.names.push_back(value);
        } else if (key == "Keywords") {
            std::istringstream ks(value);
            std::string k;
            while (std::getline(ks, k, ';')) {
                k = trim(k);
                if (!k.empty()) out.keywords.push_back(k);
            }
        } else if (key.rfind("Keywords[", 0) == 0) {
            std::istringstream ks(value);
            std::string k;
            while (std::getline(ks, k, ';')) {
                k = trim(k);
                if (!k.empty()) out.keywords.push_back(k);
            }
        } else if (key == "Comment") {
            out.comment = value;
        } else if (key == "Exec") {
            out.exec = value;
        } else if (key == "StartupWMClass") {
            out.wm_class = value;
        } else if (key == "TryExec") {
            out.try_exec = value;
        } else if (key == "Terminal") {
            out.terminal = value == "true";
        } else if (key == "Hidden") {
            out.hidden = value == "true";
        } else if (key == "NoDisplay") {
            out.no_display = value == "true";
        } else if (key == "Type") {
            saw_type = true;
            out.is_application = value == "Application";
        }
    }
    if (!saw_type) out.is_application = true;
    if (out.name.empty()) out.name = out.name_default;
    // Pick a locale-preferred name: zh_CN/zh when the entry has one, else
    // the default Name.
    const char* lang = getenv("LANG");
    const bool prefer_zh = lang != nullptr && std::string(lang).rfind("zh", 0) == 0;
    std::ifstream in2(path);
    std::string preferred;
    bool in2_main = false;
    while (std::getline(in2, line)) {
        const std::string t = trim(line);
        if (t.rfind("[Desktop Entry]", 0) == 0) {
            in2_main = true;
            continue;
        }
        if (t.empty() || t[0] == '[') {
            if (t.rfind("[Desktop Action", 0) != 0) in2_main = false;
            continue;
        }
        if (!in2_main) continue;
        if (prefer_zh) {
            if (t.rfind("Name[zh_CN]=", 0) == 0) preferred = unescape_desktop(trim(t.substr(12)));
            else if (preferred.empty() && t.rfind("Name[zh]=", 0) == 0)
                preferred = unescape_desktop(trim(t.substr(9)));
        } else {
            if (t.rfind("Name[en_US]=", 0) == 0) preferred = unescape_desktop(trim(t.substr(12)));
            else if (t.rfind("Name[en]=", 0) == 0) preferred = unescape_desktop(trim(t.substr(9)));
            else if (preferred.empty() && t.rfind("Name[en_GB]=", 0) == 0)
                preferred = unescape_desktop(trim(t.substr(12)));
        }
    }
    if (!preferred.empty()) out.name = preferred;
    if (out.name.empty()) out.name = out.id;
    if (!out.name_default.empty() && out.name_default != out.name) {
        // Keep the default in the searchable set too.
        out.names.push_back(out.name_default);
    }
    return !out.exec.empty();
}

// Collects entries from the standard application directories. $HOME/.local
// and /usr/local win on duplicate ids (later overrides earlier), matching
// XDG_DATA_DIRS precedence.
std::vector<DesktopEntry> load_desktop_entries(const std::string& home) {
    std::vector<std::string> dirs;
    const char* data_home = getenv("XDG_DATA_HOME");
    if (data_home != nullptr && *data_home != '\0') {
        dirs.push_back(std::string(data_home) + "/applications");
    } else if (!home.empty()) {
        dirs.push_back(home + "/.local/share/applications");
    }
    const char* data_dirs = getenv("XDG_DATA_DIRS");
    const std::string sys = (data_dirs != nullptr && *data_dirs != '\0')
                                ? std::string(data_dirs)
                                : std::string("/usr/local/share:/usr/share");
    std::istringstream ds(sys);
    std::string dir;
    while (std::getline(ds, dir, ':')) {
        if (!dir.empty()) dirs.push_back(dir + "/applications");
    }
    std::vector<DesktopEntry> entries;
    std::vector<std::string> seen;
    for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
        std::error_code ec;
        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator fit(*it, ec), end; !ec && fit != end;
             fit.increment(ec)) {
            if (!fit->is_regular_file(ec)) continue;
            if (fit->path().extension() != ".desktop") continue;
            files.push_back(fit->path());
        }
        std::sort(files.begin(), files.end());
        for (const auto& file : files) {
            const std::string id = file.stem().string();
            DesktopEntry entry;
            if (!parse_desktop_entry(file.string(), id, entry)) continue;
            if (!entry.is_application || entry.hidden) continue;
            // A higher-priority directory's entry overrides a duplicate id.
            bool replaced = false;
            for (DesktopEntry& have : entries) {
                if (have.id == id) {
                    have = entry;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) entries.push_back(std::move(entry));
        }
    }
    std::sort(entries.begin(), entries.end(), [](const DesktopEntry& a, const DesktopEntry& b) {
        return lower_str(a.name) < lower_str(b.name);
    });
    return entries;
}

// Scores how well an entry matches a query: 0 = no match. Higher is better.
int match_desktop_entry(const DesktopEntry& e, const std::string& query) {
    const std::string needle = lower_str(trim(query));
    if (needle.empty()) return 0;
    int score = 0;
    const auto consider = [&](const std::string& hay, int weight) {
        if (hay.empty()) return;
        const std::string h = lower_str(hay);
        if (h == needle) score = std::max(score, weight * 3);
        else if (h.find(needle) == 0) score = std::max(score, weight * 2);
        else if (h.find(needle) != std::string::npos) score = std::max(score, weight);
    };
    consider(e.id, 10);
    consider(e.name, 10);
    consider(e.name_default, 9);
    for (const std::string& n : e.names) consider(n, 6);
    for (const std::string& k : e.keywords) consider(k, 4);
    consider(e.comment, 2);
    consider(e.wm_class, 8);
    // Also compare the executable basename (e.g. "dingtalk" for
    // /opt/.../Elevator.sh? no; but "gnome-terminal" for Terminal).
    if (!e.exec.empty()) {
        std::string exe = e.exec;
        if (exe.front() == '"') {
            const std::size_t q = exe.find('"', 1);
            exe = q == std::string::npos ? exe.substr(1) : exe.substr(1, q - 1);
        } else {
            const std::size_t sp = exe.find(' ');
            if (sp != std::string::npos) exe = exe.substr(0, sp);
        }
        const std::size_t slash = exe.rfind('/');
        if (slash != std::string::npos) exe = exe.substr(slash + 1);
        consider(exe, 5);
    }
    return score;
}

// Best desktop entry for a query (highest score; ties keep alphabetical
// order). Returns false when nothing matches.
bool find_desktop_entry(const std::vector<DesktopEntry>& entries, const std::string& query,
                        DesktopEntry& out) {
    int best = 0;
    for (const DesktopEntry& e : entries) {
        const int score = match_desktop_entry(e, query);
        if (score > best) {
            best = score;
            out = e;
        }
    }
    return best > 0;
}

// Runs an Exec command line detached from the agent (double-fork so the
// child is reparented and survives the agent): argv split respecting quotes,
// then execvp. Field codes (%f %F %u %U etc.) are removed because there is no
// file/URL argument.
bool spawn_detached(const std::string& command, pid_t& pid_out, std::string& error) {
    std::vector<std::string> args;
    std::string cur;
    bool in_quote = false;
    bool has_token = false;
    for (char c : command) {
        if (c == '"') {
            in_quote = !in_quote;
            has_token = true;
        } else if (!in_quote && (c == ' ' || c == '\t')) {
            if (has_token) {
                args.push_back(cur);
                cur.clear();
                has_token = false;
            }
        } else {
            cur += c;
            has_token = true;
        }
    }
    if (has_token) args.push_back(cur);
    // Drop field codes and empty tokens; the first token is the program.
    std::vector<std::string> argv;
    for (const std::string& a : args) {
        if (a.empty() || a[0] == '%') continue;
        argv.push_back(a);
    }
    if (argv.empty()) {
        error = "desktop entry has no runnable Exec";
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        error = "fork failed";
        return false;
    }
    if (pid == 0) {
        // Detach from the controlling terminal so the app survives the agent;
        // keep DISPLAY/WAYLAND_DISPLAY and the rest of the environment.
        setsid();
        const pid_t grandchild = fork();
        if (grandchild != 0) _exit(0);
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        std::vector<char*> cargv;
        for (std::string& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    // Reap the intermediate child so it does not stay a zombie.
    int status = 0;
    (void)waitpid(pid, &status, 0);
    pid_out = pid;
    return true;
}

// Raises/activates the top-level window for an X11 window id (same logic as
// the ui_action pointer fallback).
void activate_window_by_id(const std::string& window_id) {
    if (window_id.empty()) return;
    XTestApi& api = xtest_api();
    if (!api.load()) return;
    const char* display_env = getenv("DISPLAY");
    if (display_env == nullptr) return;
    void* display = api.open_display(display_env);
    if (display == nullptr) return;
    // Activation is best-effort: a Qt app's override-redirect window rejects
    // XSetInputFocus with BadMatch, so silence Xlib's terminating handler for
    // the duration of these requests.
    void* previous_handler = push_ignore_x_errors(api);
    const unsigned long wid = std::strtoul(window_id.c_str(), nullptr, 0);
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
    if (api.send_event != nullptr && api.intern_atom != nullptr) {
        unsigned long root = 0, parent = 0;
        unsigned long* children = nullptr;
        unsigned int count = 0;
        const bool got = api.query_tree(display, wid, &root, &parent, &children, &count);
        if (got && children != nullptr && api.free_mem != nullptr) api.free_mem(children);
        const unsigned long atom =
            api.intern_atom(display, "_NET_ACTIVE_WINDOW", 0);
        if (got && atom != 0 && root != 0) {
            XClientMessageEventLayout ev{};
            ev.type = 33;
            ev.display = display;
            ev.window = wid;
            ev.message_type = atom;
            ev.format = 32;
            ev.data[0] = 1;
            ev.data[1] = 0;
            const long mask = (1L << 20) | (1L << 19);
            (void)api.send_event(display, root, 0, mask, &ev);
        }
    }
    if (api.set_focus != nullptr) api.set_focus(display, wid, 2, 0);
    if (api.flush != nullptr) api.flush(display);
    pop_x_errors(api, previous_handler);
    usleep(60000);
}

// Finds an already-open window for a desktop entry: by StartupWMClass (when
// set), the desktop id, or the entry name. Skips mutter frame wrappers and
// only accepts a viewable window (Qt/CEF apps often keep full-screen unmapped
// helper windows whose title or WM_CLASS would otherwise match first).
bool find_window_for_entry(const DesktopEntry& entry, WindowInfo& out) {
    std::vector<std::string> probes;
    if (!entry.wm_class.empty()) probes.push_back(entry.wm_class);
    // Desktop id is often the WM_CLASS (com.alibabainc.dingtalk).
    probes.push_back(entry.id);
    // Executable basename (e.g. code, google-chrome).
    if (!entry.exec.empty()) {
        std::string exe = entry.exec;
        const std::size_t sp = exe.find(' ');
        if (sp != std::string::npos) exe = exe.substr(0, sp);
        const std::size_t slash = exe.rfind('/');
        if (slash != std::string::npos) exe = exe.substr(slash + 1);
        if (!exe.empty()) probes.push_back(exe);
    }
    if (!entry.name.empty()) probes.push_back(entry.name);
    for (const std::string& probe : probes) {
        WindowInfo candidate;
        if (find_window(probe, candidate) && candidate.viewable) {
            out = candidate;
            return true;
        }
        // The first match for a probe may be an unmapped helper; try the
        // other probes, and if none works keep the first viewable match found
        // by scanning all probes again with the viewable filter.
    }
    // Fallback: scan every viewable top-level window for any probe.
    if (getenv("DISPLAY") == nullptr) return false;
    const std::string tree = capture("xwininfo -root -tree", 3, 256 * 1024);
    if (tree.empty()) return false;
    std::istringstream lines(tree);
    std::string line;
    while (std::getline(lines, line)) {
        const std::size_t id_pos = line.find("0x");
        if (id_pos == std::string::npos || id_pos > 8) continue;
        const std::size_t id_end = line.find(' ', id_pos);
        if (id_end == std::string::npos) continue;
        const std::string id = line.substr(id_pos, id_end - id_pos);
        const std::size_t quote1 = line.find('"', id_end);
        const std::size_t quote2 = quote1 == std::string::npos
                                       ? std::string::npos
                                       : line.find('"', quote1 + 1);
        std::string title;
        if (quote1 != std::string::npos && quote2 != std::string::npos) {
            title = line.substr(quote1 + 1, quote2 - quote1 - 1);
        }
        const std::size_t paren = line.find('(', quote2 == std::string::npos ? 0 : quote2);
        std::string classes;
        if (paren != std::string::npos) {
            const std::size_t p2 = line.find(')', paren);
            classes = lower_str(line.substr(paren, p2 == std::string::npos
                                                       ? std::string::npos
                                                       : p2 - paren));
        }
        if (classes.find("mutter-x11-frames") != std::string::npos) continue;
        bool matches = false;
        const std::string title_l = lower_str(title);
        for (const std::string& probe : probes) {
            const std::string p = lower_str(probe);
            if (!p.empty() &&
                ((!title_l.empty() && title_l.find(p) != std::string::npos) ||
                 classes.find(p) != std::string::npos)) {
                matches = true;
                break;
            }
        }
        if (!matches) continue;
        const std::string info = capture("xwininfo -id " + shell_quote(id), 3, 16 * 1024);
        bool viewable = false;
        int x = 0, y = 0, w = 0, h = 0;
        std::istringstream is(info);
        std::string row;
        while (std::getline(is, row)) {
            int a = 0, b = 0;
            if (row.find("Map State:") != std::string::npos) {
                viewable = row.find("IsViewable") != std::string::npos;
            } else if (row.find("Absolute upper-left X:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &a) == 1) {
                x = a;
            } else if (row.find("Absolute upper-left Y:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &b) == 1) {
                y = b;
            } else if (row.find("Width:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &a) == 1) {
                w = a;
            } else if (row.find("Height:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &b) == 1) {
                h = b;
            }
        }
        if (!viewable || w <= 0 || h <= 0 || w * h < 100 * 100) continue;
        out = WindowInfo{};
        out.id = id;
        out.title = title;
        out.wm_class = classes;
        out.x = x;
        out.y = y;
        out.width = w;
        out.height = h;
        out.viewable = true;
        return true;
    }
    return false;
}

}  // namespace

std::string LinuxOs::list_apps(const std::string& query) const {
    const std::string home =
        home_.empty() ? (getenv("HOME") != nullptr ? getenv("HOME") : "") : home_;
    const std::vector<DesktopEntry> entries = load_desktop_entries(home);
    const std::string needle = lower_str(trim(query));
    std::string out;
    std::size_t count = 0;
    for (const DesktopEntry& e : entries) {
        if (e.no_display) continue;
        if (!needle.empty() && match_desktop_entry(e, needle) == 0) continue;
        if (count >= 30) {
            out += "\n... (more apps)";
            break;
        }
        out += (out.empty() ? "" : "\n") + e.name + " [" + e.id + "] (" + e.exec + ")";
        ++count;
    }
    return out;
}

std::string LinuxOs::launch_app(const std::string& query) const {
    const std::string q = trim(query);
    if (q.empty()) return "usage: launch_app <app name>";
    const std::string home =
        home_.empty() ? (getenv("HOME") != nullptr ? getenv("HOME") : "") : home_;
    const std::vector<DesktopEntry> entries = load_desktop_entries(home);
    DesktopEntry entry;
    if (!find_desktop_entry(entries, q, entry)) {
        return "no installed app matches '" + q + "' (try `os_lookup apps` to list them)";
    }
    // Already running: focus the existing window instead of starting a
    // second instance (the usual expectation when an assistant is asked to
    // "open" an app that is already open).
    WindowInfo window;
    if (find_window_for_entry(entry, window)) {
        activate_window_by_id(window.id);
        return "focused " + entry.name + " (window " + window.title + " " + window.id + ")";
    }
    // Launch through gio (honours Terminal=true, field codes, working
    // directory, DBus activation); fall back to the Exec line detached.
    // gio's stdout/stderr go to a file, not to our pipe: the launched app
    // inherits those fds and would otherwise keep the pipe open, blocking
    // capture() until the app exits.
    if (have("gio")) {
        const std::string log = "/tmp/wanyi_gio_" + std::to_string(getpid()) + ".log";
        const std::string cmd = "timeout 8 gio launch " + shell_quote(entry.path) + " >" +
                                shell_quote(log) + " 2>&1";
        (void)capture(cmd, 10, 4096);
        const std::string output = read_file(log);
        std::remove(log.c_str());
        if (output.empty()) {
            // gio returns silently on success; give it a moment to map a
            // window so the caller can immediately screenshot/inspect.
            usleep(400000);
            WindowInfo now;
            const bool opened = find_window_for_entry(entry, now);
            return "launched " + entry.name + " (" + entry.id + ")" +
                   (opened ? " window " + now.title : "");
        }
        // Non-empty output is gio's error report; fall through to Exec.
    }
    pid_t pid = 0;
    std::string error;
    if (!spawn_detached(entry.exec, pid, error)) {
        return "cannot launch " + entry.name + ": " + error;
    }
    usleep(300000);
    WindowInfo now;
    const bool opened = find_window_for_entry(entry, now);
    char pid_text[32];
    std::snprintf(pid_text, sizeof(pid_text), "%ld", static_cast<long>(pid));
    return std::string("launched ") + entry.name + " (" + entry.id + ", pid " + pid_text + ")" +
           (opened ? " window " + now.title : "");
}

// --- Window management (EWMH / ICCCM) ---------------------------------------
//
// close / minimize / maximize / restore / fullscreen / move / resize / focus
// for a top-level application window, picked by the same matching as
// screenshot/window capture. Uses EWMH client messages to the root window so
// the window manager performs the action (keeps its bookkeeping and frame);
// falls back to Xlib window operations where a WM has no EWMH support.

namespace {

// Sends one EWMH client message to the root window (SubstructureRedirect |
// SubstructureNotify). Returns false when Xlib or the display is unavailable.
bool send_root_message(XTestApi& api, void* display, unsigned long wid, const char* type,
                       const long* data, std::size_t count) {
    if (api.send_event == nullptr || api.intern_atom == nullptr || api.query_tree == nullptr) {
        return false;
    }
    unsigned long root = 0, parent = 0;
    unsigned long* children = nullptr;
    unsigned int child_count = 0;
    const bool got = api.query_tree(display, wid, &root, &parent, &children, &child_count);
    if (got && children != nullptr && api.free_mem != nullptr) api.free_mem(children);
    if (!got || root == 0) return false;
    const unsigned long atom = api.intern_atom(display, type, 0);
    if (atom == 0) return false;
    XClientMessageEventLayout ev{};
    ev.type = 33;  // ClientMessage
    ev.display = display;
    ev.window = wid;
    ev.message_type = atom;
    ev.format = 32;
    for (std::size_t i = 0; i < count && i < 5; ++i) ev.data[i] = data[i];
    const long mask = (1L << 20) | (1L << 19);  // SubstructureRedirect | Notify
    (void)api.send_event(display, root, 0, mask, &ev);
    if (api.flush != nullptr) api.flush(display);
    return true;
}

// Sends a client message directly to a window (ICCCM, e.g. WM_PROTOCOLS /
// WM_DELETE_WINDOW) rather than through the root window.
bool send_window_message(XTestApi& api, void* display, unsigned long wid, const char* type,
                         const long* data, std::size_t count) {
    if (api.send_event == nullptr || api.intern_atom == nullptr) return false;
    const unsigned long atom = api.intern_atom(display, type, 0);
    if (atom == 0) return false;
    XClientMessageEventLayout ev{};
    ev.type = 33;
    ev.display = display;
    ev.window = wid;
    ev.message_type = atom;
    ev.format = 32;
    for (std::size_t i = 0; i < count && i < 5; ++i) ev.data[i] = data[i];
    (void)api.send_event(display, wid, 0, 0, &ev);
    if (api.flush != nullptr) api.flush(display);
    return true;
}

// Adds/removes the two maximize atoms and/or fullscreen on a window.
bool set_state_atoms(XTestApi& api, void* display, unsigned long wid, bool add,
                     const char* first, const char* second) {
    const long action = add ? 1 : 0;  // _NET_WM_STATE_ADD / REMOVE
    const long p1 = first != nullptr && *first != '\0'
                        ? static_cast<long>(api.intern_atom(display, first, 0))
                        : 0;
    const long p2 = second != nullptr && *second != '\0'
                        ? static_cast<long>(api.intern_atom(display, second, 0))
                        : 0;
    const long data[5] = {action, p1, p2, 1 /* source: application */, 0};
    return send_root_message(api, display, wid, "_NET_WM_STATE", data, 5);
}

// Reads _NET_WM_STATE of a window as a comma-separated state list.
std::string window_state_list(const std::string& id) {
    const std::string out = capture("xprop -id " + shell_quote(id) + " _NET_WM_STATE", 2, 4096);
    const std::size_t eq = out.find('=');
    if (eq == std::string::npos) return {};
    return trim(out.substr(eq + 1));
}

// --- Monitors and multi-screen geometry ------------------------------------
//
// One X screen can span several monitors (Xinerama/RandR); `xrandr --query`
// lists the connected outputs with their absolute screen rectangles (the
// virtual desktop is their bounding box, e.g. 2560x2640 for a 2560x1440 above
// a 1920x1200 in the current layout). The window manager places windows in
// that same screen coordinate space, so a window "move" can target a monitor
// by name or index (and a zone inside it: left/right/top/bottom/center/max).

// Parses connected monitors from `xrandr --query`:
//   eDP-1 connected primary 1920x1200+0+1440 (normal ...) 345mm x 215mm
//   HDMI-1 connected 2560x1440+0+0 (normal ...) 597mm x 336mm
// Falls back to the root window size when xrandr is unavailable.
std::vector<MonitorInfo> monitor_list() {
    std::vector<MonitorInfo> monitors;
    const std::string query = capture("xrandr --query 2>/dev/null", 3, 32 * 1024);
    if (!query.empty()) {
        std::istringstream lines(query);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find(" connected") == std::string::npos) continue;
            std::istringstream is(line);
            MonitorInfo m;
            if (!(is >> m.name)) continue;
            // "connected" or "connected primary", then WxH+X+Y.
            std::string word;
            while (is >> word) {
                if (word.find('x') != std::string::npos &&
                    word.find('+') != std::string::npos) {
                    int w = 0, h = 0, x = 0, y = 0;
                    if (std::sscanf(word.c_str(), "%dx%d+%d+%d", &w, &h, &x, &y) == 4 &&
                        w > 0 && h > 0) {
                        m.width = w;
                        m.height = h;
                        m.x = x;
                        m.y = y;
                        monitors.push_back(m);
                    }
                    break;
                }
                if (word == "primary") {
                    // "primary" appears before the geometry token.
                    // Mark after the geometry is parsed: fix up on push below.
                }
            }
        }
        // Primary is the output flagged "primary" (between name and geometry).
        std::istringstream lines2(query);
        while (std::getline(lines2, line)) {
            if (line.find(" connected primary") == std::string::npos) continue;
            std::istringstream is(line);
            std::string name;
            if (!(is >> name)) continue;
            for (MonitorInfo& m : monitors) {
                if (m.name == name) m.primary = true;
            }
        }
    }
    if (monitors.empty()) {
        const std::string dims = capture("xdpyinfo 2>/dev/null | grep dimensions", 2, 1024);
        int w = 0, h = 0;
        const std::size_t at = dims.find("dimensions:");
        if (at != std::string::npos &&
            std::sscanf(dims.c_str() + at + 11, " %d x %d", &w, &h) == 2 && w > 0 && h > 0) {
            MonitorInfo m;
            m.name = "screen0";
            m.width = w;
            m.height = h;
            m.primary = true;
            monitors.push_back(m);
        }
    }
    return monitors;
}

// Finds a monitor by name (exact, case-insensitive), 1-based index ("1") or
// "primary" / "main" / empty for the primary (or first) monitor.
bool find_monitor(const std::vector<MonitorInfo>& monitors, const std::string& which,
                  MonitorInfo& out) {
    if (monitors.empty()) return false;
    const std::string key = lower_str(trim(which));
    if (key.empty() || key == "primary" || key == "main" || key == "0") {
        for (const MonitorInfo& m : monitors) {
            if (m.primary) {
                out = m;
                return true;
            }
        }
        out = monitors[0];
        return true;
    }
    for (const MonitorInfo& m : monitors) {
        if (lower_str(m.name) == key) {
            out = m;
            return true;
        }
    }
    char* end = nullptr;
    const long index = std::strtol(key.c_str(), &end, 10);
    if (end != key.c_str() && *end == '\0' && index >= 1 &&
        static_cast<std::size_t>(index) <= monitors.size()) {
        out = monitors[static_cast<std::size_t>(index - 1)];
        return true;
    }
    // Allow the output prefix without the connector number ("HDMI" -> HDMI-1).
    for (const MonitorInfo& m : monitors) {
        if (lower_str(m.name).find(key) != std::string::npos) {
            out = m;
            return true;
        }
    }
    return false;
}

std::string format_monitors(const std::vector<MonitorInfo>& monitors, const WindowInfo* win) {
    if (monitors.empty()) return "(no monitors detected)";
    std::string out;
    for (const MonitorInfo& m : monitors) {
        if (!out.empty()) out += "\n";
        out += m.name + " " + std::to_string(m.width) + "x" + std::to_string(m.height) + "+" +
               std::to_string(m.x) + "+" + std::to_string(m.y);
        if (m.primary) out += " (primary)";
        if (win != nullptr) {
            // Which monitor the window's center currently lies in.
            const int cx = win->x + win->width / 2;
            const int cy = win->y + win->height / 2;
            if (cx >= m.x && cx < m.x + m.width && cy >= m.y && cy < m.y + m.height) {
                out += " <- window";
            }
        }
    }
    return out;
}

// Computes the target rectangle for placing a window on a monitor with a zone:
//   max / full     whole monitor    left / half-l   left half
//   right / half-r right half       top               top half
//   bottom         bottom half      center            same size, centered
//   (empty)        keep size, centered on the monitor
struct PlaceRect {
    int x = 0, y = 0, width = 0, height = 0;
    bool resize = false;  // false: keep the window's current width/height
};

PlaceRect place_on_monitor(const MonitorInfo& m, const std::string& zone, int win_w, int win_h) {
    const std::string z = lower_str(trim(zone));
    PlaceRect r;
    r.width = win_w;
    r.height = win_h;
    if (z == "max" || z == "full" || z == "maximize") {
        r.x = m.x;
        r.y = m.y;
        r.width = m.width;
        r.height = m.height;
        r.resize = true;
    } else if (z == "left" || z == "half-l" || z == "left-half") {
        r.x = m.x;
        r.y = m.y;
        r.width = m.width / 2;
        r.height = m.height;
        r.resize = true;
    } else if (z == "right" || z == "half-r" || z == "right-half") {
        r.x = m.x + m.width / 2;
        r.y = m.y;
        r.width = m.width - m.width / 2;
        r.height = m.height;
        r.resize = true;
    } else if (z == "top" || z == "top-half") {
        r.x = m.x;
        r.y = m.y;
        r.width = m.width;
        r.height = m.height / 2;
        r.resize = true;
    } else if (z == "bottom" || z == "bottom-half") {
        r.x = m.x;
        r.y = m.y + m.height / 2;
        r.width = m.width;
        r.height = m.height - m.height / 2;
        r.resize = true;
    } else if (z == "top-left") {
        r.x = m.x;
        r.y = m.y;
        r.width = m.width / 2;
        r.height = m.height / 2;
        r.resize = true;
    } else if (z == "top-right") {
        r.x = m.x + m.width / 2;
        r.y = m.y;
        r.width = m.width - m.width / 2;
        r.height = m.height / 2;
        r.resize = true;
    } else if (z == "bottom-left") {
        r.x = m.x;
        r.y = m.y + m.height / 2;
        r.width = m.width / 2;
        r.height = m.height - m.height / 2;
        r.resize = true;
    } else if (z == "bottom-right") {
        r.x = m.x + m.width / 2;
        r.y = m.y + m.height / 2;
        r.width = m.width - m.width / 2;
        r.height = m.height - m.height / 2;
        r.resize = true;
    } else {
        // center (default): keep the window size, centered within the monitor.
        r.x = m.x + (m.width - win_w) / 2;
        r.y = m.y + (m.height - win_h) / 2;
        if (r.x < m.x) r.x = m.x;
        if (r.y < m.y) r.y = m.y;
    }
    return r;
}

// Sends one _NET_MOVERESIZE_WINDOW request with StaticGravity (source 2).
//   move:   x|y only (width/height untouched)
//   resize: w|h only (position untouched)
//   both:   x|y|w|h (used when placing a window on a monitor zone)
bool move_window_to(XTestApi& api, void* display, unsigned long wid, int x, int y) {
    const long flags = (2L << 12) | 0x0300L | 10;  // source=2, x|y, StaticGravity
    const long data[5] = {flags, x, y, 0, 0};
    return send_root_message(api, display, wid, "_NET_MOVERESIZE_WINDOW", data, 5);
}

bool resize_window_to(XTestApi& api, void* display, unsigned long wid, int w, int h) {
    const long flags = (2L << 12) | 0x0c00L | 10;  // source=2, w|h, StaticGravity
    const long data[5] = {flags, 0, 0, w, h};
    return send_root_message(api, display, wid, "_NET_MOVERESIZE_WINDOW", data, 5);
}

bool move_resize_window(XTestApi& api, void* display, unsigned long wid, int x, int y, int w,
                        int h) {
    const long flags = (2L << 12) | 0x0f00L | 10;  // source=2, x|y|w|h, StaticGravity
    const long data[5] = {flags, x, y, w, h};
    return send_root_message(api, display, wid, "_NET_MOVERESIZE_WINDOW", data, 5);
}

// Background window move/resize: asks the EWMH window manager via
// _NET_MOVERESIZE_WINDOW (no pointer, focus or stacking change). On a bare X
// server without a window manager nobody answers the message, so after a
// short wait we compare the geometry and fall back to XMoveWindow /
// XResizeWindow directly on the client window.
bool resolve_window(const std::string& target, WindowInfo& win, std::string& error);

void move_window_geometry(XTestApi& api, void* display, const WindowInfo& before, int x, int y) {
    const unsigned long wid = std::strtoul(before.id.c_str(), nullptr, 0);
    (void)move_window_to(api, display, wid, x, y);
    if (api.flush != nullptr) api.flush(display);
    usleep(120000);
    WindowInfo after;
    std::string err;
    if (resolve_window(before.id, after, err) && after.x == x && after.y == y) return;
    if (api.move_window != nullptr) {
        api.move_window(display, wid, x, y);
        if (api.flush != nullptr) api.flush(display);
        usleep(60000);
    }
}

void resize_window_geometry(XTestApi& api, void* display, const WindowInfo& before, int x, int y,
                            int w, int h) {
    const unsigned long wid = std::strtoul(before.id.c_str(), nullptr, 0);
    const bool moved = x != before.x || y != before.y;
    if (moved) {
        (void)move_resize_window(api, display, wid, x, y, w, h);
    } else {
        (void)resize_window_to(api, display, wid, w, h);
    }
    if (api.flush != nullptr) api.flush(display);
    usleep(120000);
    WindowInfo after;
    std::string err;
    if (resolve_window(before.id, after, err) && after.width == w && after.height == h &&
        after.x == x && after.y == y) {
        return;
    }
    if (api.move_window != nullptr && (after.x != x || after.y != y)) {
        api.move_window(display, wid, x, y);
    }
    if (api.resize_window != nullptr) {
        api.resize_window(display, wid, static_cast<unsigned int>(w),
                          static_cast<unsigned int>(h));
    }
    if (api.flush != nullptr) api.flush(display);
    usleep(60000);
}

// True when the window still exists on the X server.
bool window_still_exists(const std::string& id) {
    return !capture("xwininfo -id " + shell_quote(id), 2, 4096).empty();
}

// Resolves the target window and returns false with an error message when it
// cannot be found.
bool resolve_window(const std::string& target, WindowInfo& win, std::string& error) {
    if (!find_window(target, win)) {
        error = "no window matching '" + target + "'";
        return false;
    }
    return true;
}

// Window geometry as reported by xwininfo (client area, screen pixels).
std::string format_window(const WindowInfo& win) {
    return "'" + win.title + "' (" + win.id + ") " + std::to_string(win.width) + "x" +
           std::to_string(win.height) + " at " + std::to_string(win.x) + "," +
           std::to_string(win.y);
}

// Lists top-level application windows: title, id, geometry, WM_CLASS, state
// flags (maximized/minimized/fullscreen) and pid. Uses the EWMH client list
// when present (only mapped managed windows), else the root tree.
std::string list_window_control() {
    if (getenv("DISPLAY") == nullptr) return "no DISPLAY for window control";
    std::vector<std::string> ids;
    const std::string clients = capture("xprop -root _NET_CLIENT_LIST", 2, 32 * 1024);
    const std::size_t list_at = clients.find("window id #");
    if (list_at != std::string::npos) {
        std::istringstream is(clients.substr(list_at + 11));
        std::string id;
        while (is >> id) {
            if (!id.empty() && id.back() == ',') id.pop_back();
            if (id.rfind("0x", 0) == 0) ids.push_back(id);
        }
    }
    if (ids.empty()) {
        const std::string tree = capture("xwininfo -root -tree", 3, 256 * 1024);
        std::istringstream lines(tree);
        std::string line;
        while (std::getline(lines, line)) {
            // Top-level windows are indented 5 spaces under "N children:".
            if (line.rfind("     0x", 0) != 0) continue;
            const std::size_t end = line.find(' ', 6);
            if (end != std::string::npos) ids.push_back(line.substr(5, end - 5));
        }
    }
    std::string out;
    std::size_t count = 0;
    for (const std::string& id : ids) {
        if (count >= 48) {
            out += "\n... (more windows)";
            break;
        }
        const std::string info = capture("xwininfo -id " + shell_quote(id), 2, 16 * 1024);
        if (info.empty()) continue;
        std::string title;
        int x = 0, y = 0, w = 0, h = 0;
        bool viewable = false;
        std::istringstream is(info);
        std::string row;
        while (std::getline(is, row)) {
            int v = 0;
            if (row.find("xwininfo: Window id:") != std::string::npos) {
                const std::size_t q1 = row.find('"');
                const std::size_t q2 = q1 == std::string::npos ? std::string::npos
                                                               : row.find('"', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos) {
                    title = row.substr(q1 + 1, q2 - q1 - 1);
                }
            } else if (row.find("Map State:") != std::string::npos) {
                viewable = row.find("IsViewable") != std::string::npos;
            } else if (row.find("Absolute upper-left X:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &v) == 1) {
                x = v;
            } else if (row.find("Absolute upper-left Y:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &v) == 1) {
                y = v;
            } else if (row.find("Width:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &v) == 1) {
                w = v;
            } else if (row.find("Height:") != std::string::npos &&
                       std::sscanf(row.c_str() + row.find(':') + 1, "%d", &v) == 1) {
                h = v;
            }
        }
        if (w <= 0 || h <= 0 || w * h < 100 * 100) continue;
        if (title.empty() && !viewable) continue;
        const std::string props = capture("xprop -id " + shell_quote(id) +
                                              " WM_CLASS _NET_WM_STATE",
                                          2, 4096);
        std::string cls;
        const std::size_t cq1 = props.find('"');
        if (cq1 != std::string::npos) {
            const std::size_t cq2 = props.find('"', cq1 + 1);
            if (cq2 != std::string::npos) cls = props.substr(cq1 + 1, cq2 - cq1 - 1);
        }
        const std::string state = window_state_list(id);
        std::string flags;
        if (!viewable || state.find("_NET_WM_STATE_HIDDEN") != std::string::npos) flags += "[min]";
        if (state.find("_NET_WM_STATE_MAXIMIZED") != std::string::npos) flags += "[max]";
        if (state.find("_NET_WM_STATE_FULLSCREEN") != std::string::npos) flags += "[full]";
        if (state.find("_NET_WM_STATE_FOCUSED") != std::string::npos) flags += "[focus]";
        if (!out.empty()) out += "\n";
        out += (title.empty() ? std::string("(no title)") : title) + " (" + id + ") " +
               std::to_string(w) + "x" + std::to_string(h) + " at " + std::to_string(x) + "," +
               std::to_string(y);
        if (!cls.empty()) out += " class=" + cls;
        if (!flags.empty()) out += " " + flags;
        ++count;
    }
    return out.empty() ? "(no application windows)" : out;
}

}  // namespace

std::string LinuxOs::window_control(const std::string& command) const {
    const std::string cmd = trim(command);
    if (cmd.empty()) {
        return "usage: window_control list | monitors [window] | close|minimize|maximize|restore|"
               "fullscreen|unfullscreen|focus|raise <window> | move <window> <x> <y> | "
               "move <window> <monitor> [center|left|right|top|bottom|top-left|top-right|"
               "bottom-left|bottom-right|max] | resize <window> <width> <height> | "
               "drag <window> <dx> <dy> | resize-drag <window> <edge> <dx> <dy>";
    }
    // Tokenize: the first word is the action; the rest is target (which may
    // contain spaces) plus arguments.
    const std::size_t sp = cmd.find(' ');
    const std::string action = sp == std::string::npos ? cmd : cmd.substr(0, sp);
    const std::string rest = sp == std::string::npos ? std::string() : trim(cmd.substr(sp + 1));

    if (action == "list") return list_window_control();
    if (action == "monitors") {
        const std::vector<MonitorInfo> monitors = monitor_list();
        const std::string t = trim(rest);
        if (t.empty()) return format_monitors(monitors, nullptr);
        WindowInfo win;
        std::string err;
        if (!resolve_window(t, win, err)) return err;
        return format_monitors(monitors, &win);
    }
    static constexpr const char* kActions[] = {"close", "minimize", "maximize", "restore",
                                               "fullscreen", "unfullscreen", "focus", "raise",
                                               "move", "resize", "drag", "resize-drag"};
    bool known = false;
    for (const char* a : kActions) {
        if (action == a) {
            known = true;
            break;
        }
    }
    if (!known) {
        return "unknown window_control action '" + action +
               "' (list, monitors, close, minimize, maximize, restore, fullscreen, unfullscreen, "
               "move, resize, drag, resize-drag, focus, raise)";
    }

    // Split trailing arguments. Numeric actions (move x y, resize w h, drag
    // dx dy) take the last N integer tokens so window titles with spaces
    // survive. move also accepts a monitor name + optional zone instead.
    std::string target = rest;
    std::vector<int> numbers;
    std::string monitor_name;
    std::string zone;
    bool move_by_monitor = false;
    int need = 0;
    if (action == "move" || action == "resize" || action == "drag" || action == "resize-drag") {
        if (action == "resize-drag") {
            // resize-drag <window> <edge> <dx> <dy>
            std::istringstream is(rest);
            std::vector<std::string> tokens;
            std::string token;
            while (is >> token) tokens.push_back(token);
            if (tokens.size() >= 4) {
                const std::string& edge = tokens[tokens.size() - 3];
                char* e1 = nullptr;
                char* e2 = nullptr;
                const long dx = std::strtol(tokens[tokens.size() - 2].c_str(), &e1, 10);
                const long dy = std::strtol(tokens[tokens.size() - 1].c_str(), &e2, 10);
                if (e1 != tokens[tokens.size() - 2].c_str() && *e1 == '\0' &&
                    e2 != tokens[tokens.size() - 1].c_str() && *e2 == '\0') {
                    zone = edge;
                    numbers = {static_cast<int>(dx), static_cast<int>(dy)};
                    target.clear();
                    for (std::size_t i = 0; i + 3 < tokens.size(); ++i) {
                        if (!target.empty()) target += ' ';
                        target += tokens[i];
                    }
                }
            }
            if (target.empty() || numbers.size() != 2) {
                return "usage: window_control resize-drag <window> "
                       "<left|right|top|bottom|top-left|top-right|bottom-left|bottom-right> "
                       "<dx> <dy>";
            }
            need = 2;
        } else {
            need = 2;
            std::istringstream is(rest);
            std::vector<std::string> tokens;
            std::string token;
            while (is >> token) tokens.push_back(token);
            if (static_cast<int>(tokens.size()) > need) {
                bool all_numbers = true;
                std::vector<int> tail;
                for (int i = 0; i < need; ++i) {
                    const std::string& t = tokens[tokens.size() - 1 - i];
                    char* end = nullptr;
                    const long v = std::strtol(t.c_str(), &end, 10);
                    if (end == t.c_str() || *end != '\0') {
                        all_numbers = false;
                        break;
                    }
                    tail.push_back(static_cast<int>(v));
                }
                if (all_numbers) {
                    numbers.assign(tail.rbegin(), tail.rend());
                    target.clear();
                    for (std::size_t i = 0; i + need < tokens.size(); ++i) {
                        if (!target.empty()) target += ' ';
                        target += tokens[i];
                    }
                }
            }
        }
        if (action == "move" && numbers.size() != 2) {
            // Try the monitor form: move <window> <monitor> [zone].
            std::istringstream is(rest);
            std::vector<std::string> tokens;
            std::string token;
            while (is >> token) tokens.push_back(token);
            static constexpr const char* kZones[] = {
                "center", "left", "right", "top", "bottom", "max", "full", "maximize",
                "half-l", "half-r", "left-half", "right-half", "top-half", "bottom-half",
                "top-left", "top-right", "bottom-left", "bottom-right"};
            const auto is_zone = [](const std::string& s) {
                const std::string l = lower_str(s);
                for (const char* z : kZones) {
                    if (l == z) return true;
                }
                return false;
            };
            const std::vector<MonitorInfo> monitors = monitor_list();
            MonitorInfo picked;
            const auto split_monitor = [&](std::size_t monitor_index, const std::string& z) {
                monitor_name = tokens[monitor_index];
                zone = z;
                target.clear();
                for (std::size_t i = 0; i < monitor_index; ++i) {
                    if (!target.empty()) target += ' ';
                    target += tokens[i];
                }
            };
            if (tokens.size() >= 3 && is_zone(tokens.back()) &&
                find_monitor(monitors, tokens[tokens.size() - 2], picked)) {
                split_monitor(tokens.size() - 2, tokens.back());
            } else if (tokens.size() >= 2 && find_monitor(monitors, tokens.back(), picked)) {
                split_monitor(tokens.size() - 1, "center");
            }
            if (target.empty() || monitor_name.empty()) {
                return "usage: window_control move <window> <x> <y> | "
                       "move <window> <monitor> [center|left|right|top|bottom|max]";
            }
            move_by_monitor = true;
        } else if (numbers.size() != 2 || target.empty()) {
            return "usage: window_control " + action + " <window> " +
                   (action == "resize"   ? "<width> <height>"
                    : action == "drag"   ? "<dx> <dy>"
                                         : "<x> <y>");
        }
    } else if (target.empty()) {
        return "usage: window_control " + action + " <window>";
    }

    WindowInfo win;
    std::string error;
    if (!resolve_window(target, win, error)) return error;
    const unsigned long wid = std::strtoul(win.id.c_str(), nullptr, 0);

    XTestApi& api = xtest_api();
    if (!api.load() || api.open_display == nullptr) return "X11 unavailable for window control";
    const char* display_env = getenv("DISPLAY");
    if (display_env == nullptr) return "no DISPLAY for window control";
    void* display = api.open_display(display_env);
    if (display == nullptr) return "cannot open X display";
    void* previous_handler = push_ignore_x_errors(api);

    std::string result;
    if (action == "close") {
        // Ask the window manager to close (EWMH), then the app directly via
        // WM_DELETE_WINDOW when the window is still there (ICCCM fallback).
        const long data[5] = {0 /* CurrentTime */, 2 /* source: pager/user */, 0, 0, 0};
        send_root_message(api, display, wid, "_NET_CLOSE_WINDOW", data, 5);
        usleep(250000);
        if (window_still_exists(win.id)) {
            const long protocols = static_cast<long>(api.intern_atom != nullptr
                                                         ? api.intern_atom(display, "WM_PROTOCOLS", 0)
                                                         : 0);
            const long del = static_cast<long>(
                api.intern_atom != nullptr ? api.intern_atom(display, "WM_DELETE_WINDOW", 0) : 0);
            if (protocols != 0 && del != 0) {
                const long msg[5] = {del, 0, 0, 0, 0};
                send_window_message(api, display, wid, "WM_PROTOCOLS", msg, 5);
                usleep(150000);
            }
        }
        result = window_still_exists(win.id)
                     ? "close requested for " + format_window(win) + " (still open; the app may ask to save)"
                     : "closed " + format_window(win);
    } else if (action == "minimize") {
        bool ok = false;
        if (api.iconify_window != nullptr && api.default_screen != nullptr) {
            const int screen = api.default_screen(display);
            if (api.iconify_window(display, wid, screen)) {
                api.flush(display);
                ok = true;
            }
        }
        if (!ok) {
            const long hid = static_cast<long>(
                api.intern_atom != nullptr ? api.intern_atom(display, "_NET_WM_STATE_HIDDEN", 0) : 0);
            const long data[5] = {1, hid, 0, 1, 0};
            ok = send_root_message(api, display, wid, "_NET_WM_STATE", data, 5);
        }
        result = ok ? "minimized " + format_window(win) : "cannot minimize " + format_window(win);
    } else if (action == "maximize") {
        const bool ok = set_state_atoms(api, display, wid, true, "_NET_WM_STATE_MAXIMIZED_VERT",
                                        "_NET_WM_STATE_MAXIMIZED_HORZ");
        result = ok ? "maximized " + format_window(win) : "cannot maximize " + format_window(win);
    } else if (action == "restore") {
        // Leave maximized, fullscreen and minimized states; raise/focus so an
        // iconified window comes back.
        (void)set_state_atoms(api, display, wid, false, "_NET_WM_STATE_MAXIMIZED_VERT",
                              "_NET_WM_STATE_MAXIMIZED_HORZ");
        (void)set_state_atoms(api, display, wid, false, "_NET_WM_STATE_FULLSCREEN", nullptr);
        const long activate[5] = {1, 0, 0, 0, 0};
        send_root_message(api, display, wid, "_NET_ACTIVE_WINDOW", activate, 5);
        api.flush(display);
        usleep(120000);
        result = "restored " + format_window(win);
    } else if (action == "fullscreen") {
        const bool ok =
            set_state_atoms(api, display, wid, true, "_NET_WM_STATE_FULLSCREEN", nullptr);
        result = ok ? "fullscreen " + format_window(win)
                    : "cannot fullscreen " + format_window(win);
    } else if (action == "unfullscreen") {
        const bool ok =
            set_state_atoms(api, display, wid, false, "_NET_WM_STATE_FULLSCREEN", nullptr);
        result = ok ? "left fullscreen " + format_window(win)
                    : "cannot leave fullscreen " + format_window(win);
    } else if (action == "focus" || action == "raise") {
        if (api.set_focus != nullptr) api.set_focus(display, wid, 2, 0);
        const long activate[5] = {1, 0, 0, 0, 0};
        send_root_message(api, display, wid, "_NET_ACTIVE_WINDOW", activate, 5);
        api.flush(display);
        usleep(80000);
        result = "focused " + format_window(win);
    } else if (action == "move") {
        int target_x = numbers.size() == 2 ? numbers[0] : 0;
        int target_y = numbers.size() == 2 ? numbers[1] : 0;
        bool resize = false;
        int target_w = 0, target_h = 0;
        if (move_by_monitor) {
            // StaticGravity: x,y are the client window's screen position
            // (matches what list/screenshot report), and the xrandr geometry
            // is in the same screen space.
            const std::vector<MonitorInfo> monitors = monitor_list();
            MonitorInfo monitor;
            if (!find_monitor(monitors, monitor_name, monitor)) {
                pop_x_errors(api, previous_handler);
                return "no monitor matching '" + monitor_name + "' (try `window_control monitors`)";
            }
            const PlaceRect rect = place_on_monitor(monitor, zone, win.width, win.height);
            target_x = rect.x;
            target_y = rect.y;
            resize = rect.resize;
            target_w = rect.width;
            target_h = rect.height;
            // StaticGravity: x,y are the client window's screen position (matches
            // what list/screenshot report), regardless of WM frame decoration.
        }
        const bool ok = resize ? move_resize_window(api, display, wid, target_x, target_y,
                                                    target_w, target_h)
                               : move_window_to(api, display, wid, target_x, target_y);
        if (ok) {
            api.flush(display);
            usleep(100000);
        }
        // Bare X (no EWMH window manager): verify the geometry and fall back
        // to direct Xlib window calls so move/resize still work.
        WindowInfo after;
        std::string err;
        const bool applied = resolve_window(win.id, after, err) &&
                             after.x == target_x && after.y == target_y &&
                             (!resize ||
                              (after.width == target_w && after.height == target_h));
        if (ok && !applied) {
            if (resize) {
                resize_window_geometry(api, display, win, target_x, target_y, target_w,
                                       target_h);
            } else {
                move_window_geometry(api, display, win, target_x, target_y);
            }
        }
        if (!ok) {
            result = "cannot move " + format_window(win);
        } else if (move_by_monitor) {
            result = "moved " + format_window(win) + " to monitor " + monitor_name +
                     (zone.empty() || zone == "center" ? "" : " (" + zone + ")") + " at " +
                     std::to_string(target_x) + "," + std::to_string(target_y) +
                     (resize ? " " + std::to_string(target_w) + "x" + std::to_string(target_h)
                             : "");
        } else {
            result = "moved " + format_window(win) + " to " + std::to_string(target_x) + "," +
                     std::to_string(target_y);
        }
    } else if (action == "resize") {
        if (numbers[0] <= 0 || numbers[1] <= 0) {
            pop_x_errors(api, previous_handler);
            return "resize needs positive width and height";
        }
        const bool ok = resize_window_to(api, display, wid, numbers[0], numbers[1]);
        if (ok) {
            api.flush(display);
            usleep(100000);
        }
        WindowInfo after;
        std::string err;
        const bool applied = resolve_window(win.id, after, err) &&
                             after.width == numbers[0] && after.height == numbers[1];
        if (ok && !applied) {
            resize_window_geometry(api, display, win, win.x, win.y, numbers[0], numbers[1]);
        }
        result = ok ? "resized " + format_window(win) + " to " + std::to_string(numbers[0]) + "x" +
                          std::to_string(numbers[1])
                    : "cannot resize " + format_window(win);
    } else if (action == "drag") {
        // Background title-bar drag equivalent: move the window by (dx, dy)
        // through the window manager's _NET_MOVERESIZE_WINDOW request (no
        // pointer grab, no focus/stacking change); bare X falls back to
        // XMoveWindow.
        const int target_x = win.x + numbers[0];
        const int target_y = win.y + numbers[1];
        move_window_geometry(api, display, win, target_x, target_y);
        WindowInfo after;
        std::string err;
        if (resolve_window(target, after, err)) {
            result = "dragged " + format_window(win) + " by " + std::to_string(numbers[0]) + "," +
                     std::to_string(numbers[1]) + " -> " + format_window(after);
        } else {
            result = "dragged " + format_window(win) + " by " + std::to_string(numbers[0]) + "," +
                     std::to_string(numbers[1]);
        }
    } else if (action == "resize-drag") {
        // Background edge/corner resize equivalent: adjust geometry by
        // (dx, dy) according to which edge is being dragged, without moving
        // the real pointer or focus.
        const std::string edge = lower_str(trim(zone));
        int x = win.x;
        int y = win.y;
        int w = win.width;
        int h = win.height;
        if (edge == "left") { x += numbers[0]; w -= numbers[0]; }
        else if (edge == "right") { w += numbers[0]; }
        else if (edge == "top") { y += numbers[1]; h -= numbers[1]; }
        else if (edge == "bottom") { h += numbers[1]; }
        else if (edge == "top-left") { x += numbers[0]; w -= numbers[0]; y += numbers[1]; h -= numbers[1]; }
        else if (edge == "top-right") { w += numbers[0]; y += numbers[1]; h -= numbers[1]; }
        else if (edge == "bottom-left") { x += numbers[0]; w -= numbers[0]; h += numbers[1]; }
        else if (edge == "bottom-right") { w += numbers[0]; h += numbers[1]; }
        else {
            pop_x_errors(api, previous_handler);
            return "resize-drag edge must be left|right|top|bottom|top-left|top-right|"
                   "bottom-left|bottom-right";
        }
        if (w < 1 || h < 1) {
            pop_x_errors(api, previous_handler);
            return "resize-drag would shrink the window below 1x1";
        }
        resize_window_geometry(api, display, win, x, y, w, h);
        WindowInfo after;
        std::string err;
        if (resolve_window(target, after, err)) {
            result = "resized " + format_window(win) + " (" + edge + " by " +
                     std::to_string(numbers[0]) + "," + std::to_string(numbers[1]) + ") -> " +
                     format_window(after);
        } else {
            result = "resized " + format_window(win) + " (" + edge + " by " +
                     std::to_string(numbers[0]) + "," + std::to_string(numbers[1]) + ")";
        }
    } else {
        result = "unknown window_control action '" + action +
                 "' (list, monitors, close, minimize, maximize, restore, fullscreen, "
                 "unfullscreen, move, resize, drag, resize-drag, focus, raise)";
    }
    api.flush(display);
    pop_x_errors(api, previous_handler);
    return result;
}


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

// Captures a window through XComposite: redirect it to an offscreen pixmap,
// ask it to repaint (synthetic Expose), read the pixmap with XGetImage and
// convert to JPEG. Unlike x11grab this sees the window's own content even when
// another window covers it. Writes a PPM then lets ffmpeg scale/encode.
bool capture_window_composite(const WindowInfo& win, double scale, const std::string& jpg_path,
                              int& out_width, int& out_height) {
    XTestApi& api = xtest_api();
    (void)api.load();
    if (api.open_display == nullptr || api.send_event == nullptr || api.get_image == nullptr ||
        api.free_pixmap == nullptr || api.destroy_image == nullptr || api.flush == nullptr ||
        api.close_display == nullptr || api.sync == nullptr) {
        return false;
    }
    XCompositeApi& comp = xcomposite_api();
    if (!comp.load()) return false;
    void* display = api.open_display(getenv("DISPLAY"));
    if (display == nullptr) return false;
    const unsigned long wid = std::strtoul(win.id.c_str(), nullptr, 0);
    void* previous_handler = push_ignore_x_errors(api);
    comp.redirect_window(display, wid, 0);
    api.sync(display, 0);
    usleep(50000);
    // Ask the app to repaint its whole window (honored even when obscured).
    // XSendEvent expects an XEvent-sized buffer (192 bytes); zero it and
    // fill only the Expose fields.
    unsigned char expose_buffer[192] = {};
    XExposeEventLayout* expose = reinterpret_cast<XExposeEventLayout*>(expose_buffer);
    expose->type = 12;  // Expose
    expose->display = display;
    expose->window = wid;
    expose->x = 0;
    expose->y = 0;
    expose->width = win.width;
    expose->height = win.height;
    expose->count = 0;
    (void)api.send_event(display, wid, 0, 32768 /* ExposureMask */, expose_buffer);
    api.flush(display);

    const int raw_w = win.width;
    const int raw_h = win.height;
    bool ok = false;
    std::vector<unsigned char> rgb;
    // Give the app a moment to paint; retry the pixmap fetch until it has
    // non-black content (or we run out of attempts).
    for (int attempt = 0; attempt < 12 && !ok; ++attempt) {
        usleep(attempt == 0 ? 120000 : 80000);
        const unsigned long pixmap = comp.name_window_pixmap(display, wid);
        if (pixmap == 0) continue;
        const unsigned long all_planes = ~0UL;
        void* image = api.get_image(display, pixmap, 0, 0,
                                    static_cast<unsigned int>(raw_w),
                                    static_cast<unsigned int>(raw_h), all_planes, 2 /* ZPixmap */);
        if (image == nullptr) {
            (void)api.free_pixmap(display, pixmap);
            continue;
        }
        const XImageLayout* im = reinterpret_cast<const XImageLayout*>(image);
        const unsigned char* data = reinterpret_cast<const unsigned char*>(im->data);
        const int bpp = im->bits_per_pixel / 8;
        bool nonblack = false;
        if (data != nullptr && bpp >= 3 && im->bytes_per_line > 0) {
            const unsigned long rmask = im->red_mask;
            const unsigned long gmask = im->green_mask;
            const unsigned long bmask = im->blue_mask;
            // A named window pixmap has no visual of its own, so XGetImage
            // reports zero channel masks; X11 TrueColor visuals on Linux use
            // 32-bit BGRX (blue in the low byte). Fall back to that layout.
            const bool default_bgrx = (rmask | gmask | bmask) == 0 && bpp == 4;
            const unsigned long use_rmask = default_bgrx ? 0x00ff0000UL : rmask;
            const unsigned long use_gmask = default_bgrx ? 0x0000ff00UL : gmask;
            const unsigned long use_bmask = default_bgrx ? 0x000000ffUL : bmask;
            auto shift_of = [](unsigned long mask) {
                int shift = 0;
                while (mask != 0 && (mask & 1UL) == 0) {
                    mask >>= 1;
                    ++shift;
                }
                return shift;
            };
            const int rshift = shift_of(use_rmask), gshift = shift_of(use_gmask),
                      bshift = shift_of(use_bmask);
            rgb.resize(static_cast<std::size_t>(raw_w) * static_cast<std::size_t>(raw_h) * 3);
            for (int y = 0; y < raw_h; ++y) {
                const unsigned char* row = data + static_cast<std::size_t>(y) * im->bytes_per_line;
                for (int x = 0; x < raw_w; ++x) {
                    unsigned long px = 0;
                    for (int k = 0; k < bpp; ++k) {
                        const unsigned char byte = row[x * bpp + k];
                        if (im->byte_order == 0 /* LSBFirst */) {
                            px |= static_cast<unsigned long>(byte) << (8 * k);
                        } else {
                            px = (px << 8) | byte;
                        }
                    }
                    const unsigned char r = static_cast<unsigned char>((px & use_rmask) >> rshift);
                    const unsigned char g = static_cast<unsigned char>((px & use_gmask) >> gshift);
                    const unsigned char b = static_cast<unsigned char>((px & use_bmask) >> bshift);
                    const std::size_t at = (static_cast<std::size_t>(y) * raw_w + x) * 3;
                    rgb[at] = r;
                    rgb[at + 1] = g;
                    rgb[at + 2] = b;
                    if ((r | g | b) != 0) nonblack = true;
                }
            }
        }
        (void)api.destroy_image(image);
        (void)api.free_pixmap(display, pixmap);
        if (nonblack) ok = true;
    }
    comp.unredirect_window(display, wid, 0);
    api.sync(display, 0);
    api.close_display(display);
    pop_x_errors(api, previous_handler);
    if (!ok || rgb.empty()) return false;
    const std::string ppm_path = jpg_path + ".ppm";
    {
        std::ofstream out(ppm_path, std::ios::binary);
        if (!out) return false;
        out << "P6\n" << raw_w << " " << raw_h << "\n255\n";
        out.write(reinterpret_cast<const char*>(rgb.data()),
                  static_cast<std::streamsize>(rgb.size()));
    }
    int scaled_width = static_cast<int>(raw_w * scale);
    if ((scaled_width & 1) != 0) ++scaled_width;
    const std::string command =
        "timeout 8 ffmpeg -hide_banner -loglevel error -i " + shell_quote(ppm_path) +
        " -vf 'scale=" + std::to_string(scaled_width) + ":-2' -q:v 5 -y " + shell_quote(jpg_path);
    (void)capture(command, 10, 4 * 1024);
    std::remove(ppm_path.c_str());
    const std::string bytes = read_binary(jpg_path);
    if (bytes.empty()) return false;
    int width = 0, height = 0;
    if (!jpeg_size(bytes, width, height)) return false;
    out_width = width;
    out_height = height;
    return true;
}

bool capture_window_screen(const std::string& target, bool native, ScreenShot& out) {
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
    const double scale = native ? 1.0
                                : std::min(1.0, static_cast<double>(kMaxEdge) /
                                                    std::max(1, std::max(win.width, win.height)));
    const std::string path = "/tmp/wanyi_host_win_" + std::to_string(getpid()) + "_" +
                             std::to_string(win_counter()) + ".jpg";
    // Prefer XComposite (unoccluded, unobstructed content); fall back to
    // ffmpeg x11grab when libXcomposite is unavailable or the window does not
    // paint into a redirected pixmap (e.g. GL-only/override-redirect windows).
    int width = 0, height = 0;
    bool captured = capture_window_composite(win, scale, path, width, height);
    if (!captured) {
        int scaled_width = static_cast<int>(win.width * scale);
        if ((scaled_width & 1) != 0) ++scaled_width;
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
        if (!jpeg_size(bytes, width, height)) {
            std::remove(path.c_str());
            out.error = "window capture has no JPEG dimensions";
            return false;
        }
    }
    const std::string bytes = read_binary(path);
    if (bytes.empty()) {
        out.error = "window capture produced no image for '" + win.title + "'";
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
    out.app = win.wm_class;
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
    // Printable ASCII is typed key by key (Shift held for upper-case and
    // shifted punctuation); text outside ASCII goes through the X clipboard
    // (Ctrl+V) when a clipboard writer is available, restoring the previous
    // clipboard afterwards.
    const auto type_text = [&](const std::string& text) {
        return xtest_type_text(
            api, display, text, [this]() { return get_clipboard(); },
            [this](const std::string& value) { return set_clipboard(value); });
    };
    const auto select_all_and_delete = [&]() {
        if (xtest_chord(api, display, "ctrl", "a")) {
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
        if (!(is >> x >> y)) result = "usage: click x y [left|right|middle|double]";
        else {
            is >> button;
            api.motion(display, -1, static_cast<int>(x), static_cast<int>(y), 0);
            api.flush(display);
            usleep(30000);
            // X11 pointer buttons: 1 left, 2 middle, 3 right.
            const std::string kind = lower_str(button);
            const unsigned btn = x11_button_number(kind);
            const int clicks = kind == "double" ? 2 : 1;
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
        // scroll [x y] up|down|left|right [n]: move the pointer to x,y first
        // when given (the wheel event goes wherever the pointer is), then send
        // wheel button presses. left/right use buttons 6/7 where the cursor is.
        std::string first;
        is >> first;
        std::string direction = first;
        if (!first.empty() && is_number(first)) {
            double x = 0, y = 0;
            if (!(is >> y >> direction) || !is_number(first)) {
                result = "usage: scroll [x y] up|down|left|right [n]";
                direction.clear();
            } else {
                x = std::strtod(first.c_str(), nullptr);
                api.motion(display, -1, static_cast<int>(x), static_cast<int>(y), 0);
                api.flush(display);
                usleep(30000);
            }
        } else if (first.empty()) {
            result = "usage: scroll [x y] up|down|left|right [n]";
            direction.clear();
        }
        if (!direction.empty()) {
            int count = 3;
            is >> count;
            count = std::max(1, std::min(count, 20));
            const std::string dir = lower_str(direction);
            const unsigned btn = (dir == "up") ? 4 : (dir == "down") ? 5 : (dir == "left") ? 6
                                 : (dir == "right") ? 7 : 0;
            if (btn == 0) {
                result = "usage: scroll [x y] up|down|left|right [n]";
            } else {
                for (int i = 0; i < count; ++i) {
                    api.button(display, btn, 1, 0);
                    api.button(display, btn, 0, 0);
                    api.flush(display);
                    usleep(20000);
                }
            }
        }
    } else if (action == "type") {
        std::string text;
        std::getline(is, text);
        if (!text.empty() && text[0] == ' ') text.erase(0, 1);
        if (text.empty()) result = "usage: type <text>";
        else {
            (void)xtest_type_text(api, display, text, [this]() { return get_clipboard(); },
                                  [this](const std::string& value) { return set_clipboard(value); });
        }
    } else if (action == "keydown" || action == "keyup") {
        // Press or release a key/combo without the matching other half, for
        // holding Shift/Ctrl during drags or typing in shortcuts.
        std::string name;
        if (!(is >> name)) result = "usage: " + action + " <key>";
        else {
            std::vector<std::string> parts;
            std::istringstream ks(name);
            std::string part;
            while (std::getline(ks, part, '+')) parts.push_back(part);
            const int down = action == "keydown" ? 1 : 0;
            for (const std::string& p : parts) {
                const std::string key_name = keysym_name(p);
                const unsigned long sym = api.string_to_keysym(key_name.c_str());
                const unsigned long code = sym != 0 ? api.keysym_to_keycode(display, sym) : 0;
                if (code != 0) {
                    api.key(display, static_cast<unsigned int>(code), down, 0);
                    api.flush(display);
                }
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
            // A lone printable character uses the layout-aware path so shifted
            // symbols (e.g. "key ?") need no "shift" prefix.
            if (parts.size() == 1 && parts[0].size() == 1 &&
                static_cast<unsigned char>(parts[0][0]) >= 0x21 &&
                static_cast<unsigned char>(parts[0][0]) <= 0x7E) {
                if (!xtest_press_char(api, display,
                                      static_cast<unsigned char>(parts[0][0]))) {
                    result = "unknown key '" + name + "'";
                }
            } else {
                std::vector<unsigned int> codes;
                std::string unknown;
                for (const std::string& p : parts) {
                    const std::string key_name = keysym_name(p);
                    const unsigned long sym = api.string_to_keysym(key_name.c_str());
                    const unsigned long code =
                        sym != 0 ? api.keysym_to_keycode(display, sym) : 0;
                    if (code != 0) codes.push_back(static_cast<unsigned int>(code));
                    else if (unknown.empty()) unknown = p;
                }
                if (!unknown.empty() || codes.empty()) {
                    result = "unknown key '" + name + "'";
                } else {
                    for (unsigned int code : codes) {
                        api.key(display, code, 1, 0);
                        api.flush(display);
                    }
                    for (auto it = codes.rbegin(); it != codes.rend(); ++it) {
                        api.key(display, *it, 0, 0);
                        api.flush(display);
                    }
                }
            }
        }
    } else {
        result = "usage: move x y | click x y [left|right|middle|double] | drag x1 y1 x2 y2 | "
                 "scroll [x y] up|down|left|right [n] | type <text> | key <name> | "
                 "keydown|keyup <key>";
    }
    api.close_display(display);
    return result;
}

std::string LinuxOs::desktop_input_window(const std::string& target,
                                          const std::string& command) const {
    XTestApi& api = xtest_api();
    if (!api.load() || api.open_display == nullptr || api.send_event == nullptr ||
        api.string_to_keysym == nullptr || api.keysym_to_keycode == nullptr) {
        return "background input unavailable (libX11 missing)";
    }
    const char* display_env = getenv("DISPLAY");
    if (display_env == nullptr) return "no DISPLAY for background input";
    WindowInfo win;
    if (!find_window(target, win)) return "no window matching '" + target + "'";
    if (!win.viewable) {
        return "window '" + win.title + "' (" + win.id + ") is not viewable (minimized?)";
    }
    void* display = api.open_display(display_env);
    if (display == nullptr) return "cannot open X display";
    const unsigned long wid = std::strtoul(win.id.c_str(), nullptr, 0);
    const unsigned long root =
        api.default_root_window != nullptr ? api.default_root_window(display) : 0;
    WindowInput in{api};
    in.display = display;
    in.root = root;
    in.win = wid;
    in.win_x = win.x;
    in.win_y = win.y;
    const std::string result =
        window_desktop_action(in, command, [this]() { return get_clipboard(); },
                              [this](const std::string& value) { return set_clipboard(value); });
    api.close_display(display);
    return result;
}

std::string LinuxOs::system_action(const std::string& action) const {
    const std::string a = lower_str(trim(action));
    // Volume: PipeWire (wpctl) or PulseAudio (pactl) first (the default sink
    // is what the desktop shows), amixer as the ALSA fallback.
    const auto volume_get = [&]() -> std::string {
        if (have("wpctl")) {
            const std::string out = capture("wpctl get-volume @DEFAULT_AUDIO_SINK@", 2, 1024);
            if (out.find("Volume:") != std::string::npos) {
                const std::size_t at = out.find("Volume:");
                double level = 0;
                if (std::sscanf(out.c_str() + at + 7, " %lf", &level) == 1) {
                    char text[32];
                    std::snprintf(text, sizeof(text), "%d%%", static_cast<int>(std::lround(level * 100)));
                    return std::string(text) + (out.find("[MUTED]") != std::string::npos ? " (muted)" : "");
                }
            }
        }
        if (have("pactl")) {
            const std::string out = capture("pactl get-sink-volume @DEFAULT_SINK@", 2, 1024);
            const std::size_t pct = out.find('%');
            if (pct != std::string::npos) {
                std::size_t start = pct;
                while (start > 0 && std::isdigit(static_cast<unsigned char>(out[start - 1]))) --start;
                return out.substr(start, pct - start + 1);
            }
        }
        if (have("amixer")) {
            const std::string out = capture("amixer get Master", 2, 4096);
            const std::size_t lb = out.rfind('[');
            if (lb != std::string::npos && out.find("%]") != std::string::npos) {
                const std::size_t close = out.find("%]", lb);
                if (close != std::string::npos) return out.substr(lb + 1, close - lb);
            }
        }
        return {};
    };
    const auto volume_delta = [&](int delta) -> std::string {
        if (have("wpctl")) {
            const std::string sign = delta > 0 ? "+" : "-";
            const std::string out = capture("wpctl set-volume @DEFAULT_AUDIO_SINK@ " +
                                                std::to_string(std::abs(delta)) + "%" + sign,
                                            2, 1024);
            const std::string now = volume_get();
            return now.empty() ? (out.empty() ? std::string("volume set") : out) : now;
        }
        if (have("pactl")) {
            const std::string sign = delta > 0 ? "+" : "-";
            (void)capture("pactl set-sink-volume @DEFAULT_SINK@ " + std::to_string(delta) + "%", 2,
                          1024);
            const std::string now = volume_get();
            return now.empty() ? std::string("volume set") : now;
        }
        if (have("amixer")) {
            const std::string out =
                capture(std::string("amixer set Master ") + std::to_string(std::abs(delta)) + "%" +
                            (delta > 0 ? "+" : "-"),
                        2, 4096);
            const std::string now = volume_get();
            return now.empty() ? out : now;
        }
        return "no volume tool available (wpctl, pactl or amixer)";
    };
    const auto volume_set = [&](int percent) -> std::string {
        percent = std::max(0, std::min(percent, 200));
        if (have("wpctl")) {
            const std::string out = capture("wpctl set-volume @DEFAULT_AUDIO_SINK@ " +
                                                std::to_string(percent) + "%",
                                            2, 1024);
            return out.empty() ? "volume set to " + std::to_string(percent) + "%" : out;
        }
        if (have("pactl")) {
            (void)capture("pactl set-sink-volume @DEFAULT_SINK@ " + std::to_string(percent) + "%",
                          2, 1024);
            return "volume set to " + std::to_string(percent) + "%";
        }
        if (have("amixer")) {
            const std::string out =
                capture("amixer set Master " + std::to_string(percent) + "%", 2, 4096);
            return out.empty() ? "volume set to " + std::to_string(percent) + "%" : out;
        }
        return "no volume tool available (wpctl, pactl or amixer)";
    };
    // Backlight: brightnessctl first; without it read/write the sysfs
    // brightness node directly (writing needs root or udev rules, so a
    // permission error is reported clearly instead of silently ignored).
    const auto backlight_node = [](std::string& base, int& current, int& maximum) -> bool {
        std::error_code ec;
        std::filesystem::path found;
        for (const auto& entry :
             std::filesystem::directory_iterator("/sys/class/backlight", ec)) {
            if (entry.is_directory(ec)) {
                found = entry.path();
                break;
            }
        }
        if (ec || found.empty()) return false;
        std::ifstream cur(found / "brightness");
        std::ifstream max(found / "max_brightness");
        if (!(cur >> current) || !(max >> maximum) || maximum <= 0) return false;
        base = found.string();
        return true;
    };
    const auto brightness_get = [&]() -> std::string {
        if (have("brightnessctl")) {
            const std::string out = capture("brightnessctl -m info", 2, 1024);
            if (!out.empty()) return out;
        }
        std::string base;
        int current = 0, maximum = 0;
        if (backlight_node(base, current, maximum)) {
            return std::to_string(static_cast<int>(std::lround(100.0 * current / maximum))) + "%";
        }
        return {};
    };
    const auto brightness_set = [&](int percent) -> std::string {
        percent = std::max(0, std::min(percent, 100));
        if (have("brightnessctl")) {
            const std::string out = capture("brightnessctl set " + std::to_string(percent) + "%", 2,
                                            1024);
            const std::string now = brightness_get();
            return now.empty() ? (out.empty() ? "brightness set" : out) : now;
        }
        std::string base;
        int current = 0, maximum = 0;
        if (!backlight_node(base, current, maximum)) return "brightnessctl not available and no backlight device";
        const int value = std::max(1, static_cast<int>(std::lround(maximum * percent / 100.0)));
        std::ofstream out(base + "/brightness");
        if (!out) return "cannot write " + base + "/brightness (needs root or a udev rule)";
        out << value;
        if (!out) return "cannot write " + base + "/brightness (needs root or a udev rule)";
        return std::to_string(percent) + "%";
    };
    const auto brightness_delta = [&](int delta) -> std::string {
        if (have("brightnessctl")) {
            const std::string out =
                capture(std::string("brightnessctl set ") + std::to_string(std::abs(delta)) + "%" +
                            (delta > 0 ? "+" : "-"),
                        2, 1024);
            const std::string now = brightness_get();
            return now.empty() ? (out.empty() ? "brightness set" : out) : now;
        }
        std::string base;
        int current = 0, maximum = 0;
        if (!backlight_node(base, current, maximum)) return "brightnessctl not available and no backlight device";
        const int next = std::max(1, std::min(maximum,
            static_cast<int>(std::lround(current + maximum * delta / 100.0))));
        std::ofstream out(base + "/brightness");
        if (!out) return "cannot write " + base + "/brightness (needs root or a udev rule)";
        out << next;
        if (!out) return "cannot write " + base + "/brightness (needs root or a udev rule)";
        return std::to_string(static_cast<int>(std::lround(100.0 * next / maximum))) + "%";
    };
    if (a == "lock") {
        if (have("loginctl")) return capture("loginctl lock-session") + "locked";
        return "loginctl not available";
    }
    if (a == "suspend") {
        if (have("systemctl")) return capture("systemctl suspend");
        return "systemctl not available";
    }
    if (a.rfind("volume", 0) == 0 || a == "mute") {
        if (a == "volume up") return volume_delta(5);
        if (a == "volume down") return volume_delta(-5);
        if (a == "volume mute" || a == "mute") {
            if (have("wpctl")) {
                (void)capture("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle", 2, 1024);
                const std::string now = volume_get();
                return now.empty() ? std::string("muted toggled") : now;
            }
            if (have("pactl")) {
                (void)capture("pactl set-sink-mute @DEFAULT_SINK@ toggle", 2, 1024);
                const std::string now = volume_get();
                return now.empty() ? std::string("muted toggled") : now;
            }
            if (have("amixer")) return capture("amixer set Master toggle", 2, 4096);
            return "no volume tool available (wpctl, pactl or amixer)";
        }
        if (a == "volume get") {
            const std::string now = volume_get();
            return now.empty() ? std::string("volume unavailable") : now;
        }
        if (a.rfind("volume set ", 0) == 0) {
            const std::string value = trim(a.substr(11));
            if (!is_number(value)) return "usage: system_action volume set <0-200>";
            return volume_set(std::atoi(value.c_str()));
        }
        return "usage: system_action volume up|down|mute|get|set N";
    }
    if (a == "brightness up" || a == "brightness down" || a == "brightness get" ||
        a.rfind("brightness set ", 0) == 0) {
        if (a == "brightness up") return brightness_delta(10);
        if (a == "brightness down") return brightness_delta(-10);
        if (a == "brightness get") {
            const std::string now = brightness_get();
            return now.empty() ? std::string("brightness unavailable") : now;
        }
        const std::string value = trim(a.substr(15));
        if (!is_number(value)) return "usage: system_action brightness set <0-100>";
        return brightness_set(std::atoi(value.c_str()));
    }
    return "usage: lock | suspend | volume up|down|mute|get|set N | brightness up|down|get|set N";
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

namespace {

// Path to the bundled ASR helper script (platform/host/asr.py).
std::string asr_script_path() {
    const char* env = getenv("WANYI_ASR_SCRIPT");
    if (env != nullptr && *env != '\0') return env;
#ifdef WANYI_HOST_ASR_SCRIPT_PATH
    if (access(WANYI_HOST_ASR_SCRIPT_PATH, R_OK) == 0) return WANYI_HOST_ASR_SCRIPT_PATH;
#endif
    const char* source = getenv("WANYI_SOURCE_DIR");
    if (source != nullptr && *source != '\0') {
        const std::string candidate = std::string(source) + "/platform/host/asr.py";
        if (access(candidate.c_str(), R_OK) == 0) return candidate;
    }
    return "platform/host/asr.py";
}

std::string asr_python() {
    const char* py_env = getenv("WANYI_ASR_PYTHON");
    return py_env != nullptr && *py_env != '\0' ? std::string(py_env) : std::string("python3");
}

// Builds the helper command: python -u asr.py <mode> ... (with --models when
// WANYI_ASR_DIR is set, and --seconds for listen).
std::string asr_command(const std::string& mode, const std::string& audio_path, int seconds) {
    std::string command = shell_quote(asr_python()) + " -u " +
                          shell_quote(asr_script_path()) + " " + mode;
    if (mode == "transcribe") command += " " + shell_quote(audio_path);
    if (mode == "listen") {
        const int bounded = std::max(1, std::min(seconds <= 0 ? 15 : seconds, 60));
        command += " --seconds " + std::to_string(bounded);
    }
    const char* models = getenv("WANYI_ASR_DIR");
    if (models != nullptr && *models != '\0') command += " --models " + shell_quote(models);
    return command;
}

// Consumes one helper line ("meta\tkind\tdir", "partial\ttext", "final\ttext",
// "error\tmessage") into `out`; returns the kind, or empty for a malformed line.
// Interim partial text goes to `on_partial` and never overwrites the final
// transcript.
std::string apply_asr_line(const std::string& raw, SpeechResult& out,
                           const std::function<void(const std::string&)>& on_partial) {
    const std::string line = trim(raw);
    if (line.empty()) return {};
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos) return {};
    const std::string kind = line.substr(0, tab);
    const std::string rest = line.substr(tab + 1);
    if (kind == "meta") {
        const std::size_t second = rest.find('\t');
        out.engine = second == std::string::npos ? rest : rest.substr(0, second);
        out.model_dir = second == std::string::npos ? std::string() : rest.substr(second + 1);
    } else if (kind == "partial") {
        if (on_partial) on_partial(rest);
    } else if (kind == "final") {
        out.text = rest;
        out.error.clear();
    } else if (kind == "error") {
        out.text.clear();
        out.error = rest;
    }
    return kind;
}

}  // namespace

bool LinuxOs::transcribe_speech(const std::string& audio_path, int seconds,
                                const std::function<void(const std::string&)>& on_partial,
                                SpeechResult& out) const {
    out = SpeechResult{};
    const std::string script = asr_script_path();
    if (access(script.c_str(), R_OK) != 0) {
        out.error = "ASR helper missing: " + script;
        return false;
    }
    if (audio_path.empty()) {
        // Microphone: stream partial transcripts while the helper records and
        // decodes (stopping at an endpoint or the time limit). Reading the
        // pipe in slices keeps a partial-progress callback usable by a UI.
        const int bounded = std::max(1, std::min(seconds <= 0 ? 15 : seconds, 60));
        std::string command = asr_command("listen", {}, bounded);
        const char* path_env = getenv("PATH");
        if (path_env != nullptr && *path_env != '\0') {
            command = std::string("PATH='") + path_env + "' " + command;
        }
        // Bounded by the helper's own --seconds plus model startup; the outer
        // timeout is a backstop so a wedged recorder can never block the app.
        command = "timeout " + std::to_string(bounded + 20) + " sh -c " + shell_quote(command) +
                  " 2>/dev/null";
        FILE* pipe = popen(command.c_str(), "r");
        if (pipe == nullptr) {
            out.error = "cannot start the speech recognizer";
            return false;
        }
        std::string pending;
        bool saw_final = false;
        char buffer[2048];
        while (true) {
            const std::size_t got = std::fread(buffer, 1, sizeof(buffer), pipe);
            if (got == 0) break;
            pending.append(buffer, got);
            std::size_t nl = 0;
            while ((nl = pending.find('\n')) != std::string::npos) {
                const std::string kind =
                    apply_asr_line(pending.substr(0, nl), out, on_partial);
                pending.erase(0, nl + 1);
                if (kind == "final") saw_final = true;
            }
        }
        const int status = pclose(pipe);
        if (!pending.empty()) {
            const std::string kind = apply_asr_line(pending, out, on_partial);
            if (kind == "final") saw_final = true;
        }
        if (!out.error.empty()) return false;
        if (!saw_final) {
            out.error = status == 0
                            ? "speech recognition returned no transcript"
                            : "speech recognizer failed (exit " +
                                  std::to_string(WIFEXITED(status) ? WEXITSTATUS(status)
                                                                   : status) +
                                  ")";
            return false;
        }
        return true;
    }
    // Audio file: run to completion and take the final line.
    const std::string command = asr_command("transcribe", audio_path, 0);
    const std::string output = capture(command, 120, 64 * 1024);
    if (output.empty()) {
        out.error = "speech recognizer produced no output (" + command + ")";
        return false;
    }
    std::istringstream lines(output);
    std::string line;
    bool saw_final = false;
    while (std::getline(lines, line)) {
        const std::string kind = apply_asr_line(line, out, on_partial);
        if (kind == "final") saw_final = true;
    }
    if (!out.error.empty()) return false;
    if (!saw_final) {
        out.error = "speech recognition returned no transcript";
        return false;
    }
    return true;
}

namespace {

// Path to the bundled TTS helper script (platform/host/tts.py).
std::string tts_script_path() {
    const char* env = getenv("WANYI_TTS_SCRIPT");
    if (env != nullptr && *env != '\0') return env;
#ifdef WANYI_HOST_TTS_SCRIPT_PATH
    if (access(WANYI_HOST_TTS_SCRIPT_PATH, R_OK) == 0) return WANYI_HOST_TTS_SCRIPT_PATH;
#endif
    const char* source = getenv("WANYI_SOURCE_DIR");
    if (source != nullptr && *source != '\0') {
        const std::string candidate = std::string(source) + "/platform/host/tts.py";
        if (access(candidate.c_str(), R_OK) == 0) return candidate;
    }
    return "platform/host/tts.py";
}

std::string tts_python() {
    const char* py_env = getenv("WANYI_TTS_PYTHON");
    return py_env != nullptr && *py_env != '\0' ? std::string(py_env) : std::string("python3");
}

// Single-quotes text for sh while keeping newlines (a reply may span lines and
// tts.py splits sentences on them); shell single quotes accept literal
// newlines.
std::string tts_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

// Builds the helper command: python -u tts.py speak [options] -- <text> (with
// --models when WANYI_TTS_DIR is set, --player when WANYI_TTS_PLAYER is set,
// and --out when WANYI_TTS_OUT overrides playback with a WAV file). The text
// follows `--` so a reply starting with "-" is not read as an option.
std::string tts_command(const std::string& text) {
    std::string command = shell_quote(tts_python()) + " -u " +
                          shell_quote(tts_script_path()) + " speak";
    const char* models = getenv("WANYI_TTS_DIR");
    if (models != nullptr && *models != '\0') command += " --models " + shell_quote(models);
    const char* player = getenv("WANYI_TTS_PLAYER");
    if (player != nullptr && *player != '\0') command += " --player " + shell_quote(player);
    const char* out = getenv("WANYI_TTS_OUT");
    if (out != nullptr && *out != '\0') command += " --out " + shell_quote(out);
    command += " -- " + tts_quote(text);
    return command;
}

// Consumes one helper line ("meta\tkind\tdir", "ready\t...", "final\ttext",
// "error\tmessage") into `out`; returns the kind, or empty for a malformed
// line or a progress line (ready).
std::string apply_tts_line(const std::string& raw, SpeechOutput& out, bool& ready) {
    const std::string line = trim(raw);
    if (line.empty()) return {};
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos) return {};
    const std::string kind = line.substr(0, tab);
    const std::string rest = line.substr(tab + 1);
    if (kind == "meta") {
        const std::size_t second = rest.find('\t');
        out.engine = second == std::string::npos ? rest : rest.substr(0, second);
        out.model_dir = second == std::string::npos ? std::string() : rest.substr(second + 1);
    } else if (kind == "ready") {
        ready = true;
    } else if (kind == "final") {
        out.error.clear();
    } else if (kind == "error") {
        out.error = rest;
    }
    return kind;
}

}  // namespace

LinuxOs::~LinuxOs() {
    // Stop any speech still running when the agent exits.
    if (speech_pid_ > 0) {
        kill(-static_cast<pid_t>(speech_pid_), SIGTERM);
        kill(static_cast<pid_t>(speech_pid_), SIGTERM);
        int status = 0;
        (void)waitpid(static_cast<pid_t>(speech_pid_), &status, 0);
        speech_pid_ = -1;
    }
}

bool LinuxOs::speak_text(const std::string& text, SpeechOutput& out) const {
    out = SpeechOutput{};
    // Empty text cancels speech in progress and is not an error.
    if (text.empty()) {
        if (speech_pid_ > 0) {
            kill(-static_cast<pid_t>(speech_pid_), SIGTERM);
            kill(static_cast<pid_t>(speech_pid_), SIGTERM);
            int status = 0;
            (void)waitpid(static_cast<pid_t>(speech_pid_), &status, 0);
            speech_pid_ = -1;
        }
        return true;
    }
    const std::string script = tts_script_path();
    if (access(script.c_str(), R_OK) != 0) {
        out.error = "TTS helper missing: " + script;
        return false;
    }
    // Replace any previous utterance: kill the old helper's process group
    // (helper + player), so buffered audio stops too.
    if (speech_pid_ > 0) {
        kill(-static_cast<pid_t>(speech_pid_), SIGTERM);
        kill(static_cast<pid_t>(speech_pid_), SIGTERM);
        int status = 0;
        (void)waitpid(static_cast<pid_t>(speech_pid_), &status, 0);
        speech_pid_ = -1;
    }
    const std::string command = tts_command(text);
    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) {
        out.error = "cannot start the speech synthesizer";
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        out.error = "cannot start the speech synthesizer";
        return false;
    }
    if (pid == 0) {
        // Child: own process group (so cancelling kills the player too),
        // stdin from /dev/null, stdout into the pipe, stderr to /dev/null
        // (the helper reports errors on stdout). The helper exits on its own
        // when the agent goes away.
        setpgid(0, 0);
        close(out_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(out_pipe[1]);
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        const char* path_env = getenv("PATH");
        if (path_env != nullptr && *path_env != '\0') setenv("PATH", path_env, 1);
        execlp("sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    setpgid(pid, pid);
    close(out_pipe[1]);
    speech_pid_ = static_cast<int>(pid);
    // Read until `ready` (first utterance synthesized and playback started)
    // or the helper exits. A reply made only of code is `silent` or `quiet`
    // and finishes without audio; that is not an error either.
    std::string pending;
    bool ready = false;
    bool saw_error = false;
    while (!ready) {
        char buffer[512];
        const ssize_t got = read(out_pipe[0], buffer, sizeof(buffer));
        if (got <= 0) break;
        pending.append(buffer, static_cast<std::size_t>(got));
        std::size_t nl = 0;
        while ((nl = pending.find('\n')) != std::string::npos) {
            const std::string kind = apply_tts_line(pending.substr(0, nl), out, ready);
            pending.erase(0, nl + 1);
            if (kind == "error") saw_error = true;
        }
    }
    if (!ready && !pending.empty()) {
        const std::string kind = apply_tts_line(pending, out, ready);
        if (kind == "error") saw_error = true;
    }
    // `ready` is the wait point: the helper keeps speaking in the background
    // after the pipe is closed (its stdout writes are best-effort). When the
    // helper ended before ready, collect the exit status and reap it.
    if (!ready) {
        close(out_pipe[0]);
        int status = 0;
        (void)waitpid(static_cast<pid_t>(speech_pid_), &status, 0);
        speech_pid_ = -1;
        if (saw_error || !out.error.empty()) {
            if (out.error.empty()) out.error = "speech synthesis failed";
            return false;
        }
        // `silent`/`quiet`: nothing speakable (e.g. a reply that was only
        // code); the agent stays silent rather than reporting an error.
        return true;
    }
    close(out_pipe[0]);
    return true;
}

}  // namespace agent::host
