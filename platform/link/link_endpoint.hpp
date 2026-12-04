#pragma once

// One end of the SoC <-> phone link (see docs/soc-link.md).
//
// Transport: TCP on the local network, frames of a 4-byte big-endian length
// followed by one UTF-8 JSON object with a "type" field. The SoC (glasses)
// listens and advertises itself over mDNS; the phone connects.
//
// Every connection starts with a mutual handshake: both ends send "hello"
// with a fresh nonce, then the phone proves it holds the pairing secret
// ("auth") or, the first time, the one-time code the glasses show ("pair"),
// and the SoC answers with its own proof. Only then does the link carry
// application messages. Heartbeats detect a dead peer; the phone reconnects
// with exponential backoff.
//
// Threading: the endpoint owns one I/O thread. start/stop and every other
// method may be called from any thread; received messages wait in a bounded
// inbox until the owner takes them with receive(). on_activity (optional,
// must be thread-safe) is called from the I/O thread when a message arrives
// or the status changes, so the owner can wake its loop.

#include "pairing_store.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace agent::link {

// Version 2 adds the Noise handshake (encrypted application frames). A peer
// that reports any other version is rejected at hello rather than being
// allowed to complete a plaintext session, so the link never falls back to
// cleartext.
constexpr int kLinkVersion = 2;
constexpr std::uint16_t kDefaultPort = 47100;
constexpr const char* kServiceType = "_wanyi._tcp";
// Largest frame payload either end accepts.
constexpr std::size_t kMaxFrameBytes = 256 * 1024;

enum class LinkRole : std::uint8_t { soc, phone };

enum class LinkState : std::uint8_t {
    stopped,
    listening,         // SoC: waiting for the phone.
    idle,              // Phone: no target yet (discovery pending).
    connecting,
    handshaking,
    pairing_required,  // Phone: the SoC does not know us; enter its code.
    connected,
    retry_wait,        // Phone: reconnecting after a failure.
};

const char* to_string(LinkState state) noexcept;

struct LinkConfig {
    LinkRole role = LinkRole::phone;
    std::string device_id;    // Stable, unique per device.
    std::string device_name;  // Shown to the peer.
    // SoC: port to listen on (0 picks one). Phone: target, may be set later.
    std::string host;
    std::uint16_t port = kDefaultPort;
    IPairingStore* pairings = nullptr;  // Required; outlives the endpoint.
    // SoC: the code to show (empty generates a random 6-digit one).
    // Phone: the code the user entered, used once.
    std::string pair_code;
    std::uint32_t heartbeat_ms = 3000;
    std::uint32_t peer_timeout_ms = 10000;
    std::uint32_t handshake_timeout_ms = 8000;
    std::uint32_t retry_min_ms = 500;
    std::uint32_t retry_max_ms = 8000;
    std::function<void()> on_activity;
};

struct LinkStatus {
    LinkState state = LinkState::stopped;
    std::string peer_id;
    std::string peer_name;
    // Why the last connection ended or failed (Chinese, for the UI).
    std::string detail;
    std::uint16_t port = 0;  // SoC: the bound port.
    std::string pair_code;   // SoC: the code to show.
    std::string host;        // Phone: the current target.
};

struct LinkMessage {
    std::string type;
    std::string json;  // The whole frame.
};

class LinkEndpoint {
public:
    explicit LinkEndpoint(LinkConfig config);
    ~LinkEndpoint();
    LinkEndpoint(const LinkEndpoint&) = delete;
    LinkEndpoint& operator=(const LinkEndpoint&) = delete;

    bool start(std::string& error);
    void stop();

    // Queues one JSON object (must have a "type") for the connected peer.
    // False when not connected or the send buffer is full.
    bool send(const std::string& frame_json);
    bool receive(LinkMessage& message);
    LinkStatus status() const;
    bool connected() const;

    // Phone: change the target (reconnects); empty host goes idle.
    void set_target(const std::string& host, std::uint16_t port);
    // Phone: pair with this code on the next attempt, which starts now.
    void set_pair_code(const std::string& code);
    // Drops the connection and the pairing with that peer.
    void forget(const std::string& peer_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace agent::link
