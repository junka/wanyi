#include "app_network.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

// The URL without its query ("...?table=12"): a lookup for the same page
// with different arguments can still find the recorded exchange.
std::string without_query(const std::string& url) {
    const std::size_t q = url.find('?');
    return q == std::string::npos ? url : url.substr(0, q);
}

}  // namespace

bool AppNetwork::parse_jsonl(const std::string& text, std::string& error) {
    exchanges_.clear();
    std::istringstream in(text);
    std::string line;
    int line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        std::size_t begin = line.find_first_not_of(" \t\r");
        if (begin == std::string::npos) continue;
        if (line[begin] == '#') continue;
        json::Value v;
        std::string why;
        if (!json::parse(line.substr(begin), v, why)) {
            error = "network.jsonl line " + std::to_string(line_no) + ": " + why;
            return false;
        }
        if (v.kind != json::Value::Kind::object) {
            error = "network.jsonl line " + std::to_string(line_no) + ": not an object";
            return false;
        }
        AppExchange e;
        if (const json::Value* t = v.get("t"); t != nullptr && t->kind == json::Value::Kind::number) {
            e.t = static_cast<SimTime>(t->number * 1000.0 + 0.5);
        }
        if (const json::Value* m = v.get("method")) e.method = m->str();
        if (const json::Value* u = v.get("url")) e.url = u->str();
        if (const json::Value* s = v.get("status"); s != nullptr && s->kind == json::Value::Kind::number) {
            e.status = static_cast<int>(s->number);
        }
        if (e.url.empty()) {
            error = "network.jsonl line " + std::to_string(line_no) + ": needs a \"url\"";
            return false;
        }
        if (const json::Value* b = v.get("body")) {
            if (b->kind == json::Value::Kind::string) {
                e.body = b->str();
            } else {
                json::write(e.body, *b);
            }
        }
        exchanges_.push_back(std::move(e));
    }
    std::stable_sort(exchanges_.begin(), exchanges_.end(),
                     [](const AppExchange& a, const AppExchange& b) { return a.t < b.t; });
    return true;
}

bool AppNetwork::load_jsonl(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_jsonl(buffer.str(), error);
}

const AppExchange* AppNetwork::lookup(const std::string& url, SimTime now) const {
    const std::string base = without_query(url);
    const AppExchange* exact = nullptr;
    const AppExchange* loose = nullptr;
    for (const AppExchange& e : exchanges_) {
        if (e.t > now) break;
        if (e.url == url) {
            exact = &e;
        } else if (loose == nullptr && without_query(e.url) == base) {
            loose = &e;
        }
    }
    return exact != nullptr ? exact : loose;
}

}  // namespace agent::glasses
