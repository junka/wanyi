#include "app_host.hpp"

#include <algorithm>

namespace agent::glasses {

AppHost::AppHost(Config config, AppLog log) : config_(config), log_(std::move(log)) {}

void AppHost::add(SocApp* app, SimTime now) {
    if (app == nullptr || find(app) != nullptr) return;
    AppEntry entry;
    entry.app = app;
    // Frozen, not background: "background" means it ran and stepped aside,
    // and that is what the capacity limit counts. A wall of never-run apps
    // must not evict each other before the user has opened anything.
    entry.focus = AppFocus::frozen;
    entry.background_since = now;
    entry.rss_bytes = config_.default_rss;
    entries_.push_back(entry);
    update_stats();
}

bool AppHost::hosts(const SocApp* app) const { return find(app) != nullptr; }

AppEntry* AppHost::find(const SocApp* app) {
    for (AppEntry& e : entries_) {
        if (e.app == app) return &e;
    }
    return nullptr;
}

const AppEntry* AppHost::find(const SocApp* app) const {
    for (const AppEntry& e : entries_) {
        if (e.app == app) return &e;
    }
    return nullptr;
}

SocApp* AppHost::foreground() const { return foreground_; }

void AppHost::set_rss(SocApp* app, std::size_t bytes) {
    if (AppEntry* e = at(app); e != nullptr) {
        e->rss_bytes = bytes;
        update_stats();
    }
}

void AppHost::focus(SocApp* app, SimTime now) {
    if (app != nullptr && !hosts(app)) return;  // only hosted apps take focus
    if (app == foreground_) return;
    // The one leaving the front is frozen, not killed: its memory stays. This
    // is not on_suspend -- the process is still there, so nothing is written.
    if (foreground_ != nullptr) {
        if (AppEntry* previous = at(foreground_); previous != nullptr) {
            previous->focus = AppFocus::background;
            previous->background_since = now;
            previous->suspended = true;
            // Its wake request ends with its front time: otherwise a request
            // made just before leaving would still hold the device (or count
            // again on a quick return, for a stretch nobody asked for).
            previous->awake_until = now;
        }
    }
    // The app coming forward is resumed first: it must not be a candidate for
    // the capacity sweep below (it is the one being asked for).
    if (app != nullptr) {
        AppEntry* entry = at(app);
        if (entry == nullptr) return;
        resume_entry(*entry, now);
        foreground_ = app;
        ++stats_.focus_changes;
    } else {
        foreground_ = nullptr;
    }
    // Capacity: while there are more background entries than allowed, evict
    // the least recently used (the one that went back longest ago). This is
    // not the memory-pressure path: the app with the largest RSS is not
    // necessarily the right one to drop when memory is plentiful.
    for (;;) {
        AppEntry* oldest = nullptr;
        std::size_t background = 0;
        for (AppEntry& e : entries_) {
            if (e.focus != AppFocus::background || e.evicted) continue;
            ++background;
            if (oldest == nullptr || e.background_since < oldest->background_since) {
                oldest = &e;
            }
        }
        if (background <= config_.max_background || oldest == nullptr) break;
        suspend_entry(*oldest, now, "capacity");
        ++stats_.capacity_evictions;
    }
    update_stats();
}

void AppHost::resume_entry(AppEntry& entry, SimTime now) {
    entry.focus = AppFocus::foreground;
    const SimTime away = now > entry.background_since ? now - entry.background_since : 0;
    // The first focus launches the app: there is nothing to restore and
    // nothing was frozen, so no on_resume -- the same as a process that has
    // just started.
    if (!entry.started) {
        entry.started = true;
        entry.next_tick = now;
        return;
    }
    if (entry.evicted) {
        // A fresh process in a real host. In-process the object survived, so
        // the constructor's work is taken as given; the state is what
        // on_suspend wrote, exactly as a restart would deliver it.
        entry.evicted = false;
        entry.resumes_restored += 1;
        SocStateReader reader(entry.state.empty() ? nullptr : entry.state.data(), entry.state.size());
        if (entry.app->wants_lifecycle()) entry.app->on_resume(ResumeReason::restored, reader, away);
        if (log_) {
            log_(now, "应用宿主",
                 std::string(entry.app->name()) + "：从状态恢复（离开 " + std::to_string(away) +
                     " ms，状态 " + std::to_string(entry.state.size()) + " 字节）");
        }
        entry.state.clear();
        entry.state.shrink_to_fit();
    } else {
        entry.resumes_shown += 1;
        SocStateReader reader;  // empty: nothing was lost
        if (entry.app->wants_lifecycle()) entry.app->on_resume(ResumeReason::shown, reader, away);
        if (log_ && entry.suspended) {
            log_(now, "应用宿主", std::string(entry.app->name()) + "：解冻（离开 " + std::to_string(away) + " ms）");
        }
    }
    entry.next_tick = now;  // the first tick is due at once
    entry.suspended = false;
}

void AppHost::suspend_entry(AppEntry& entry, SimTime now, const char* why) {
    entry.focus = AppFocus::frozen;
    entry.evicted = true;
    entry.state.clear();
    if (entry.app->wants_lifecycle()) {
        entry.suspensions += 1;
        SocStateWriter writer;
        if (entry.app->on_suspend(writer)) {
            // The app's own buffer, copied out: in-process the writer is
            // stack storage, and the host's state file must outlive it.
            entry.state.assign(writer.data(), writer.data() + writer.size());
            stats_.state_bytes_saved += entry.state.size();
        }
    }
    entry.evictions += 1;
    update_stats();
    if (log_) {
        log_(now, "应用宿主",
             std::string(entry.app->name()) + "：" + (std::string(why) == "capacity" ? "容量淘汰" : "内存压力淘汰") +
                 "（RSS " + std::to_string(entry.rss_bytes / 1024) + " KiB，保存 " +
                 std::to_string(entry.state.size()) + " 字节）");
    }
}

bool AppHost::callable(const SocApp* app) const {
    const AppEntry* entry = find(app);
    if (entry == nullptr) return true;  // not hosted: the old, always-on path
    return entry->focus == AppFocus::foreground && !entry->evicted;
}

bool AppHost::tick_due(const SocApp* app, SimTime now) const {
    if (!callable(app)) return false;
    const AppEntry* entry = find(app);
    if (entry == nullptr) return true;
    return now >= entry->next_tick;
}

void AppHost::note_tick(SocApp* app, SimTime now) {
    if (AppEntry* entry = at(app); entry != nullptr) {
        entry->next_tick = now + tick_period_ms();
    }
}

bool AppHost::camera_granted(const SocApp* app) const {
    const AppEntry* entry = find(app);
    if (entry == nullptr) return true;  // not hosted
    return entry->focus == AppFocus::foreground && !entry->evicted;
}

std::size_t AppHost::relieve(std::size_t need_bytes, SimTime now) {
    std::size_t released = 0;
    while (released < need_bytes) {
        // The largest background app first: the point is to get under the
        // limit with as few evictions as possible.
        AppEntry* biggest = nullptr;
        for (AppEntry& e : entries_) {
            if (e.focus != AppFocus::background || e.evicted) continue;
            if (biggest == nullptr || e.rss_bytes > biggest->rss_bytes) biggest = &e;
        }
        if (biggest == nullptr) break;  // nothing left behind the front
        released += biggest->rss_bytes;
        suspend_entry(*biggest, now, "pressure");
        ++stats_.pressure_evictions;
    }
    return released;
}

void AppHost::keep_awake(SocApp* app, SimTime until) {
    AppEntry* entry = at(app);
    if (entry == nullptr) return;
    if (until > entry->awake_until) entry->awake_until = until;
}

SimTime AppHost::awake_until() const {
    SimTime latest = 0;
    for (const AppEntry& e : entries_) {
        if (e.focus == AppFocus::foreground && !e.evicted && e.awake_until > latest) {
            latest = e.awake_until;
        }
    }
    return latest;
}

AppEntry* AppHost::at(SocApp* app) { return find(app); }

void AppHost::update_stats() {
    std::size_t bytes = 0;
    for (const AppEntry& e : entries_) {
        if (e.focus == AppFocus::background && !e.evicted) bytes += e.rss_bytes;
    }
    stats_.background_bytes = bytes;
}

}  // namespace agent::glasses
