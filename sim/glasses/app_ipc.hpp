#pragma once

// The app host's IPC (docs/app-host.md §5): the frames an app and the host
// exchange once they are separate processes.
//
//   u32 length | u16 type | u16 flags | payload[length]
//
// The payload is JSON (mini_json), with an optional binary tail: the sender
// puts a NUL between the two, so a card's bytes or a 4 KiB state blob do not
// have to be escaped into a string. A message is at most kAppMsgCap bytes;
// anything larger (a camera frame, a card bitmap ring) travels through a
// memfd instead (§5.3, §5.4), and the control plane only carries its slot.
//
// Why JSON here and a binary layout for cards: the control plane is small,
// read by a human in a log, and it changes as the capability set grows; the
// card is a hot path with pixels in it and is the same bounded format whether
// the app is a process or a dlopen'd library (card_frame.hpp). That split is
// the design's, not an accident.
//
// This header is part of the app-facing SDK (include/glasses/app.hpp includes
// it): the client shim that runs inside the app process uses exactly the
// frames the host writes, so the two can never disagree about the wire.

#include "hud_ui.hpp"
#include "mini_json.hpp"
#include "sim_types.hpp"

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace agent::glasses::appipc {

namespace json = agent::claude::json;

// A control message. The doc's names: hello/ready/call/reply/event/error.
enum class MsgType : std::uint16_t {
    hello = 1,  // host -> app: protocol, session, the grant
    ready = 2,  // app -> host: it loaded and is running
    call = 3,   // either way: a request, expect a reply with the same seq
    reply = 4,  // either way: the answer to a call
    event = 5,  // host -> app: something happened outside a call (a reply)
    error = 6,  // either way: a protocol/transport failure
    bye = 7,    // either way: orderly shutdown (the app is being evicted)
};

enum : std::uint16_t {
    kFlagOneway = 1u << 0,  // no reply will come
    kFlagBinary = 1u << 1,  // the payload has a NUL followed by raw bytes
};

// A control message's ceiling. Bigger data goes through a ring.
constexpr std::size_t kAppMsgCap = 64u * 1024u;
constexpr std::size_t kHeaderBytes = 8;

// The wire header, in the order it is written.
struct Header {
    std::uint32_t length = 0;
    MsgType type = MsgType::call;
    std::uint16_t flags = 0;
};

bool encode_header(const Header& header, std::uint8_t out[kHeaderBytes]) noexcept;
bool decode_header(const std::uint8_t* data, std::size_t size, Header& header) noexcept;

// One framed message as it goes on the wire (header + payload), so a test can
// round-trip it without a socket.
struct Frame {
    MsgType type = MsgType::call;
    std::uint16_t flags = 0;
    std::string json;
    std::vector<std::uint8_t> binary;
};

bool encode_frame(const Frame& frame, std::vector<std::uint8_t>& out, std::string& error);
bool decode_frame(const std::uint8_t* data, std::size_t size, Frame& frame, std::string& error);

// A SOCK_SEQPACKET channel (docs/app-host.md §5.1). Each send/recv is one
// message; the kernel keeps the boundaries. Reads have a deadline so a hung
// app cannot hang the host: the doc's callback budget (§7.1).
class Channel {
public:
    Channel() = default;
    explicit Channel(int fd) : fd_(fd) {}
    ~Channel();
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel(Channel&& other) noexcept;
    Channel& operator=(Channel&& other) noexcept;

    // A private pair of connected endpoints (socketpair); no path, no
    // permissions to get wrong.
    static bool pair(Channel& host_side, Channel& app_side, std::string& error);

    bool valid() const { return fd_ >= 0; }
    int fd() const { return fd_; }

    // One message each way. False on a closed peer or a timeout (check
    // timed_out() to tell them apart) -- a caller must never block forever on
    // an app that stopped reading.
    bool send(const Frame& frame, std::string& error);
    bool recv(Frame& frame, int timeout_ms, std::string& error);
    bool timed_out() const { return timed_out_; }

    // Asks the kernel to attach the sender's credentials to each message
    // (SO_PASSCRED). This is the only trustworthy identity on a socketpair: the
    // peer pid from SO_PEERCRED is whoever created the pair -- the host itself
    // -- and the app's self-description is worth nothing (docs/app-host.md
    // §5.1). After a recv(), peer_pid() is the pid that actually sent it (0 when
    // the kernel did not say).
    bool request_peer_credentials(std::string& error);
    pid_t peer_pid() const { return peer_pid_; }

    void close();
    // Take the fd and give up ownership (for handing it to a child).
    int release();

private:
    int fd_ = -1;
    bool timed_out_ = false;
    pid_t peer_pid_ = 0;
};

// ---------------------------------------------------------------- payloads

// Builds a call frame: {"seq":N,"op":"...", ...fields}. `body` is a writer
// that appends already-serialized JSON members (including the leading comma),
// so each op spells out only its own fields.
std::string call_payload(std::uint32_t seq, const std::string& op, const std::string& extra = {});

// The same for a reply: {"seq":N,"ok":true, ...}.
std::string reply_payload(std::uint32_t seq, bool ok, const std::string& extra = {});

// Appends a JSON string member: `,"name":"value"` (escaped).
void append_member(std::string& out, const char* key, const std::string& value);
// Appends a bare JSON string (quoted and escaped), for building arrays.
void append_string_raw(std::string& out, const std::string& value);
void append_number(std::string& out, const char* key, double value);
void append_bool(std::string& out, const char* key, bool value);

// A parsed message: the JSON payload plus the binary tail (empty when absent).
struct Message {
    Frame frame;
    // Parsed once. A parse error is a protocol error, not a silent default:
    // `parsed` is false and `error` says why.
    json::Value root;
    bool parsed = false;
    std::string error;

    double number(const char* key, double fallback = 0) const;
    bool boolean(const char* key, bool fallback = false) const;
    std::string text(const char* key, const std::string& fallback = {}) const;
    bool has(const char* key) const;
    std::uint32_t seq() const;
    std::string op() const;
};

bool parse_message(const Frame& frame, Message& message);

// ------------------------------------------------------------- shared rings

// A single-producer/single-consumer ring of fixed-size slots in shared memory
// (docs/app-host.md §5.3, §5.4). The host owns the producer for the camera
// ring and the consumer for the card ring; the app is the mirror image.
//
// Header, at the start of the mapping:
//   u64 write_seq | u32 slot_count | u32 slot_bytes | u64 slot_seq[slot_count]
//
// A writer fills a slot, then publishes it by bumping that slot's seq and
// write_seq (release); a reader takes the highest seq and never reads a slot
// whose seq it has already consumed.
class SharedRing {
public:
    struct Geometry {
        std::uint32_t slot_count = 2;
        std::uint32_t slot_bytes = 0;
        std::size_t mapping_bytes() const;
    };

    SharedRing() = default;
    ~SharedRing();
    SharedRing(const SharedRing&) = delete;
    SharedRing& operator=(const SharedRing&) = delete;
    SharedRing(SharedRing&& other) noexcept;
    SharedRing& operator=(SharedRing&& other) noexcept;

    // Creates the memfd and maps it read-write (the producer's side).
    bool create(const Geometry& geometry, std::string& error);
    // Maps an existing fd. `writable` is false for the app's view of the
    // camera ring and true for the card ring.
    bool attach(int fd, const Geometry& geometry, bool writable, std::string& error);

    int fd() const { return fd_; }
    bool valid() const { return base_ != nullptr; }
    const Geometry& geometry() const { return geometry_; }

    // Producer: copies `size` bytes into a free slot and publishes it. False
    // when size exceeds a slot (never truncates) or the ring is unavailable.
    bool write(const void* data, std::size_t size);
    // Consumer: the newest published slot this reader has not consumed yet,
    // or null. The pointer is valid until the next read().
    const std::uint8_t* read(std::size_t& size);

    void reset();
    // Zeroes the whole mapping (header included): the reader then sees
    // write_seq == 0 and gets nothing, and no old pixels remain in a shared
    // mapping after focus loss or revocation (docs/app-host.md §4.6, §6.5).
    void zero();
    // The producer's publish counter (0 when nothing has been written since
    // create/zero). Lets a host test observe that focus loss zeroed the ring.
    std::uint64_t published_seq() const;

private:
    void* base_ = nullptr;
    std::size_t bytes_ = 0;
    int fd_ = -1;
    Geometry geometry_;
    bool writable_ = false;
    std::uint64_t consumed_ = 0;
};

}  // namespace agent::glasses::appipc
