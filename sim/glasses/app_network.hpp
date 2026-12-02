#pragma once

// The phone's traffic to and from the internet, replayed from a recorded
// session (session_bundle.hpp). On hardware the glasses ask the phone to
// open a payment app, submit an order, or fetch the menu behind a table
// code; the phone talks to the service and returns the result. Here those
// exchanges are a table in network.jsonl, so an app sees the same data
// without a network.
//
// One JSON object per line, `t` in seconds (when the phone got the answer):
//
//   {"t":0,"method":"GET","url":"wanyi-menu://外婆家?table=12","status":200,
//    "body":{"shop":"外婆家","items":[["茶香鸡",48],["西湖醋鱼",68]]}}
//   {"t":140,"method":"POST","url":"wanyi-order://外婆家","status":200,
//    "body":{"order_id":"A1037","wait_minutes":12}}
//
// A body may also be a string (kept as-is). Lookup is by URL: the newest
// exchange at or before `now` wins, so a replay can change a reply over
// time. An unknown URL is null and the caller falls back to its own data.

#include "sim_types.hpp"

#include <string>
#include <vector>

namespace agent::glasses {

struct AppExchange {
    SimTime t = 0;
    std::string method = "GET";
    std::string url;
    int status = 200;
    std::string body;  // JSON text (an object is re-serialized), may be empty
};

class AppNetwork {
public:
    // JSONL, one exchange per line; blank lines and lines starting with '#'
    // are skipped. False with "line N: why".
    bool parse_jsonl(const std::string& text, std::string& error);
    bool load_jsonl(const std::string& path, std::string& error);
    const std::vector<AppExchange>& exchanges() const { return exchanges_; }

    // The exchange for this URL that applies at `now` (the newest at or
    // before it); null when none. An exact URL match first, then the same
    // URL without its query string.
    const AppExchange* lookup(const std::string& url, SimTime now) const;

private:
    std::vector<AppExchange> exchanges_;  // sorted by t
};

}  // namespace agent::glasses
