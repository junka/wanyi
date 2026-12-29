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

#include <functional>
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
// captured source's native size (display, or window) and width/height the
// image size, so a point (x, y) in the image maps to source pixels at
// (x * screen_width / width, ...). origin_x/origin_y locate that source on
// the screen (0,0 for a full-screen capture; the window's top-left for a
// window capture), so desktop_control clicks land in screen coordinates.
struct ScreenShot {
    std::string base64;
    std::string media_type = "image/jpeg";
    int width = 0;
    int height = 0;
    int screen_width = 0;
    int screen_height = 0;
    int origin_x = 0;
    int origin_y = 0;
    std::string window;      // captured window title or id; empty for full screen
    std::string app;         // app name (WM_CLASS class, e.g. "Blender") when known
    std::string window_id;   // X11 window id for a window capture, if known
    int pid = 0;             // owning process id for a window capture, if known
    std::string image_path;  // JPEG file of this capture (for UI inspection/OCR)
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

// Speech-to-text result for the user's own voice input (transcribe_speech).
// ASR is a platform capability, not an agent-core interface: the platform
// turns speech into ordinary user text (iOS SFSpeechRecognizer, Android
// SpeechRecognizer, a local small model on the Linux desktop), so the core
// only ever sees a user_text event.
struct SpeechResult {
    std::string text;
    std::string engine;    // e.g. "transducer" / "zipformer2_ctc" (local model kinds)
    std::string model_dir; // where the local model was loaded from, if any
    std::string error;
    // A successful transcription may still be empty (no speech was heard).
    bool ok() const noexcept { return error.empty(); }
};

// Text-to-speech info for speak_text. Like ASR, speech output is a platform
// capability (iOS AVSpeechSynthesizer, Android TextToSpeech, a local small
// model on the Linux desktop); the agent core only produces text.
struct SpeechOutput {
    std::string engine;    // e.g. "vits" / "matcha" (local model kinds)
    std::string model_dir; // where the local model was loaded from, if any
    std::string error;
    bool ok() const noexcept { return error.empty(); }
};

// One element found by inspect_ui: what it is (readable text, editable field
// or button-like control), its role from the accessibility tree or the vision
// fallback, and its rectangle in the captured image's pixel space (the same
// space desktop_control accepts and screenshot reports). `id` is the stable
// handle used by the ui_control tool ("e1", "e2", ...) to act on this
// element without re-sending coordinates; it is only valid until the next
// inspect_ui/screenshot/scroll changes the layout.
struct UiElement {
    std::string id;     // "e1", "e2", ... assigned by the executor
    std::string kind;   // "readable" | "editable" | "button"
    std::string role;   // a11y role (push button, entry, static...) or rect/field/text
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    std::string flags;  // F focused, D disabled, C checked (a11y only; may be empty)
    std::string label;  // visible text / accessible name, clipped
    bool focused() const noexcept { return flags.find('F') != std::string::npos; }
    bool disabled() const noexcept { return flags.find('D') != std::string::npos; }
    int center_x() const noexcept { return x + width / 2; }
    int center_y() const noexcept { return y + height / 2; }
};

// Result of inspect_ui: the elements and the capture they refer to. `shot`
// is kept so the executor can attach the image to the model and map
// desktop_control coordinates from it, exactly like `screenshot`.
struct UiSnapshot {
    std::string source;   // "accessibility" | "vision" | "none"
    std::string target;   // window title/id inspected; empty for the screen
    std::vector<UiElement> elements;
    ScreenShot shot;
    std::string error;
    bool ok() const noexcept { return error.empty() && !elements.empty(); }
};

// Semantic UI action on an element from the last inspect_ui (see
// UiActionResult): the platform tries the element's accessibility action
// first (AT-SPI do_action / grab_focus / set_text_contents), then falls back
// to a synthesized pointer/keyboard action at its center, so canvas/webview
// UIs without a11y still work. The executor fills the element and target
// from its last ui_inspect and maps image coordinates to screen pixels.
//   action: "click" | "right_click" | "double_click" | "activate" |
//           "focus" | "set_text" | "type"
// `text` is the new text (set_text/type).
struct UiActionResult {
    bool ok = false;
    std::string how;    // "accessibility" | "pointer" | "keyboard"
    std::string detail; // e.g. "do_action click" or "pointer click at 100,200"
    std::string error;
};

struct UiActionRequest {
    UiElement element;   // x/y/width/height in screen pixels (executor-mapped)
    // What inspect_ui inspected, for matching the element in the a11y tree
    // and raising/focusing the window before a pointer fallback.
    std::string window;      // title/id; empty for full screen
    std::string window_id;   // X11 window id, when known
    int pid = 0;
    int x = 0, y = 0, width = 0, height = 0;  // inspected source rect on screen
    std::string action;
    std::string text;
};

class IOsPrimitives {
public:
    virtual ~IOsPrimitives() = default;

    // Vision and desktop control. capture_screen fills a downscaled JPEG of
    // the screen: `target` empty captures the primary display; otherwise it
    // selects one application window by title substring (case-insensitive) or
    // window id, without needing it in the foreground (occluded or on another
    // workspace is fine). A window capture maps image pixels back into the
    // window's screen rectangle (origin_x/origin_y) and reports the window
    // title in `out.window`. desktop_input applies a mouse/keyboard action:
    //   move x y | click x y [left|right|middle|double] | type <text>
    //   key <name> | scroll up|down [n] | drag x1 y1 x2 y2
    // Coordinates are in the last screenshot's pixel space (the executor maps
    // them to screen pixels, including the window origin). Defaults report
    // unsupported.
    virtual bool capture_screen(const std::string& target, ScreenShot& out) const {
        (void)target;
        out = ScreenShot{};
        out.error = "screen capture unsupported on this platform";
        return false;
    }
    // Identifies what is readable, editable and button-like on the screen or
    // in one window (`target` empty = screen, else title substring/window id),
    // without requiring the window in the foreground. Prefers the platform's
    // accessibility tree (exact roles, labels and rectangles); where an app
    // exposes none (some canvas/webviews) it falls back to vision (OCR text
    // plus rectangle/placeholder heuristics). Fills out.shot with the capture
    // the coordinates refer to. Defaults report unsupported.
    virtual bool inspect_ui(const std::string& target, UiSnapshot& out) const {
        (void)target;
        out = UiSnapshot{};
        out.error = "UI inspection unsupported on this platform";
        return false;
    }
    virtual std::string desktop_input(const std::string& command) const {
        (void)command;
        return "desktop control unsupported on this platform";
    }
    // Background/window-targeted desktop input: same action grammar as
    // desktop_input (move/click/drag/scroll/type/key/keydown/keyup), but
    // delivered straight to `target` (a window matched like screenshot:
    // title substring, WM_CLASS or id) without moving the real pointer or
    // changing keyboard focus/stacking. Coordinates are screen pixels as
    // mapped by the executor; a platform translates them into the window's
    // own coordinate space. Defaults report unsupported.
    virtual std::string desktop_input_window(const std::string& target,
                                             const std::string& command) const {
        (void)target;
        (void)command;
        return "background window input unsupported on this platform";
    }
    // Semantic UI action on an element from the last inspect_ui (see
    // UiActionResult): the platform tries the element's accessibility action
    // first, then falls back to pointer/keyboard input at its center. The
    // request carries screen-pixel coordinates (the executor mapped them from
    // the inspected image). Defaults report unsupported.
    virtual bool ui_action(const UiActionRequest& request, UiActionResult& out) const {
        (void)request;
        out = UiActionResult{};
        out.error = "semantic UI actions unsupported on this platform";
        return false;
    }

    // Desktop window management for an application window (`target` is a
    // window title substring, WM_CLASS or X11 window id, same matching as
    // screenshot). Commands:
    //   list
    //   close <target>                 ask the app to close (WM_DELETE_WINDOW)
    //   minimize <target>              iconify
    //   maximize <target>              maximize (both directions)
    //   restore <target>               unmaximize / unminimize / leave fullscreen
    //   fullscreen <target> | unfullscreen <target>
    //   move <target> <x> <y>          move the frame's top-left to screen x,y
    //   resize <target> <width> <height>
    //   focus <target> | raise <target>  bring to front and give focus
    // Returns a short result line, or an error naming what failed. On mobile
    // surfaces the equivalent of window management is putting an app in the
    // foreground or background (a platform lifecycle action, not this one).
    // Defaults report unsupported.
    virtual std::string window_control(const std::string& command) const {
        (void)command;
        return "window control unsupported on this platform";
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

    // Speech recognition for voice input. `audio_path` empty records the
    // microphone for up to `seconds` (stopping at the recognizer's endpoint /
    // trailing silence; an interactive Enter stops early); non-empty
    // transcribes that audio file. `on_partial` (optional) receives interim
    // text while recording. Fills `out`; returns true when a transcript was
    // produced. A platform without a recognizer reports unsupported instead
    // of inventing text.
    virtual bool transcribe_speech(
        const std::string& audio_path, int seconds,
        const std::function<void(const std::string&)>& on_partial,
        SpeechResult& out) const {
        (void)audio_path;
        (void)seconds;
        (void)on_partial;
        out = SpeechResult{};
        out.error = "speech recognition unsupported on this platform";
        return false;
    }

    // Speech output for spoken replies. Speaks `text` aloud through the
    // platform's speech engine; empty `text` stops any speech in progress and
    // new text replaces the previous utterance. Non-blocking: returns once
    // synthesis/playback has started (the first sentence is ready), so the
    // caller keeps accepting input while the reply is spoken. Fills `out` with
    // the engine/model used or the error; returns false when the platform has
    // no speech output or it failed to start. Defaults report unsupported.
    virtual bool speak_text(const std::string& text, SpeechOutput& out) const {
        (void)text;
        out = SpeechOutput{};
        out.error = "speech output unsupported on this platform";
        return false;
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

    // Finds installed applications matching `query` by their desktop-entry
    // metadata (name in any locale, desktop id, generic name, keywords,
    // comment, Exec/StartupWMClass). Returns concise lines
    // "name [id] (exec)" or empty when nothing matches. Empty query lists the
    // launchable apps.
    virtual std::string list_apps(const std::string& query) const {
        (void)query;
        return {};
    }
    // Starts the application matching `query` (same matching as list_apps):
    // if a window of that app is already open, focuses/raises it instead of
    // starting a second copy; otherwise launches the desktop entry
    // (`gio launch <id>.desktop`, or the parsed Exec as a fallback) detached
    // from the agent. Returns a short result line ("launched 钉钉 (pid 1234)"
    // or "focused 钉钉 (window 0x...)"), or an error naming why.
    virtual std::string launch_app(const std::string& query) const {
        (void)query;
        return "application launching unsupported on this platform";
    }

    // Location/timezone hint. Returns "timezone: ..." and, when a provider
    // (GeoClue/geoclue CLI) is configured, coordinates.
    virtual std::string location() const = 0;

    // System actions: volume up/down/mute, brightness up/down, lock, suspend.
    virtual std::string system_action(const std::string& action) const = 0;

    // Messaging apps (email, DingTalk): one read/write entry point.
    //   mail unread [n] | mail recent [n] | mail search <query> | mail read <id>
    //   mail send <to> | <subject> | <content>
    //   chat unread | chat recent | chat messages <group|user> [limit]
    //   chat send <to> | <content>
    // Reads are bounded and formatted as concise lines; sends are outward
    // actions (the tool policy asks first). A missing CLI or login returns a
    // clear error naming the next step.
    virtual std::string messaging(const std::string& command) const {
        (void)command;
        return "messaging unsupported on this platform";
    }
};

// X11 pointer button number for a desktop_control click button name:
// "left" -> 1, "middle" -> 2, "right" -> 3 (unknown names fall back to 1).
unsigned x11_button_number(const std::string& name);

// X keysym name for a desktop_control key name: single characters stay
// literal, aliases map (enter -> Return, esc -> Escape, ctrl -> Control_L...)
// and function keys normalize to F1..F24 ("f3" -> "F3").
std::string x11_keysym_name(const std::string& key);

// Linux desktop implementation (X11/Wayland tools probed at call time).
class LinuxOs final : public IOsPrimitives {
public:
    explicit LinuxOs(std::string home = {}) noexcept : home_(std::move(home)) {}
    ~LinuxOs() override;

    std::string notify(const std::string& title, const std::string& text) const override;
    std::string get_clipboard() const override;
    std::string set_clipboard(const std::string& text) const override;
    std::string open_url(const std::string& url) const override;
    std::string system_info(SystemStatus* status = nullptr) const override;
    std::string calendar_lookup(const std::string& query) const override;
    std::string contacts_lookup(const std::string& query) const override;
    std::string list_apps(const std::string& query) const override;
    std::string launch_app(const std::string& query) const override;
    std::string location() const override;
    std::string system_action(const std::string& action) const override;
    std::string messaging(const std::string& command) const override;
    bool capture_screen(const std::string& target, ScreenShot& out) const override;
    bool inspect_ui(const std::string& target, UiSnapshot& out) const override;
    bool ui_action(const UiActionRequest& request, UiActionResult& out) const override;
    std::string window_control(const std::string& command) const override;
    bool capture_camera(CameraFrame& out) const override;
    std::string desktop_input(const std::string& command) const override;
    std::string desktop_input_window(const std::string& target,
                                     const std::string& command) const override;
    LocationReading location_reading() const override;
    bool transcribe_speech(const std::string& audio_path, int seconds,
                           const std::function<void(const std::string&)>& on_partial,
                           SpeechResult& out) const override;
    bool speak_text(const std::string& text, SpeechOutput& out) const override;

private:
    std::string home_;
    // Pid of the background TTS helper currently speaking (-1 when none);
    // mutable so the const speak_text can track/replace it.
    mutable int speech_pid_ = -1;
};

}  // namespace agent::host
