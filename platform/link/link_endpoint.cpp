#include "link_endpoint.hpp"

#include "link_crypto.hpp"
#include "link_noise.hpp"
#include "mini_json.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <vector>

namespace agent::link {
namespace {

namespace json = agent::claude::json;

constexpr std::size_t kMaxConnections = 4;
constexpr std::size_t kMaxInbox = 256;
constexpr std::size_t kMaxOutBytes = 4 * 1024 * 1024;
constexpr std::uint32_t kConnectTimeoutMs = 5000;
constexpr int kMaxCodeFailures = 5;
constexpr std::uint32_t kLockoutMs = 30000;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

void set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

void tune_socket(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

ssize_t send_bytes(int fd, const char* data, std::size_t size) {
#ifdef MSG_NOSIGNAL
    return ::send(fd, data, size, MSG_NOSIGNAL);
#else
    return ::send(fd, data, size, 0);
#endif
}

std::string random_code() {
    std::uint32_t value = 0;
    random_bytes(&value, sizeof(value));
    char code[8];
    std::snprintf(code, sizeof(code), "%06u", value % 1000000u);
    return code;
}

bool is_hex(const std::string& text, std::size_t size) {
    if (text.size() != size) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

// Converts an even-length lowercase hex string to bytes. False on malformed
// input.
bool from_hex(const std::string& hex, std::string& out) {
    if (hex.size() % 2 != 0) return false;
    static const auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    out.clear();
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nib(hex[i]);
        const int lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

std::string str_field(const json::Value& v, const char* key) {
    const json::Value* f = v.get(key);
    return f != nullptr ? f->str() : std::string();
}

// Proofs bind the secret to both nonces and the prover's role, so a proof
// cannot be replayed on another connection or reflected back.
std::string proof(const std::string& key, const char* label, const std::string& soc_nonce,
                  const std::string& phone_nonce) {
    return to_hex(hmac_sha256(key, std::string(label) + "|" + soc_nonce + "|" + phone_nonce));
}

// The Noise psk for a pairing code or secret. The empty string means "no key".
bool noise_psk(const std::string& key, NoiseKey& out) {
    return noise_psk_from_pairing_secret(key, out);
}

}  // namespace

const char* to_string(LinkState state) noexcept {
    switch (state) {
        case LinkState::stopped: return "stopped";
        case LinkState::listening: return "listening";
        case LinkState::idle: return "idle";
        case LinkState::connecting: return "connecting";
        case LinkState::handshaking: return "handshaking";
        case LinkState::pairing_required: return "pairing_required";
        case LinkState::connected: return "connected";
        case LinkState::retry_wait: return "retry_wait";
    }
    return "?";
}

struct LinkEndpoint::Impl {
    enum class Phase { connecting, hello, proving, ready };

    struct Conn {
        int fd = -1;
        Phase phase = Phase::hello;
        std::string in;
        std::string out;
        std::string my_nonce;
        std::string peer_nonce;
        std::string peer_id;
        std::string peer_name;
        // Phone: the code this attempt pairs with (empty: authenticating).
        std::string pairing_code;
        // The handshake in progress; ready when phase is ready. Every
        // application frame is encrypted with it.
        NoiseSession noise;
        // The pairing secret this handshake derived (pairing only), stored
        // once the handshake completes.
        std::string derived_secret;
        std::uint64_t opened_ms = 0;
        std::uint64_t last_rx_ms = 0;
        std::uint64_t last_tx_ms = 0;
        bool close_after_flush = false;
        bool dead = false;
        std::string close_reason;
    };

    LinkConfig config;
    std::thread thread;
    std::atomic<bool> stopping{false};
    int wake_pipe[2] = {-1, -1};
    int listen_fd = -1;
    std::vector<Conn> conns;

    // Guarded by mutex: everything the owner's thread reads or writes.
    mutable std::mutex mutex;
    LinkStatus status;
    std::deque<LinkMessage> inbox;
    std::deque<std::string> outbox;
    std::size_t outbox_bytes = 0;
    std::string target_host;
    std::uint16_t target_port = 0;
    std::string phone_code;  // Phone: code for the next attempt.
    bool reconnect_now = false;
    std::vector<std::string> forget_requests;

    // I/O thread only.
    std::uint64_t next_attempt_ms = 0;
    std::uint32_t retry_delay_ms = 0;
    bool waiting_for_code = false;
    std::string soc_code;  // SoC: the code shown now.
    int code_failures = 0;
    std::uint64_t locked_until_ms = 0;

    explicit Impl(LinkConfig cfg) : config(std::move(cfg)) {}

    void notify() {
        if (config.on_activity) {
            config.on_activity();
        }
    }

    void wake() {
        if (wake_pipe[1] >= 0) {
            const char byte = 1;
            (void)!write(wake_pipe[1], &byte, 1);
        }
    }

    void set_state(LinkState state, const std::string& detail = {}, const Conn* peer = nullptr) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            status.state = state;
            if (!detail.empty()) {
                status.detail = detail;
            }
            if (peer != nullptr) {
                status.peer_id = peer->peer_id;
                status.peer_name = peer->peer_name;
            }
            status.pair_code = soc_code;
        }
        notify();
    }

    Conn* ready_conn() {
        for (Conn& conn : conns) {
            if (!conn.dead && conn.phase == Phase::ready) {
                return &conn;
            }
        }
        return nullptr;
    }

    // Writes one raw frame: [len:u32][bytes]. Handshake frames go out this way.
    void queue_raw(Conn& conn, const std::string& bytes) {
        const std::uint32_t size = static_cast<std::uint32_t>(bytes.size());
        char header[4] = {static_cast<char>(size >> 24), static_cast<char>(size >> 16),
                          static_cast<char>(size >> 8), static_cast<char>(size)};
        conn.out.append(header, 4);
        conn.out += bytes;
        conn.last_tx_ms = now_ms();
    }

    // Writes one application (JSON) frame, encrypted once the session is
    // ready. Before then it is sent as-is (handshake frames only).
    void queue_frame(Conn& conn, const std::string& payload) {
        if (conn.noise.ready()) {
            std::string sealed;
            if (!conn.noise.seal(payload, "link", sealed)) {
                close_conn(conn, "加密失败");
                return;
            }
            queue_raw(conn, sealed);
            return;
        }
        queue_raw(conn, payload);
    }

    void send_hello(Conn& conn) {
        conn.my_nonce = random_hex(16);
        std::string frame = "{\"type\":\"hello\",\"v\":" + std::to_string(kLinkVersion) +
                            ",\"role\":";
        frame += config.role == LinkRole::soc ? "\"soc\"" : "\"phone\"";
        frame += ",\"id\":";
        json::append_string(frame, config.device_id);
        frame += ",\"name\":";
        json::append_string(frame, config.device_name);
        frame += ",\"nonce\":\"" + conn.my_nonce + "\"}";
        queue_raw(conn, frame);
    }

    void send_error(Conn& conn, const char* code, const char* message) {
        std::string frame = "{\"type\":\"error\",\"code\":\"";
        frame += code;
        frame += "\",\"message\":";
        json::append_string(frame, message, std::strlen(message));
        frame += '}';
        queue_raw(conn, frame);  // handshake phase: plaintext
        conn.close_after_flush = true;
        conn.close_reason = message;
    }

    // --- Noise handshake helpers -------------------------------------------

    // Phone (initiator): begin and produce message 0 as hex; empty on failure.
    std::string noise_start(Conn& conn, const std::string& key) {
        NoiseKey psk;
        if (!noise_psk(key, psk) || !conn.noise.begin(NoiseSession::Role::initiator, psk)) {
            return {};
        }
        std::string m0;
        if (!conn.noise.write(m0)) return {};
        return to_hex(reinterpret_cast<const std::uint8_t*>(m0.data()), m0.size());
    }

    // SoC (responder): consume message 0, produce message 1 as hex; empty on
    // a wrong key or tampering.
    std::string noise_reply(Conn& conn, const std::string& key, const std::string& m0_hex) {
        NoiseKey psk;
        std::string m0;
        if (!noise_psk(key, psk) || !conn.noise.begin(NoiseSession::Role::responder, psk) ||
            !from_hex(m0_hex, m0) || !conn.noise.read(m0)) {
            return {};
        }
        std::string m1;
        if (!conn.noise.write(m1)) return {};
        return to_hex(reinterpret_cast<const std::uint8_t*>(m1.data()), m1.size());
    }

    // Phone: finish from message 1 (hex). True when the session is ready.
    bool noise_finish(Conn& conn, const std::string& m1_hex) {
        std::string m1;
        return from_hex(m1_hex, m1) && conn.noise.read(m1) && conn.noise.ready();
    }

    void close_conn(Conn& conn, const std::string& reason) {
        if (conn.dead) {
            return;
        }
        const bool was_ready = conn.phase == Phase::ready;
        if (conn.fd >= 0) {
            ::close(conn.fd);
        }
        conn.fd = -1;
        conn.dead = true;
        if (config.role == LinkRole::soc) {
            if (was_ready) {
                set_state(LinkState::listening, reason.empty() ? "手机已断开" : reason);
            }
            return;
        }
        // Phone: one connection at a time.
        if (waiting_for_code) {
            set_state(LinkState::pairing_required, reason);
            return;
        }
        if (was_ready) {
            retry_delay_ms = 0;
        }
        retry_delay_ms = retry_delay_ms == 0
                             ? config.retry_min_ms
                             : std::min(config.retry_max_ms, retry_delay_ms * 2);
        next_attempt_ms = now_ms() + retry_delay_ms;
        set_state(LinkState::retry_wait, reason.empty() ? "连接已断开" : reason);
    }

    void become_ready(Conn& conn) {
        conn.phase = Phase::ready;
        // A newer authenticated connection replaces an older one (the peer
        // restarted or changed networks before the old socket timed out).
        for (Conn& other : conns) {
            if (&other != &conn && !other.dead && other.phase == Phase::ready) {
                other.phase = Phase::hello;  // Not ready: no state change on close.
                close_conn(other, "replaced");
            }
        }
        retry_delay_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            status.detail.clear();
        }
        set_state(LinkState::connected, {}, &conn);
    }

    // --- Handshake ---------------------------------------------------------

    void on_hello(Conn& conn, const json::Value& msg) {
        const json::Value* version = msg.get("v");
        const std::string role = str_field(msg, "role");
        const std::string expected_role = config.role == LinkRole::soc ? "phone" : "soc";
        if (version == nullptr || version->number != kLinkVersion) {
            send_error(conn, "version", "协议版本不兼容");
            return;
        }
        conn.peer_id = str_field(msg, "id");
        conn.peer_name = str_field(msg, "name");
        conn.peer_nonce = str_field(msg, "nonce");
        if (role != expected_role || conn.peer_id.empty() || conn.peer_id.size() > 64 ||
            conn.peer_name.size() > 64 || !is_hex(conn.peer_nonce, 32)) {
            send_error(conn, "hello", "握手信息无效");
            return;
        }
        conn.phase = Phase::proving;
        if (config.role == LinkRole::soc) {
            return;  // The phone proves first.
        }
        const std::string& ns = conn.peer_nonce;
        const std::string& np = conn.my_nonce;
        const std::string secret = config.pairings->secret(conn.peer_id);
        std::string code;
        {
            std::lock_guard<std::mutex> lock(mutex);
            code = phone_code;
        }
        if (!code.empty()) {
            conn.pairing_code = code;
        }
        // The phone is the Noise initiator: it sends message 0 alongside its
        // proof, so the SoC's reply can carry message 1 (one round trip).
        const std::string key = !code.empty() ? code : secret;
        if (key.empty()) {
            waiting_for_code = true;
            {
                std::lock_guard<std::mutex> lock(mutex);
                status.peer_id = conn.peer_id;
                status.peer_name = conn.peer_name;
            }
            close_conn(conn, "需要输入眼镜上显示的配对码");
            return;
        }
        const std::string m0 = noise_start(conn, key);
        if (m0.empty()) {
            close_conn(conn, "加密握手失败");
            return;
        }
        if (!code.empty()) {
            queue_raw(conn, "{\"type\":\"pair\",\"mac\":\"" + proof(code, "pair/phone", ns, np) +
                                "\",\"noise\":\"" + m0 + "\"}");
        } else {
            queue_raw(conn, "{\"type\":\"auth\",\"mac\":\"" + proof(secret, "auth/phone", ns, np) +
                                "\",\"noise\":\"" + m0 + "\"}");
        }
    }

    // SoC side: the phone's proof. The frame also carries the phone's Noise
    // message 0 ("noise", hex), so the successful reply carries message 1 and
    // the link is encrypted from the first application frame on.
    void on_phone_proof(Conn& conn, const std::string& type, const json::Value& msg) {
        const std::string& ns = conn.my_nonce;
        const std::string& np = conn.peer_nonce;
        const std::string mac = str_field(msg, "mac");
        const std::string noise_hex = str_field(msg, "noise");
        if (type == "auth") {
            const std::string secret = config.pairings->secret(conn.peer_id);
            if (secret.empty() || !equal_secret(mac, proof(secret, "auth/phone", ns, np))) {
                send_error(conn, "unpaired", "眼镜不认识这台手机，请重新配对");
                return;
            }
            const std::string m1 = noise_reply(conn, secret, noise_hex);
            if (m1.empty()) {
                send_error(conn, "noise", "加密握手失败");
                return;
            }
            queue_raw(conn, "{\"type\":\"auth_ok\",\"mac\":\"" + proof(secret, "auth/soc", ns, np) +
                                "\",\"noise\":\"" + m1 + "\"}");
            become_ready(conn);
            return;
        }
        // pair
        const std::uint64_t now = now_ms();
        if (now < locked_until_ms) {
            send_error(conn, "locked", "配对码错误次数过多，请稍后再试");
            return;
        }
        if (!equal_secret(mac, proof(soc_code, "pair/phone", ns, np))) {
            if (++code_failures >= kMaxCodeFailures) {
                code_failures = 0;
                locked_until_ms = now + kLockoutMs;
                soc_code = random_code();
                set_state(status_state(), {});
            }
            send_error(conn, "bad_code", "配对码错误");
            return;
        }
        code_failures = 0;
        const std::string secret = to_hex(hmac_sha256(soc_code, "secret|" + ns + "|" + np));
        // Pairing: the phone only has the code, so the first connection's Noise
        // pre-shared key is derived from the code on both sides. Later
        // connections use the derived secret (both ends hold it).
        const std::string m1 = noise_reply(conn, soc_code, noise_hex);
        if (m1.empty()) {
            send_error(conn, "noise", "加密握手失败");
            return;
        }
        if (!config.pairings->put({conn.peer_id, conn.peer_name, secret})) {
            send_error(conn, "storage", "眼镜无法保存配对");
            return;
        }
        queue_raw(conn, "{\"type\":\"pair_ok\",\"mac\":\"" + proof(secret, "auth/soc", ns, np) +
                            "\",\"noise\":\"" + m1 + "\"}");
        // Codes are single use.
        if (config.pair_code.empty()) {
            soc_code = random_code();
        }
        become_ready(conn);
    }

    LinkState status_state() {
        std::lock_guard<std::mutex> lock(mutex);
        return status.state;
    }

    // Phone side: the SoC's proof, and (with it) Noise message 1.
    void on_soc_proof(Conn& conn, const std::string& type, const json::Value& msg) {
        const std::string& ns = conn.peer_nonce;
        const std::string& np = conn.my_nonce;
        const std::string mac = str_field(msg, "mac");
        const std::string noise_hex = str_field(msg, "noise");
        std::string secret;
        if (type == "pair_ok" && !conn.pairing_code.empty()) {
            secret = to_hex(hmac_sha256(conn.pairing_code, "secret|" + ns + "|" + np));
        } else if (type == "auth_ok" && conn.pairing_code.empty()) {
            secret = config.pairings->secret(conn.peer_id);
        }
        if (secret.empty() || !equal_secret(mac, proof(secret, "auth/soc", ns, np))) {
            close_conn(conn, "眼镜身份校验失败");
            return;
        }
        if (!noise_finish(conn, noise_hex)) {
            close_conn(conn, "加密握手失败");
            return;
        }
        if (type == "pair_ok") {
            config.pairings->put({conn.peer_id, conn.peer_name, secret});
            std::lock_guard<std::mutex> lock(mutex);
            if (phone_code == conn.pairing_code) {
                phone_code.clear();
            }
        }
        become_ready(conn);
    }

    void on_error_frame(Conn& conn, const json::Value& msg) {
        const std::string code = str_field(msg, "code");
        std::string message = str_field(msg, "message");
        if (message.empty()) {
            message = "对端报错：" + code;
        }
        if (config.role == LinkRole::phone) {
            if (code == "unpaired") {
                config.pairings->remove(conn.peer_id);
                waiting_for_code = true;
            } else if (code == "bad_code" || code == "locked") {
                std::lock_guard<std::mutex> lock(mutex);
                phone_code.clear();
                waiting_for_code = true;
            }
        }
        close_conn(conn, message);
    }

    void on_frame(Conn& conn, const std::string& payload) {
        json::Value msg;
        std::string error;
        if (!json::parse(payload, msg, error) || msg.kind != json::Value::Kind::object ||
            msg.get("type") == nullptr || msg.get("type")->kind != json::Value::Kind::string) {
            close_conn(conn, "收到无效数据");
            return;
        }
        const std::string type = msg.get("type")->str();
        if (type == "error") {
            on_error_frame(conn, msg);
            return;
        }
        if (type == "bye") {
            close_conn(conn, str_field(msg, "reason").empty() ? "对端已断开"
                                                              : str_field(msg, "reason"));
            return;
        }
        switch (conn.phase) {
            case Phase::connecting:
                return;
            case Phase::hello:
                if (type == "hello") {
                    on_hello(conn, msg);
                } else {
                    close_conn(conn, "握手顺序错误");
                }
                return;
            case Phase::proving:
                if (config.role == LinkRole::soc && (type == "auth" || type == "pair")) {
                    on_phone_proof(conn, type, msg);
                } else if (config.role == LinkRole::phone &&
                           (type == "auth_ok" || type == "pair_ok")) {
                    on_soc_proof(conn, type, msg);
                } else {
                    close_conn(conn, "握手顺序错误");
                }
                return;
            case Phase::ready:
                break;
        }
        if (type == "ping") {
            queue_frame(conn, "{\"type\":\"pong\"}");
            return;
        }
        if (type == "pong") {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (inbox.size() >= kMaxInbox) {
                inbox.pop_front();
            }
            inbox.push_back({type, payload});
        }
        notify();
    }

    // --- I/O ---------------------------------------------------------------

    void read_conn(Conn& conn) {
        char buffer[16384];
        bool eof = false;
        for (;;) {
            const ssize_t n = ::recv(conn.fd, buffer, sizeof(buffer), 0);
            if (n > 0) {
                conn.in.append(buffer, static_cast<std::size_t>(n));
                conn.last_rx_ms = now_ms();
                continue;
            }
            if (n == 0) {
                // Handle what arrived first (an error frame explains the close).
                eof = true;
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            close_conn(conn, std::string("读取失败：") + std::strerror(errno));
            return;
        }
        std::size_t offset = 0;
        while (!conn.dead && conn.in.size() - offset >= 4) {
            const auto* p = reinterpret_cast<const unsigned char*>(conn.in.data() + offset);
            const std::uint32_t size = (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
                                       (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
            // An encrypted frame carries the plaintext plus the AEAD tag.
            if (size == 0 || size > kMaxFrameBytes + kNoiseTagBytes) {
                close_conn(conn, "帧长度无效");
                return;
            }
            if (conn.in.size() - offset - 4 < size) {
                break;
            }
            std::string payload = conn.in.substr(offset + 4, size);
            offset += 4 + size;
            if (conn.noise.ready()) {
                // Encrypted application frame: the length is the plaintext
                // plus the tag. A failed open closes the connection.
                if (size < kNoiseTagBytes) {
                    close_conn(conn, "帧长度无效");
                    return;
                }
                std::string plain;
                if (!conn.noise.open(payload, size - kNoiseTagBytes, "link", plain)) {
                    close_conn(conn, "解密失败");
                    return;
                }
                on_frame(conn, plain);
            } else {
                on_frame(conn, payload);  // handshake frame, plaintext
            }
        }
        if (!conn.dead) {
            conn.in.erase(0, offset);
        }
        if (eof && !conn.dead) {
            close_conn(conn, conn.phase == Phase::ready ? "对端已断开" : "连接被关闭");
        }
    }

    void write_conn(Conn& conn) {
        while (!conn.out.empty()) {
            const ssize_t n = send_bytes(conn.fd, conn.out.data(), conn.out.size());
            if (n > 0) {
                conn.out.erase(0, static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            close_conn(conn, std::string("发送失败：") + std::strerror(errno));
            return;
        }
        if (conn.close_after_flush) {
            close_conn(conn, conn.close_reason);
        }
    }

    void finish_connect(Conn& conn) {
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(conn.fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err != 0) {
            close_conn(conn, std::string("无法连接：") + std::strerror(err));
            return;
        }
        conn.phase = Phase::hello;
        conn.last_rx_ms = now_ms();
        send_hello(conn);
        set_state(LinkState::handshaking);
    }

    void start_connect() {
        std::string host;
        std::uint16_t port = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            host = target_host;
            port = target_port;
            status.host = host;
        }
        if (host.empty()) {
            set_state(LinkState::idle);
            next_attempt_ms = UINT64_MAX;
            return;
        }
        set_state(LinkState::connecting);
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* result = nullptr;
        const std::string service = std::to_string(port);
        const int rc = getaddrinfo(host.c_str(), service.c_str(), &hints, &result);
        if (rc != 0 || result == nullptr) {
            Conn failed;
            failed.phase = Phase::connecting;
            close_conn(failed, std::string("找不到眼镜地址：") + gai_strerror(rc));
            return;
        }
        // Prefer IPv4: link-local IPv6 needs a scope the name may not carry.
        addrinfo* chosen = result;
        for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
            if (ai->ai_family == AF_INET) {
                chosen = ai;
                break;
            }
        }
        const int fd = ::socket(chosen->ai_family, SOCK_STREAM, 0);
        if (fd < 0) {
            freeaddrinfo(result);
            Conn failed;
            close_conn(failed, std::string("socket: ") + std::strerror(errno));
            return;
        }
        set_nonblocking(fd);
        tune_socket(fd);
        Conn conn;
        conn.fd = fd;
        conn.opened_ms = now_ms();
        const int c = ::connect(fd, chosen->ai_addr, chosen->ai_addrlen);
        freeaddrinfo(result);
        if (c == 0) {
            conn.phase = Phase::connecting;
            conns.push_back(std::move(conn));
            finish_connect(conns.back());
            return;
        }
        if (errno != EINPROGRESS) {
            conn.phase = Phase::connecting;
            close_conn(conn, std::string("无法连接：") + std::strerror(errno));
            return;
        }
        conn.phase = Phase::connecting;
        conns.push_back(std::move(conn));
    }

    void accept_conns() {
        for (;;) {
            sockaddr_storage addr{};
            socklen_t len = sizeof(addr);
            const int fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
            if (fd < 0) {
                return;
            }
            std::size_t live = 0;
            for (const Conn& c : conns) {
                live += c.dead ? 0 : 1;
            }
            if (live >= kMaxConnections) {
                ::close(fd);
                continue;
            }
            set_nonblocking(fd);
            tune_socket(fd);
            Conn conn;
            conn.fd = fd;
            conn.phase = Phase::hello;
            conn.opened_ms = conn.last_rx_ms = now_ms();
            send_hello(conn);
            conns.push_back(std::move(conn));
        }
    }

    void apply_requests() {
        std::deque<std::string> frames;
        std::vector<std::string> forgets;
        bool reconnect = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            frames.swap(outbox);
            outbox_bytes = 0;
            forgets.swap(forget_requests);
            reconnect = reconnect_now;
            reconnect_now = false;
        }
        Conn* ready = ready_conn();
        if (ready != nullptr) {
            for (const std::string& frame : frames) {
                queue_frame(*ready, frame);
            }
        }
        for (const std::string& peer : forgets) {
            config.pairings->remove(peer);
            for (Conn& conn : conns) {
                if (!conn.dead && conn.peer_id == peer) {
                    queue_frame(conn, "{\"type\":\"bye\",\"reason\":\"已取消配对\"}");
                    conn.close_after_flush = true;
                    conn.close_reason = "已取消配对";
                    if (config.role == LinkRole::phone) {
                        waiting_for_code = true;
                    }
                }
            }
        }
        if (reconnect && config.role == LinkRole::phone) {
            for (Conn& conn : conns) {
                if (!conn.dead) {
                    conn.phase = Phase::hello;  // Quiet close: we reconnect at once.
                    ::close(conn.fd);
                    conn.fd = -1;
                    conn.dead = true;
                }
            }
            waiting_for_code = false;
            retry_delay_ms = 0;
            next_attempt_ms = 0;
        }
    }

    void check_timers() {
        const std::uint64_t now = now_ms();
        for (Conn& conn : conns) {
            if (conn.dead) {
                continue;
            }
            if (conn.phase == Phase::connecting) {
                if (now - conn.opened_ms > kConnectTimeoutMs) {
                    close_conn(conn, "连接超时");
                }
                continue;
            }
            if (conn.phase != Phase::ready) {
                if (now - conn.opened_ms > config.handshake_timeout_ms) {
                    close_conn(conn, "握手超时");
                }
                continue;
            }
            if (now - conn.last_rx_ms > config.peer_timeout_ms) {
                close_conn(conn, "心跳超时，连接已断开");
                continue;
            }
            if (now - conn.last_tx_ms >= config.heartbeat_ms) {
                queue_frame(conn, "{\"type\":\"ping\"}");
            }
        }
        if (config.role == LinkRole::phone && !waiting_for_code && now >= next_attempt_ms) {
            bool live = false;
            for (const Conn& c : conns) {
                live = live || !c.dead;
            }
            if (!live) {
                start_connect();
            }
        }
    }

    void run() {
        while (!stopping.load()) {
            apply_requests();
            check_timers();
            conns.erase(std::remove_if(conns.begin(), conns.end(),
                                       [](const Conn& c) { return c.dead; }),
                        conns.end());

            std::vector<pollfd> fds;
            fds.push_back({wake_pipe[0], POLLIN, 0});
            if (listen_fd >= 0) {
                fds.push_back({listen_fd, POLLIN, 0});
            }
            const std::size_t first_conn = fds.size();
            for (const Conn& conn : conns) {
                short events = POLLIN;
                if (!conn.out.empty() || conn.phase == Phase::connecting) {
                    events |= POLLOUT;
                }
                fds.push_back({conn.fd, events, 0});
            }
            const int rc = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), 200);
            if (rc < 0 && errno != EINTR) {
                break;
            }
            if (fds[0].revents & POLLIN) {
                char drain[64];
                while (read(wake_pipe[0], drain, sizeof(drain)) > 0) {
                }
            }
            if (listen_fd >= 0 && (fds[1].revents & POLLIN)) {
                accept_conns();
            }
            const std::size_t count = std::min(conns.size(), fds.size() - first_conn);
            for (std::size_t i = 0; i < count; ++i) {
                Conn& conn = conns[i];
                const short revents = fds[first_conn + i].revents;
                if (conn.dead || revents == 0) {
                    continue;
                }
                if (conn.phase == Phase::connecting) {
                    if (revents & (POLLOUT | POLLERR | POLLHUP)) {
                        finish_connect(conn);
                    }
                    continue;
                }
                if (revents & (POLLIN | POLLERR | POLLHUP)) {
                    read_conn(conn);
                }
                if (!conn.dead && (revents & POLLOUT)) {
                    write_conn(conn);
                }
            }
            // Flush what handlers queued without waiting for POLLOUT.
            for (Conn& conn : conns) {
                if (!conn.dead && conn.phase != Phase::connecting && !conn.out.empty()) {
                    write_conn(conn);
                }
            }
        }
        for (Conn& conn : conns) {
            if (!conn.dead && conn.phase == Phase::ready) {
                queue_frame(conn, "{\"type\":\"bye\",\"reason\":\"对端已关闭\"}");
                write_conn(conn);
            }
            if (conn.fd >= 0) {
                ::close(conn.fd);
            }
        }
        conns.clear();
    }

    bool open_listener(std::string& error) {
        listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) {
            error = std::string("socket: ") + std::strerror(errno);
            return false;
        }
        int one = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(config.port);
        if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listen_fd, 8) != 0) {
            error = std::string("无法监听端口 ") + std::to_string(config.port) + "：" +
                    std::strerror(errno);
            ::close(listen_fd);
            listen_fd = -1;
            return false;
        }
        set_nonblocking(listen_fd);
        socklen_t len = sizeof(addr);
        getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
        std::lock_guard<std::mutex> lock(mutex);
        status.port = ntohs(addr.sin_port);
        return true;
    }
};

LinkEndpoint::LinkEndpoint(LinkConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

LinkEndpoint::~LinkEndpoint() { stop(); }

bool LinkEndpoint::start(std::string& error) {
    Impl& impl = *impl_;
    if (impl.thread.joinable()) {
        return true;
    }
    if (impl.config.pairings == nullptr || impl.config.device_id.empty()) {
        error = "link needs a pairing store and a device id";
        return false;
    }
    if (pipe(impl.wake_pipe) != 0) {
        error = std::string("pipe: ") + std::strerror(errno);
        return false;
    }
    set_nonblocking(impl.wake_pipe[0]);
    set_nonblocking(impl.wake_pipe[1]);
    impl.stopping = false;
    if (impl.config.role == LinkRole::soc) {
        if (!impl.open_listener(error)) {
            return false;
        }
        impl.soc_code = impl.config.pair_code.empty() ? random_code() : impl.config.pair_code;
        impl.set_state(LinkState::listening);
    } else {
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            impl.target_host = impl.config.host;
            impl.target_port = impl.config.port;
            impl.phone_code = impl.config.pair_code;
        }
        impl.next_attempt_ms = 0;
        impl.set_state(impl.config.host.empty() ? LinkState::idle : LinkState::connecting);
    }
    impl.thread = std::thread([&impl] { impl.run(); });
    return true;
}

void LinkEndpoint::stop() {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        return;
    }
    impl.stopping = true;
    impl.wake();
    impl.thread.join();
    if (impl.listen_fd >= 0) {
        ::close(impl.listen_fd);
        impl.listen_fd = -1;
    }
    for (int& fd : impl.wake_pipe) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.status.state = LinkState::stopped;
}

bool LinkEndpoint::send(const std::string& frame_json) {
    Impl& impl = *impl_;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (impl.status.state != LinkState::connected || frame_json.size() > kMaxFrameBytes ||
            impl.outbox_bytes + frame_json.size() > kMaxOutBytes) {
            return false;
        }
        impl.outbox.push_back(frame_json);
        impl.outbox_bytes += frame_json.size();
    }
    impl.wake();
    return true;
}

bool LinkEndpoint::receive(LinkMessage& message) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->inbox.empty()) {
        return false;
    }
    message = std::move(impl_->inbox.front());
    impl_->inbox.pop_front();
    return true;
}

LinkStatus LinkEndpoint::status() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->status;
}

bool LinkEndpoint::connected() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->status.state == LinkState::connected;
}

void LinkEndpoint::set_target(const std::string& host, std::uint16_t port) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->target_host == host && impl_->target_port == port) {
            return;
        }
        impl_->target_host = host;
        impl_->target_port = port;
        impl_->reconnect_now = true;
    }
    impl_->wake();
}

void LinkEndpoint::set_pair_code(const std::string& code) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->phone_code = code;
        impl_->reconnect_now = true;
    }
    impl_->wake();
}

void LinkEndpoint::forget(const std::string& peer_id) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->forget_requests.push_back(peer_id);
    }
    impl_->wake();
}

}  // namespace agent::link
