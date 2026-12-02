#include "session_bundle.hpp"

#include "mini_json.hpp"

#include <cstring>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

constexpr std::size_t kBlock = 512;

// A member path may not escape the archive. Neither absolute paths nor ".."
// segments are allowed; a leading "./" is dropped.
bool safe_member_name(std::string& name) {
    while (name.compare(0, 2, "./") == 0) name.erase(0, 2);
    if (name.empty() || name[0] == '/') return false;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t slash = name.find('/', start);
        const std::string part = name.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

std::uint64_t parse_octal(const char* field, std::size_t size) {
    std::uint64_t value = 0;
    std::size_t i = 0;
    while (i < size && (field[i] == ' ' || field[i] == '\0')) ++i;
    for (; i < size && field[i] >= '0' && field[i] <= '7'; ++i) value = value * 8 + static_cast<std::uint64_t>(field[i] - '0');
    return value;
}

// A GNU/PAX extended header's payload: "LEN key=value\n", repeated.
std::string pax_value(const std::string& payload, const std::string& key) {
    std::size_t at = 0;
    while (at < payload.size()) {
        const std::size_t space = payload.find(' ', at);
        if (space == std::string::npos) break;
        const std::size_t len = std::strtoul(payload.c_str() + at, nullptr, 10);
        if (len == 0 || at + len > payload.size()) break;
        const std::size_t eq = payload.find('=', space);
        if (eq != std::string::npos && eq < at + len) {
            const std::string k = payload.substr(space + 1, eq - space - 1);
            if (k == key) {
                std::size_t end = at + len;
                while (end > eq + 1 && (payload[end - 1] == '\n' || payload[end - 1] == '\0')) --end;
                return payload.substr(eq + 1, end - eq - 1);
            }
        }
        at += len;
    }
    return {};
}

std::string field(const char* header, std::size_t offset, std::size_t size) {
    std::size_t n = 0;
    while (n < size && header[offset + n] != '\0') ++n;
    return std::string(header + offset, n);
}

bool read_document(const json::Value& root, SessionManifest& m, std::string& error) {
    const auto u32 = [](const json::Value* v, std::uint32_t fallback) {
        return v != nullptr && v->kind == json::Value::Kind::number
                   ? static_cast<std::uint32_t>(v->number < 0 ? 0 : v->number)
                   : fallback;
    };
    const auto str = [](const json::Value* v) { return v != nullptr ? v->str() : std::string(); };
    if (root.kind != json::Value::Kind::object) {
        error = "manifest: top level must be an object";
        return false;
    }
    m.version = static_cast<int>(u32(root.get("version"), 1));
    m.name = str(root.get("name"));
    if (const json::Value* d = root.get("duration_s"); d != nullptr && d->kind == json::Value::Kind::number) {
        m.duration_s = d->number;
    }
    m.seed = u32(root.get("seed"), 1);
    if (const json::Value* c = root.get("camera"); c != nullptr && c->kind == json::Value::Kind::object) {
        m.camera.fps = u32(c->get("fps"), m.camera.fps);
        m.camera.mcu_fps = u32(c->get("mcu_fps"), m.camera.mcu_fps);
        m.camera.soc_fps = u32(c->get("soc_fps"), m.camera.soc_fps);
        m.camera.width = static_cast<int>(u32(c->get("width"), static_cast<std::uint32_t>(m.camera.width)));
    }
    m.video = str(root.get("video"));
    m.imu = str(root.get("imu"));
    m.sensors = str(root.get("sensors"));
    m.location = str(root.get("location"));
    m.navigation = str(root.get("navigation"));
    m.network = str(root.get("network"));
    m.notifications = str(root.get("notifications"));
    m.scenario = str(root.get("scenario"));
    m.notify_rules = str(root.get("notify_rules"));
    m.phone = str(root.get("phone"));
    return true;
}

}  // namespace

bool SessionBundle::has(const std::string& member) const {
    return files.find(member) != files.end();
}

const std::string* SessionBundle::file(const std::string& member) const {
    const auto it = files.find(member);
    return it == files.end() ? nullptr : &it->second;
}

bool SessionBundle::write_member(const std::string& member, const std::string& path) const {
    const std::string* bytes = file(member);
    if (bytes == nullptr) return false;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
    return out.good();
}

std::vector<std::string> SessionBundle::members() const {
    std::vector<std::string> names;
    names.reserve(files.size());
    for (const auto& [name, bytes] : files) {
        (void)bytes;
        names.push_back(name);
    }
    return names;
}

bool parse_session_tar(const std::string& bytes, SessionBundle& bundle, std::string& error) {
    bundle = SessionBundle{};
    std::size_t at = 0;
    int member_no = 0;
    std::string pending_name;  // a GNU "L" (long name) or pax "path" for the next member
    while (at + kBlock <= bytes.size()) {
        const char* header = bytes.data() + at;
        // Two zero blocks end the archive.
        bool all_zero = true;
        for (std::size_t i = 0; i < kBlock && all_zero; ++i) all_zero = header[i] == '\0';
        if (all_zero) break;
        ++member_no;

        const std::string name = field(header, 0, 100);
        const std::string prefix = field(header, 345, 155);  // ustar: the directory
        const std::uint64_t size = parse_octal(header + 124, 12);
        const char type = header[156];
        const std::size_t data_at = at + kBlock;
        if (data_at + size > bytes.size()) {
            error = "member " + std::to_string(member_no) + " (" + name + "): truncated";
            return false;
        }
        const std::string data(bytes.data() + data_at, static_cast<std::size_t>(size));

        if (type == 'L') {  // GNU long name: the payload names the next member
            std::size_t n = data.find('\0');
            pending_name = data.substr(0, n == std::string::npos ? data.size() : n);
        } else if (type == 'x' || type == 'g') {  // pax extended header
            if (type == 'x') {
                const std::string path = pax_value(data, "path");
                if (!path.empty()) pending_name = path;
            }
        } else if (type == '0' || type == '\0') {  // a regular file
            std::string full = name;
            if (!prefix.empty()) full = prefix + "/" + name;
            if (!pending_name.empty()) {
                full = pending_name;
                pending_name.clear();
            }
            if (!safe_member_name(full)) {
                error = "member " + std::to_string(member_no) + " (" + full + "): path escapes the archive";
                return false;
            }
            bundle.files[full] = std::move(data);
        }
        at = data_at + static_cast<std::size_t>((size + kBlock - 1) / kBlock * kBlock);
    }

    const std::string* manifest = bundle.file("manifest.json");
    if (manifest == nullptr) {
        error = "manifest.json is missing";
        return false;
    }
    json::Value root;
    std::string why;
    if (!json::parse(*manifest, root, why)) {
        error = "manifest.json: " + why;
        return false;
    }
    if (!read_document(root, bundle.manifest, error)) return false;
    // Every path the manifest names must be in the archive.
    const SessionManifest& m = bundle.manifest;
    const std::pair<const char*, const std::string*> named[] = {
        {"video", &m.video},
        {"imu", &m.imu},
        {"sensors", &m.sensors},
        {"location", &m.location},
        {"navigation", &m.navigation},
        {"network", &m.network},
        {"notifications", &m.notifications},
        {"scenario", &m.scenario},
        {"notify_rules", &m.notify_rules},
        {"phone", &m.phone},
    };
    for (const auto& entry : named) {
        const std::string& member = *entry.second;
        if (member.empty()) continue;
        if (bundle.file(member) == nullptr) {
            error = std::string("manifest names ") + entry.first + " \"" + member +
                    "\", which is not in the archive";
            return false;
        }
    }
    return true;
}

bool load_session_tar(const std::string& path, SessionBundle& bundle, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_session_tar(buffer.str(), bundle, error);
}

}  // namespace agent::glasses
