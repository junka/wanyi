#pragma once

// OS primitives for the host agent (docs/host-agent.md "OS primitives").
//
// The tools that touch the operating system are split from the core tools:
// the model sees one stable capability list, and each platform supplies the
// implementation. A Linux desktop supplies LinuxOs (this directory); an iOS
// or macOS port implements the same interface with UNUserNotification,
// NSPasteboard, EventKit/Contacts, etc. Workflow tools (read_file, grep,
// memory, skill) stay platform-independent in host_tools.cpp.
//
// Capabilities in this layer:
//   notify        desktop notification (system_notify backend)
//   clipboard     read / write the clipboard (X11 selection or xclip/xsel/wl-*)
//   open_url      open a URL in the default browser (xdg-open)
//   system_info   uptime, load, memory, disk, battery, network, temperature,
//                 CPU count, CPU busy and top processes: one read-only source
//   screen/camera screen capture and webcam frames for the model's vision
//   desktop       pointer/keyboard injection (XTest)
//   calendar      local calendar read (ICS files / khal when present)
//   contacts      local contacts read (vCard files when present)
//   location      location / timezone hint (timezone from /etc/localtime;
//                 coordinates only when a geolocation provider is configured)
//   system        lock / suspend / volume / brightness (mapped to loginctl,
//                 systemctl, amixer, brightnessctl when available)
//
// Every method is synchronous and bounded; failures return an empty string
// or a short error text, never throw. Paths/files are read under the given
// workspace or the user's home directory only when explicitly selected.

#include <string>
#include <vector>

namespace agent::host {

struct SystemStatus {
    std::string hostname;
    std::string os;
    std::string time_local;
    std::string timezone;
    std::string uptime;
    double load_1m = 0;
    int cpu_count = 0;
    std::string memory;     // "used / total"
    std::string disk;       // "used / total (percent) on /"
    int battery_percent = -1;
    std::string battery_state;
    std::string network;    // up interfaces
    std::string temperature_c;
    std::string cpu_busy;   // "12.3% (user 2.0%, sys 1.0%, wait 0.5%, idle 88.7%)"
    std::string top_cpu;    // "claude 27.3%, Xorg 9.1%, chrome 9.1%"
};

// A captured screen frame for the model's vision input. The image is JPEG
// (downscaled for the model) and base64; screen_width/screen_height are the
// native display size and width/height the image size, so a point (x, y) in
// the image maps to screen pixels at (x * screen_width / width, ...).
struct ScreenShot {
    std::string base64;
    std::string media_type = "image/jpeg";
    int width = 0;
    int height = 0;
    int screen_width = 0;
    int screen_height = 0;
    std::string error;
    bool ok() const noexcept { return !base64.empty() && width > 0 && height > 0; }
    double scale_x() const noexcept { return width > 0 ? double(screen_width) / width : 1.0; }
    double scale_y() const noexcept { return height > 0 ? double(screen_height) / height : 1.0; }
};

// What the camera sees, for the model's vision input (the desktop's webcam
// when the user asks to look around / what is nearby). Same shape as
// ScreenShot: a downscaled JPEG, base64, plus the image's native size.
struct CameraFrame {
    std::string base64;
    std::string media_type = "image/jpeg";
    int width = 0;
    int height = 0;
    std::string device;   // e.g. "/dev/video0"
    std::string name;     // device label, e.g. "Integrated Camera"
    std::string error;
    bool ok() const noexcept { return !base64.empty() && width > 0 && height > 0; }
};

// Current location and movement, used for sparse location memory. A desktop
// has no GPS: when no platform location provider is available the reading is
// derived from the network, in order of precision:
//   1. WiFi BSSID -> geolocation (strongest, needs a service/API and scanned
//      BSSID; nmcli/iw can list BSSIDs), then
//   2. public IP -> geolocation (city-level, via an IP geo lookup),
//   plus the local wifi SSID / network as the cheap "place changed" tag.
// place is the human label ("Beijing, CN / wifi:GWM-TECH"); moving is true
// while the device is in transit (cellular link up); detail describes coords,
// source and motion.
struct LocationReading {
    std::string place;
    bool moving = false;
    std::string detail;
    std::string city;      // from IP/WiFi geolocation, e.g. "Beijing"
    std::string country;   // e.g. "China"
    double latitude = 0;
    double longitude = 0;
    bool has_coords = false;
    std::string source;    // "wifi-bssid" | "ip" | "none"
    std::string ssid;      // active wifi SSID, when known
};

class IOsPrimitives {
public:
    virtual ~IOsPrimitives() = default;

    // Vision and desktop control. capture_screen fills a downscaled JPEG of
    // the primary display; desktop_input applies a mouse/keyboard action:
    //   move x y | click x y [left|right|double] | click ... | type <text>
    //   key <name> | scroll up|down [n] | drag x1 y1 x2 y2
    // Coordinates are in the last screenshot's pixel space (the executor maps
    // them to screen pixels). Defaults report unsupported.
    virtual bool capture_screen(ScreenShot& out) const {
        out = ScreenShot{};
        out.error = "screen capture unsupported on this platform";
        return false;
    }
    virtual std::string desktop_input(const std::string& command) const {
        (void)command;
        return "desktop control unsupported on this platform";
    }

    // Camera capture (fixed-placement device): one frame from the default
    // camera, downscaled JPEG. Defaults report unsupported; a platform without
    // a camera (or with a denied camera permission) says so.
    virtual bool capture_camera(CameraFrame& out) const {
        out = CameraFrame{};
        out.error = "camera unsupported on this platform";
        return false;
    }

    // Location reading for sparse location memory (place + motion).
    virtual LocationReading location_reading() const {
        LocationReading reading;
        reading.place = location();
        return reading;
    }

    // Notifications.
    virtual std::string notify(const std::string& title, const std::string& text) const = 0;

    // Clipboard: returns the clipboard text (empty when unavailable), or sets
    // it; set_clipboard returns "copied" or an error.
    virtual std::string get_clipboard() const = 0;
    virtual std::string set_clipboard(const std::string& text) const = 0;

    // Opens a URL in the default application.
    virtual std::string open_url(const std::string& url) const = 0;

    // A one-line system status (also filled into `status` when given).
    virtual std::string system_info(SystemStatus* status = nullptr) const = 0;

    // Local calendar entries whose title or body contains `query`
    // (empty = next 7 days); returns formatted lines.
    virtual std::string calendar_lookup(const std::string& query) const = 0;

    // Local contacts matching `query`; returns "name: org / phone" lines.
    virtual std::string contacts_lookup(const std::string& query) const = 0;

    // Location/timezone hint. Returns "timezone: ..." and, when a provider
    // (GeoClue/geoclue CLI) is configured, coordinates.
    virtual std::string location() const = 0;

    // System actions: volume up/down/mute, brightness up/down, lock, suspend.
    virtual std::string system_action(const std::string& action) const = 0;
};

// Linux desktop implementation (X11/Wayland tools probed at call time).
class LinuxOs final : public IOsPrimitives {
public:
    explicit LinuxOs(std::string home = {}) noexcept : home_(std::move(home)) {}

    std::string notify(const std::string& title, const std::string& text) const override;
    std::string get_clipboard() const override;
    std::string set_clipboard(const std::string& text) const override;
    std::string open_url(const std::string& url) const override;
    std::string system_info(SystemStatus* status = nullptr) const override;
    std::string calendar_lookup(const std::string& query) const override;
    std::string contacts_lookup(const std::string& query) const override;
    std::string location() const override;
    std::string system_action(const std::string& action) const override;
    bool capture_screen(ScreenShot& out) const override;
    bool capture_camera(CameraFrame& out) const override;
    std::string desktop_input(const std::string& command) const override;
    LocationReading location_reading() const override;

private:
    std::string home_;
};

}  // namespace agent::host
