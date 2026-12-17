#include "app_ipc.hpp"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <memory>

#if defined(__linux__)
#include <linux/memfd.h>
#endif

// memfd_create is declared in <sys/mman.h> with _GNU_SOURCE (which the build
// sets); the ring is Linux-only, and a port without it reports the failure
// rather than silently returning an unusable ring.

namespace agent::glasses::appipc {
namespace {

void put_u16(std::uint8_t* out, std::uint16_t v) {
    out[0] = static_cast<std::uint8_t>(v & 0xFF);
    out[1] = static_cast<std::uint8_t>(v >> 8);
}
void put_u32(std::uint8_t* out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
void put_u64(void* out, std::uint64_t v) { std::memcpy(out, &v, sizeof(v)); }
std::uint16_t get_u16(const std::uint8_t* in) {
    return static_cast<std::uint16_t>(in[0] | (in[1] << 8));
}
std::uint32_t get_u32(const std::uint8_t* in) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(in[i]) << (8 * i);
    return v;
}
std::uint64_t get_u64(const void* in) {
    std::uint64_t v = 0;
    std::memcpy(&v, in, sizeof(v));
    return v;
}

// The ring header: write_seq, slot_count, slot_bytes, then slot_seq[].
constexpr std::size_t kRingHeaderBytes = 16;

}  // namespace

// ------------------------------------------------------------------ framing

bool encode_header(const Header& header, std::uint8_t out[kHeaderBytes]) noexcept {
    put_u32(out, header.length);
    put_u16(out + 4, static_cast<std::uint16_t>(header.type));
    put_u16(out + 6, header.flags);
    return true;
}

bool decode_header(const std::uint8_t* data, std::size_t size, Header& header) noexcept {
    if (data == nullptr || size < kHeaderBytes) return false;
    header.length = get_u32(data);
    header.type = static_cast<MsgType>(get_u16(data + 4));
    header.flags = get_u16(data + 6);
    return true;
}

bool encode_frame(const Frame& frame, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    const bool binary = !frame.binary.empty();
    std::size_t length = frame.json.size();
    if (length + (binary ? 1 : 0) > 0xFFFFFFFFu) {
        error = "message is over the 32-bit length field";
        return false;
    }
    if (binary) length += 1 + frame.binary.size();
    if (length > kAppMsgCap) {
        error = "message is " + std::to_string(length) + " bytes, cap " + std::to_string(kAppMsgCap);
        return false;
    }
    Header header;
    header.length = static_cast<std::uint32_t>(length);
    header.type = frame.type;
    header.flags = frame.flags | (binary ? std::uint16_t{kFlagBinary} : std::uint16_t{0});
    out.resize(kHeaderBytes + length);
    encode_header(header, out.data());
    std::memcpy(out.data() + kHeaderBytes, frame.json.data(), frame.json.size());
    if (binary) {
        out[kHeaderBytes + frame.json.size()] = 0;
        std::memcpy(out.data() + kHeaderBytes + frame.json.size() + 1, frame.binary.data(),
                    frame.binary.size());
    }
    return true;
}

bool decode_frame(const std::uint8_t* data, std::size_t size, Frame& frame, std::string& error) {
    frame = Frame{};
    Header header;
    if (!decode_header(data, size, header)) {
        error = "message is shorter than its header";
        return false;
    }
    if (header.length > kAppMsgCap) {
        error = "message claims " + std::to_string(header.length) + " bytes, cap " +
                std::to_string(kAppMsgCap);
        return false;
    }
    if (size < kHeaderBytes || header.length != size - kHeaderBytes) {
        error = "message length " + std::to_string(header.length) + " does not match its frame";
        return false;
    }
    frame.type = header.type;
    frame.flags = header.flags;
    const std::uint8_t* payload = data + kHeaderBytes;
    const std::size_t payload_size = header.length;
    if ((header.flags & kFlagBinary) != 0) {
        // The JSON text ends at the first NUL; the rest is the binary tail.
        const void* nul = std::memchr(payload, 0, payload_size);
        if (nul == nullptr) {
            error = "message is flagged binary but has no separator";
            return false;
        }
        const auto split = static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul) - payload);
        frame.json.assign(reinterpret_cast<const char*>(payload), split);
        frame.binary.assign(payload + split + 1, payload + payload_size);
    } else {
        frame.json.assign(reinterpret_cast<const char*>(payload), payload_size);
    }
    return true;
}

// ------------------------------------------------------------------ channel

bool Channel::pair(Channel& host_side, Channel& app_side, std::string& error) {
    int fds[2] = {-1, -1};
    // SOCK_SEQPACKET keeps message boundaries (no framing of our own) and
    // SOCK_CLOEXEC so a child that execs without being handed the channel does
    // not inherit a stray endpoint.
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0) {
        error = std::string("socketpair: ") + std::strerror(errno);
        return false;
    }
    host_side.close();
    app_side.close();
    host_side.fd_ = fds[0];
    app_side.fd_ = fds[1];
    return true;
}

Channel::~Channel() { close(); }

Channel::Channel(Channel&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }

Channel& Channel::operator=(Channel&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

void Channel::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

int Channel::release() {
    const int fd = fd_;
    fd_ = -1;
    return fd;
}

bool Channel::send(const Frame& frame, std::string& error) {
    if (!valid()) {
        error = "channel is closed";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!encode_frame(frame, bytes, error)) return false;
    ssize_t n = 0;
    do {
        // MSG_NOSIGNAL: a dead peer must surface as EPIPE, not kill the host.
        n = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        error = std::string("send: ") + std::strerror(errno);
        return false;
    }
    return true;
}

bool Channel::request_peer_credentials(std::string& error) {
    if (!valid()) {
        error = "channel is closed";
        return false;
    }
    const int one = 1;
    if (::setsockopt(fd_, SOL_SOCKET, SO_PASSCRED, &one, sizeof(one)) != 0) {
        error = std::string("SO_PASSCRED: ") + std::strerror(errno);
        return false;
    }
    return true;
}

bool Channel::recv(Frame& frame, int timeout_ms, std::string& error) {
    timed_out_ = false;
    peer_pid_ = 0;
    if (!valid()) {
        error = "channel is closed";
        return false;
    }
    // Poll for readability with a deadline: the host must never block on an
    // app that stopped reading (docs/app-host.md §7.1, callback_ms).
    fd_set read;
    FD_ZERO(&read);
    FD_SET(fd_, &read);
    timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int ready = 0;
    do {
        ready = ::select(fd_ + 1, &read, nullptr, nullptr, timeout_ms < 0 ? nullptr : &tv);
    } while (ready < 0 && errno == EINTR);
    if (ready == 0) {
        timed_out_ = true;
        error = "timed out after " + std::to_string(timeout_ms) + " ms";
        return false;
    }
    if (ready < 0) {
        error = std::string("select: ") + std::strerror(errno);
        return false;
    }
    std::vector<std::uint8_t> bytes(kHeaderBytes + kAppMsgCap);
    iovec iov;
    iov.iov_base = bytes.data();
    iov.iov_len = bytes.size();
    // Room for the credentials control message, when SO_PASSCRED is on.
    std::uint8_t control[CMSG_SPACE(sizeof(ucred))] = {};
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t n = 0;
    do {
        // MSG_TRUNC: a message over our buffer is reported at its real length
        // (and refused below), rather than silently shortened.
        n = ::recvmsg(fd_, &msg, MSG_TRUNC);
    } while (n < 0 && errno == EINTR);
    if (n == 0) {
        error = "peer closed the channel";
        return false;
    }
    if (n < 0) {
        error = std::string("recv: ") + std::strerror(errno);
        return false;
    }
    // The sender's pid, from the kernel, not from the message.
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) {
            ucred cred {};
            std::memcpy(&cred, CMSG_DATA(c), sizeof(cred));
            peer_pid_ = cred.pid;
        }
    }
    if (static_cast<std::size_t>(n) > bytes.size()) {
        error = "message is " + std::to_string(n) + " bytes, over the " +
                std::to_string(bytes.size()) + "-byte buffer";
        return false;
    }
    return decode_frame(bytes.data(), static_cast<std::size_t>(n), frame, error);
}

// ----------------------------------------------------------------- payloads

void append_string_raw(std::string& out, const std::string& value) {
    json::append_string(out, value);
}

void append_member(std::string& out, const char* key, const std::string& value) {
    out += ',';
    json::append_string(out, key);
    out += ':';
    json::append_string(out, value);
}

void append_number(std::string& out, const char* key, double value) {
    out += ',';
    json::append_string(out, key);
    out += ':';
    if (std::isfinite(value)) {
        if (value == std::floor(value) && std::fabs(value) < 1e15) {
            out += std::to_string(static_cast<long long>(value));
        } else {
            out += std::to_string(value);
        }
    } else {
        out += '0';  // JSON has no NaN/inf; a broken number is not worth a frame
    }
}

void append_bool(std::string& out, const char* key, bool value) {
    out += ',';
    json::append_string(out, key);
    out += value ? ":true" : ":false";
}

std::string call_payload(std::uint32_t seq, const std::string& op, const std::string& extra) {
    std::string out = "{\"seq\":";
    out += std::to_string(seq);
    append_member(out, "op", op);
    out += extra;
    out += '}';
    return out;
}

std::string reply_payload(std::uint32_t seq, bool ok, const std::string& extra) {
    std::string out = "{\"seq\":";
    out += std::to_string(seq);
    out += ok ? ",\"ok\":true" : ",\"ok\":false";
    out += extra;
    out += '}';
    return out;
}

bool parse_message(const Frame& frame, Message& message) {
    message = Message{};
    message.frame = frame;
    if (!json::parse(std::string(frame.json), message.root, message.error)) {
        message.parsed = false;
        return false;
    }
    if (message.root.kind != json::Value::Kind::object) {
        message.error = "message is not a JSON object";
        return false;
    }
    message.parsed = true;
    return true;
}

double Message::number(const char* key, double fallback) const {
    if (!parsed) return fallback;
    const json::Value* v = root.get(key);
    return v != nullptr && v->kind == json::Value::Kind::number ? v->number : fallback;
}

bool Message::boolean(const char* key, bool fallback) const {
    if (!parsed) return fallback;
    const json::Value* v = root.get(key);
    return v != nullptr && v->kind == json::Value::Kind::boolean ? v->boolean : fallback;
}

std::string Message::text(const char* key, const std::string& fallback) const {
    if (!parsed) return fallback;
    const json::Value* v = root.get(key);
    return v != nullptr && v->kind == json::Value::Kind::string ? v->string : fallback;
}

bool Message::has(const char* key) const { return parsed && root.get(key) != nullptr; }

std::uint32_t Message::seq() const {
    return static_cast<std::uint32_t>(number("seq", 0));
}

std::string Message::op() const { return text("op"); }

// --------------------------------------------------------------------- ring

std::size_t SharedRing::Geometry::mapping_bytes() const {
    return kRingHeaderBytes + static_cast<std::size_t>(slot_count) * sizeof(std::uint64_t) +
           static_cast<std::size_t>(slot_count) * slot_bytes;
}

SharedRing::~SharedRing() { reset(); }

SharedRing::SharedRing(SharedRing&& other) noexcept
    : base_(other.base_),
      bytes_(other.bytes_),
      fd_(other.fd_),
      geometry_(other.geometry_),
      writable_(other.writable_),
      consumed_(other.consumed_) {
    other.base_ = nullptr;
    other.bytes_ = 0;
    other.fd_ = -1;
    other.consumed_ = 0;
}

SharedRing& SharedRing::operator=(SharedRing&& other) noexcept {
    if (this != &other) {
        reset();
        base_ = other.base_;
        bytes_ = other.bytes_;
        fd_ = other.fd_;
        geometry_ = other.geometry_;
        writable_ = other.writable_;
        consumed_ = other.consumed_;
        other.base_ = nullptr;
        other.bytes_ = 0;
        other.fd_ = -1;
        other.consumed_ = 0;
    }
    return *this;
}

void SharedRing::reset() {
    if (base_ != nullptr) ::munmap(base_, bytes_);
    if (fd_ >= 0) ::close(fd_);
    base_ = nullptr;
    bytes_ = 0;
    fd_ = -1;
    consumed_ = 0;
}

bool SharedRing::create(const Geometry& geometry, std::string& error) {
    reset();
    if (geometry.slot_count == 0 || geometry.slot_bytes == 0) {
        error = "a ring needs at least one slot with bytes in it";
        return false;
    }
    const std::size_t bytes = geometry.mapping_bytes();
    // memfd_create: an anonymous file, no path, nothing to clean up, and it can
    // be handed to a child as an fd (docs/app-host.md §5.3). Note this does not
    // use SCM_RIGHTS: the child gets the fd by inheritance at fork/exec.
    int fd = ::memfd_create("wanyi-app-ring", MFD_CLOEXEC);
    if (fd < 0) {
        error = std::string("memfd_create: ") + std::strerror(errno);
        return false;
    }
    if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        error = std::string("ftruncate: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }
    void* base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        error = std::string("mmap: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }
    base_ = base;
    bytes_ = bytes;
    fd_ = fd;
    geometry_ = geometry;
    writable_ = true;
    // The header is u64 write_seq at 0, then u32 slot_count at 8 and u32
    // slot_bytes at 12 (app_ipc.hpp). The offsets are the layout, not a detail:
    // writing slot_count at 4 puts it in the *upper half of write_seq*, and a
    // fresh ring then reads as "2^33 frames published" -- the app takes a slot
    // of zeroes for a picture.
    std::memset(base_, 0, kRingHeaderBytes);
    put_u32(static_cast<std::uint8_t*>(base_) + 8, geometry.slot_count);
    put_u32(static_cast<std::uint8_t*>(base_) + 12, geometry.slot_bytes);
    return true;
}

bool SharedRing::attach(int fd, const Geometry& geometry, bool writable, std::string& error) {
    reset();
    if (fd < 0) {
        error = "no ring fd was inherited";
        return false;
    }
    const std::size_t bytes = geometry.mapping_bytes();
    void* base = ::mmap(nullptr, bytes, writable ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_SHARED,
                        fd, 0);
    if (base == MAP_FAILED) {
        error = std::string("mmap: ") + std::strerror(errno);
        return false;
    }
    base_ = base;
    bytes_ = bytes;
    fd_ = fd;
    geometry_ = geometry;
    writable_ = writable;
    return true;
}

std::uint64_t SharedRing::published_seq() const {
    if (base_ == nullptr) return 0;
    return get_u64(base_);
}

void SharedRing::zero() {
    if (base_ == nullptr) return;
    std::memset(base_, 0, bytes_);
    std::atomic_thread_fence(std::memory_order_release);
}

bool SharedRing::write(const void* data, std::size_t size) {
    if (base_ == nullptr || !writable_) return false;
    if (size > geometry_.slot_bytes) return false;  // never truncate
    auto* base = static_cast<std::uint8_t*>(base_);
    auto* slot_seq = reinterpret_cast<std::uint64_t*>(base + kRingHeaderBytes);
    // Slot chosen by the write counter: successive writes rotate.
    const std::uint64_t written = get_u64(base);
    const std::uint32_t slot = static_cast<std::uint32_t>(written % geometry_.slot_count);
    std::uint8_t* slot_data = base + kRingHeaderBytes +
                              static_cast<std::size_t>(geometry_.slot_count) * sizeof(std::uint64_t) +
                              static_cast<std::size_t>(slot) * geometry_.slot_bytes;
    std::memcpy(slot_data, data, size);
    // Publish: the slot's seq, then the ring's write_seq -- a reader that sees
    // the new write_seq has seen the pixels.
    const std::uint64_t seq = written + 1;
    slot_seq[slot] = seq;
    std::atomic_thread_fence(std::memory_order_release);
    put_u64(base, seq);
    return true;
}

const std::uint8_t* SharedRing::read(std::size_t& size) {
    size = 0;
    if (base_ == nullptr) return nullptr;
    auto* base = static_cast<std::uint8_t*>(base_);
    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint64_t written = get_u64(base);
    if (written <= consumed_) return nullptr;
    const std::uint32_t slot = static_cast<std::uint32_t>((written - 1) % geometry_.slot_count);
    consumed_ = written;
    size = geometry_.slot_bytes;
    return base + kRingHeaderBytes +
           static_cast<std::size_t>(geometry_.slot_count) * sizeof(std::uint64_t) +
           static_cast<std::size_t>(slot) * geometry_.slot_bytes;
}

}  // namespace agent::glasses::appipc
