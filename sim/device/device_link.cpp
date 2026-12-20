#include "device_link.hpp"

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace agent::device {

FrameStream::FrameStream(std::size_t capacity) : capacity_(capacity) {}

void FrameStream::feed(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr) return;
    for (std::size_t i = 0; i < size; ++i) {
        if (size_ == sizeof(buffer_)) {
            // A stream that never yielded a valid frame: drop the oldest byte
            // so resync can move on.
            std::memmove(buffer_, buffer_ + 1, size_ - 1);
            --size_;
            ++crc_errors_;
        }
        buffer_[size_++] = data[i];
    }
    drain();
}

void FrameStream::drain() {
    while (size_ > 0) {
        // Find the start marker; anything before it is noise.
        std::size_t start = 0;
        while (start < size_ && buffer_[start] != 0xA5) ++start;
        if (start > 0) {
            std::memmove(buffer_, buffer_ + start, size_ - start);
            size_ -= start;
        }
        if (size_ < 3) return;
        const std::size_t payload = buffer_[2];
        const std::size_t total = 3 + payload + 2;
        if (payload < 11 || total > capacity_) {
            // Not a frame header; skip this 0xA5 and resync.
            std::memmove(buffer_, buffer_ + 1, size_ - 1);
            --size_;
            ++crc_errors_;
            continue;
        }
        if (size_ < total) return;
        IpcMessage message;
        if (glasses::decode_ipc(buffer_, total, message)) {
            ready_.push_back(message);
            ++frames_;
        } else {
            // Bad CRC or invalid payload: count it and resync after this byte.
            ++crc_errors_;
            std::memmove(buffer_, buffer_ + 1, size_ - 1);
            --size_;
            continue;
        }
        std::memmove(buffer_, buffer_ + total, size_ - total);
        size_ -= total;
    }
}

bool FrameStream::next(IpcMessage& message) {
    if (ready_.empty()) return false;
    message = ready_.front();
    ready_.pop_front();
    return true;
}

FdEndpoint::FdEndpoint(int fd, std::size_t capacity) : fd_(fd), stream_(capacity) {}

FdEndpoint::~FdEndpoint() { close(); }

void FdEndpoint::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool FdEndpoint::send(const IpcMessage& message) {
    if (fd_ < 0) return false;
    std::uint8_t buffer[kIpcMaxFrame];
    const std::size_t size = glasses::encode_ipc(message, buffer, sizeof(buffer));
    if (size == 0) return false;
    std::size_t sent = 0;
    while (sent < size) {
        const ssize_t n = ::write(fd_, buffer + sent, size - sent);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd p{fd_, POLLOUT, 0};
            if (::poll(&p, 1, 100) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool FdEndpoint::receive(IpcMessage& message) { return receive(message, 0); }

bool FdEndpoint::receive(IpcMessage& message, int timeout_ms) {
    if (stream_.next(message)) return true;
    if (fd_ < 0) return false;
    // Wait for at least one chunk, then drain whatever is readable without
    // blocking again (one recv per readable wakeup).
    pollfd p{fd_, POLLIN, 0};
    const int ready = ::poll(&p, 1, timeout_ms);
    if (ready <= 0) return false;
    if ((p.revents & (POLLIN | POLLHUP | POLLERR)) == 0) return false;
    std::uint8_t chunk[256];
    for (;;) {
        const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), MSG_DONTWAIT);
        if (n > 0) {
            stream_.feed(chunk, static_cast<std::size_t>(n));
            if (stream_.next(message)) {
                // The rest of the chunk stays buffered in the stream.
                return true;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        // Peer closed: treat like no more data.
        close();
        break;
    }
    return stream_.next(message);
}

int listen_unix(const char* path, bool& ok) {
    ok = false;
    if (path == nullptr) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof(addr.sun_path)) return -1;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    ::unlink(path);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 1) != 0) {
        ::close(fd);
        return -1;
    }
    ok = true;
    return fd;
}

int connect_unix(const char* path, bool& ok) {
    ok = false;
    if (path == nullptr) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof(addr.sun_path)) return -1;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    ok = true;
    return fd;
}

int connect_or_listen(int listen_fd) {
    if (listen_fd < 0) return -1;
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    ::close(listen_fd);
    return fd;
}

void MemoryLink::pair(MemoryLink& a, MemoryLink& b) {
    auto state = std::make_shared<State>();
    a = MemoryLink(state, true);
    b = MemoryLink(state, false);
}

bool MemoryLink::send(const IpcMessage& message) {
    if (!state_->connected) {
        ++state_->dropped;
        return false;
    }
    if (is_a_) {
        state_->to_b.push_back(message);
    } else {
        state_->to_a.push_back(message);
    }
    return true;
}

bool MemoryLink::receive(IpcMessage& message) {
    std::deque<IpcMessage>& inbox = is_a_ ? state_->to_a : state_->to_b;
    if (inbox.empty()) return false;
    message = inbox.front();
    inbox.pop_front();
    return true;
}

}  // namespace agent::device
