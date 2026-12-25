#pragma once

// App UI knowledge: learns an app's clickable UI as a tree of levels from
// ui_inspect/ui_control, stored as YAML lists (one file per app under
// ~/.wanyi-host/apps/), searchable and replayable later.
//
// A level is a page/panel of the app, addressed by the click path that
// reaches it (`path: ["消息", "未读"]`). Each level holds the elements seen
// on that page with their position relative to the window (0..1, center
// point and size), how often each was clicked, and when. Clicking a
// navigation-like element (tab/menu/link...) followed by a changed UI creates
// or refreshes the child level, so tab switches update the sub-level instead
// of mixing two pages together.
//
// File format (YAML, location in ~/.wanyi-host/apps/<slug>.yaml):
//   app: "钉钉"
//   window: "钉钉"
//   updated: "2026-12-25 15:22"
//   levels:
//   - path: []
//     title: "钉钉"
//     updated: "2026-12-25 15:22"
//     elements:
//     - label: "消息"
//       kind: "button"
//       role: "menu item"
//       x: 0.045
//       y: 0.166
//       w: 0.120
//       h: 0.055
//       clicks: 3
//       last: "2026-12-25 15:20"

#include "agent/types.hpp"
#include "os_primitives.hpp"

#include <string>
#include <vector>

namespace agent::host {

struct AppElementNote {
    std::string label;
    std::string kind;   // readable / editable / button
    std::string role;   // a11y role or vision role
    double x = 0;       // center_x / window image width (0..1)
    double y = 0;       // center_y / window image height
    double w = 0;       // width / image width
    double h = 0;       // height / image height
    int clicks = 0;
    std::string last;   // "YYYY-MM-DD HH:MM"
};

struct AppLevelNote {
    std::vector<std::string> path;  // click path from the app root
    std::string title;
    std::string updated;
    std::vector<AppElementNote> elements;
};

struct AppNote {
    std::string app;     // app name (window title)
    std::string window;  // window title captured
    std::string updated;
    std::vector<AppLevelNote> levels;
};

// Directory holding per-app YAML files: WANYI_APP_KNOWLEDGE_DIR, else
// $HOME/.wanyi-host/apps.
std::string app_knowledge_dir();

// File path for one app (slug derived from the app name).
std::string app_knowledge_path(const std::string& dir, const std::string& app);

// Parses/serializes the YAML shown above.
bool parse_app_note(const std::string& yaml, AppNote& out);
std::string app_note_to_yaml(const AppNote& note);

// Reads/writes one app file; a missing file is an empty note (true).
bool load_app_note(const std::string& dir, const std::string& app, AppNote& out);
bool save_app_note(const std::string& dir, const AppNote& note);

// Level lookup / creation by path.
AppLevelNote* find_level(AppNote& note, const std::vector<std::string>& path);
const AppLevelNote* find_level(const AppNote& note, const std::vector<std::string>& path);

// Merges a fresh ui_inspect of the level into the note's element list:
// elements are replaced by the latest observation (refreshed page), while
// click counts and last timestamps survive for matching label+kind+role.
void refresh_level(AppNote& note, const std::vector<std::string>& path,
                   const std::string& title, const std::vector<UiElement>& elements,
                   const ScreenShot& shot, const std::string& now,
                   const std::string& today);

// Records one action on an element in this level (adds it if unseen,
// increments clicks, updates relative coordinates and timestamp).
void record_click(AppNote& note, const std::vector<std::string>& path,
                  const UiElement& element, const ScreenShot& shot,
                  const std::string& now, const std::string& today);

// Join/split a path for display and matching ("消息/未读").
std::string path_join(const std::vector<std::string>& path);
std::vector<std::string> path_from_string(const std::string& text);

// Relative coordinate of an element center in the captured image (0..1).
void element_relative(const UiElement& element, const ScreenShot& shot, double& x, double& y,
                      double& w, double& h);

// True when `role`/`kind` looks like a tab/menu/link whose click usually
// replaces the content below it (navigation), so a changed next view becomes
// a child level.
bool is_navigation_role(const std::string& kind, const std::string& role);

// True when the role is a tab/toggle/sidebar entry: clicking it switches the
// displayed panel, so it refreshes/replaces the sibling tab's content but the
// path does not grow deeper indefinitely (a tab click at depth d points at a
// level at depth d+1; the second click on another tab of the same page stays
// at depth d+1 and refreshes it instead of nesting further).
bool is_tab_role(const std::string& kind, const std::string& role);

// Search across one or all apps; returns concise text lines
// "app | path | kind role label (clicks) rel=x,y". `app` empty means all.
std::string search_app_knowledge(const std::string& dir, const std::string& app,
                                 const std::string& query, std::size_t limit);

// Lists known apps with level/element counts.
std::string list_app_knowledge(const std::string& dir);

// Similarity of two label sets (0..1): used to decide whether the UI changed
// after a navigation click and therefore needs a child level.
double label_similarity(const std::vector<AppElementNote>& old_elements,
                        const std::vector<UiElement>& fresh);

}  // namespace agent::host
