#pragma once

// The app host (docs/app-host.md): who is in front, who keeps running, who is
// frozen, and who gets evicted.
//
// This is the in-process step of the migration (docs/app-host.md §12): the
// policy, the state and the card boundary are the real ones, while app and
// host still share an address space. Two things latch that on:
//
//   - cards cross a bounded CardFrame encode/decode, so nothing but a
//     serialized, validated card reaches the display;
//   - a hosted app only ever sees callbacks while it is in front, and gets
//     on_suspend/on_resume exactly as the process model would. The host's
//     clock keeps running while an app is frozen, so the first `now` after a
//     resume is larger by away_ms and missed ticks are not replayed.
//
// An app joins the host by saying wants_lifecycle() -- the archery game does.
// Everything else stays on the old path (the simulator's compiled-in apps), so
// this changes nothing for them.
//
// A note on "evicted": in-process, a SocApp cannot be destroyed and re-created
// the way a separate process can. The host therefore models the process, not
// the object: an evicted entry is not called again, its card is cleared, and
// its only surviving state is what on_suspend wrote. When the user comes back
// it is resumed with ResumeReason::restored and that state -- the same
// sequence a fresh process would see, with the constructor's work assumed.

#include "app_api.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace agent::glasses {

using AppLog = std::function<void(SimTime t, const char* tag, const std::string& text)>;

enum class AppFocus : std::uint8_t { foreground, background, frozen };

// One hosted app, as the host sees it.
struct AppEntry {
    SocApp* app = nullptr;
    AppFocus focus = AppFocus::frozen;
    // When it last left the front, for `away_ms` on the way back.
    SimTime background_since = 0;
    // The model's estimate of what the process costs, for the jetsam order.
    // A real host reads this from the cgroup; the simulator sets a nominal
    // value and a test can override it.
    std::size_t rss_bytes = 0;
    // What on_suspend wrote, i.e. the state file. Empty when it returned false.
    std::vector<std::uint8_t> state;
    // The process is gone: nothing but `state` survives, and the next focus
    // restores it with ResumeReason::restored.
    bool evicted = false;
    // How long this app asked the device to stay awake (ctx.keep_awake). It
    // counts only while the app is in front: a frozen app must not hold the
    // SoC awake (docs/app-host.md §15).
    SimTime awake_until = 0;
    // It has run at least once. The first focus launches it (no on_resume:
    // there was nothing to freeze and nothing to restore); only a later focus
    // is shown or restored.
    bool started = false;
    // It was frozen at least once since it last ran (for the log line). Not
    // an on_suspend: a frozen process is still there.
    bool suspended = false;
    // The next millisecond this app's on_tick is due (tick_hz decimation).
    SimTime next_tick = 0;

    std::uint64_t suspensions = 0;       // on_suspend calls (the state was written)
    std::uint64_t evictions = 0;         // capacity / pressure evictions
    std::uint64_t resumes_shown = 0;     // froze and came back intact
    std::uint64_t resumes_restored = 0;  // evicted and restarted from state
};

struct AppHostStats {
    std::uint64_t focus_changes = 0;
    std::uint64_t capacity_evictions = 0;
    std::uint64_t pressure_evictions = 0;
    std::uint64_t state_bytes_saved = 0;
    std::uint64_t cards_crossed = 0;
    std::uint64_t cards_refused = 0;
    std::size_t background_bytes = 0;  // RSS of everything behind the front
};

class AppHost {
public:
    struct Config {
        // How many apps may stay alive behind the front. Evicting the LRU one
        // when a new app comes forward is a capacity decision, not a memory
        // one.
        std::size_t max_background = 2;
        // The tick rate the host gives a running app, whatever the SoC's
        // internal rate is (the simulator ticks every millisecond).
        SimTime tick_hz = 60;
        // An app is given this much RSS until the simulator knows better.
        std::size_t default_rss = 12u * 1024u * 1024u;
    };

    AppHost(Config config, AppLog log);

    // The policy, replaceable before apps are added (the simulator's --app-dir
    // and a test both set it; a real host reads it from its config file).
    void configure(Config config) { config_ = config; }
    const Config& config() const { return config_; }

    // Registers a hosted app in the background.
    void add(SocApp* app, SimTime now);
    bool hosts(const SocApp* app) const;

    // Brings an app to the front. Freezes the previous one, evicts the LRU
    // background app when capacity is exceeded, and resumes the new one with
    // the right reason. A null app just leaves the front empty (the system
    // UI has it).
    void focus(SocApp* app, SimTime now);
    SocApp* foreground() const;

    AppEntry* find(const SocApp* app);
    const AppEntry* find(const SocApp* app) const;
    const std::vector<AppEntry>& entries() const { return entries_; }

    // Whether the app may receive a callback at this instant. Hosted apps
    // must be in front (never frozen, never evicted); unhosted apps always
    // may (the old path).
    bool callable(const SocApp* app) const;
    // Tick decimation: true when this millisecond is the app's turn. The app
    // must be callable, and tick_hz controls the rate.
    bool tick_due(const SocApp* app, SimTime now) const;
    void note_tick(SocApp* app, SimTime now);

    // The camera (and ambient light) is granted to the app in front, not to
    // a frozen one -- docs/app-host.md §4.6. Unhosted apps are always granted.
    bool camera_granted(const SocApp* app) const;

    // Memory pressure: evict the largest background app first, one at a time,
    // until `need_bytes` have been released or nothing is left behind the
    // front. Returns the bytes released. Never touches the front.
    std::size_t relieve(std::size_t need_bytes, SimTime now);

    // The app asks the device to stay awake until `until` (its own clock). The
    // host keeps it per app, so one app's request cannot outlive its front
    // time; the SoC's busy check asks awake_until().
    void keep_awake(SocApp* app, SimTime until);
    // The latest awake_until over the apps in front (0 when none). A frozen
    // app's request is not counted.
    SimTime awake_until() const;

    void set_rss(SocApp* app, std::size_t bytes);
    const AppHostStats& stats() const { return stats_; }
    // A card crossed the boundary (encoded, decoded, handed to the display).
    void note_card() { ++stats_.cards_crossed; }
    // A card was refused at the boundary (over a cap, or not decodable).
    void note_card_refused() { ++stats_.cards_refused; }

    // The tick period the host gives a running app, in simulated ms.
    SimTime tick_period_ms() const {
        return config_.tick_hz == 0 ? 1 : std::max<SimTime>(1, 1000 / config_.tick_hz);
    }

private:
    AppEntry* at(SocApp* app);
    // Writes the state (or clears it), marks the entry evicted, logs.
    void suspend_entry(AppEntry& entry, SimTime now, const char* why);
    // Resumes an entry into the front.
    void resume_entry(AppEntry& entry, SimTime now);
    void update_stats();

    Config config_;
    AppLog log_;
    std::vector<AppEntry> entries_;
    AppHostStats stats_;
    SocApp* foreground_ = nullptr;
};

}  // namespace agent::glasses
