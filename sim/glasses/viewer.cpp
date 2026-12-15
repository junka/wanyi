#include "viewer.hpp"

#include "jpeg.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace agent::glasses {
namespace {

bool send_all(int fd, const char* data, std::size_t size) {
    while (size > 0) {
#ifdef MSG_NOSIGNAL
        const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
#else
        const ssize_t n = ::send(fd, data, size, 0);
#endif
        if (n <= 0) {
            return false;
        }
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

bool send_all(int fd, const std::string& text) { return send_all(fd, text.data(), text.size()); }

// Every socket the viewer and its connections own is close-on-exec, so a
// child process (ffmpeg for the camera's video, llama-server) never inherits
// them and keeps the viewer's port bound after the simulator exits.
void close_on_exec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

// True once the peer closed its end: a stream connection that produced no
// data for a while still has to notice a page that went away.
bool peer_closed(int fd) {
    char byte = 0;
    const ssize_t n = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

// True when objects/arrays/strings balance. A status snapshot is assembled by
// hand in the app (fixed buffers, optional sections), and one missing or
// extra brace silently blanks the whole page, so it is checked before it is
// published: a malformed snapshot is dropped and reported instead.
bool json_balanced(const std::string& text) {
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : text) {
        if (escaped) {
            escaped = false;
            continue;
        }
        if (in_string) {
            if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        switch (c) {
            case '"': in_string = true; break;
            case '{':
            case '[': ++depth; break;
            case '}':
            case ']':
                if (--depth < 0) return false;
                break;
            default: break;
        }
    }
    return depth == 0 && !in_string;
}

}  // namespace

struct Viewer::State {
    // Pictures kept for readers to fall back on; beyond this the oldest go
    // and a slow reader is skipped forward to a keyframe.
    static constexpr std::size_t kMaxVideoQueue = 120;

    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> stopping{false};
    int listen_fd = -1;
    std::uint16_t port = 0;
    std::thread acceptor;
    std::set<int> clients;

    struct Stream {
        std::uint64_t version = 0;
        std::string jpeg;
    };
    std::map<std::string, Stream> streams;
    struct AccessUnit {
        std::uint64_t seq = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
        bool key = false;
    };
    std::deque<AccessUnit> video;
    std::uint64_t video_seq = 0;
    std::atomic<int> video_readers{0};
    std::deque<std::pair<std::uint64_t, std::string>> events;  // (seq, json)
    std::uint64_t event_seq = 0;
    std::string state_json;
    std::uint64_t state_version = 0;
    std::deque<std::string> commands;

    void serve(int fd);
    void stream_frames(int fd, const std::string& name);
    void stream_video(int fd);
    void stream_events(int fd);
};

void Viewer::State::stream_video(int fd) {
    // Counted while connected: the app skips encoding when nobody reads it.
    ++video_readers;
    struct Leave {
        std::atomic<int>& n;
        ~Leave() { --n; }
    } leave{video_readers};
    // No length: the body runs until the connection closes, and the page
    // reads it as one continuous Annex-B stream.
    if (!send_all(fd, "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n"
                      "Content-Type: video/h264\r\n\r\n")) {
        return;
    }
    std::uint64_t next = 0;
    bool waiting_for_key = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        // Start at the newest keyframe the queue holds; a page that connects
        // between keyframes waits for the next one instead of receiving
        // undecodable pictures from the middle of a GOP.
        next = video_seq + 1;
        waiting_for_key = true;
        for (auto it = video.rbegin(); it != video.rend(); ++it) {
            if (it->key) {
                next = it->seq;
                waiting_for_key = false;
                break;
            }
        }
    }
    while (!stopping) {
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait_for(lock, std::chrono::milliseconds(500), [&] {
                return stopping || video_seq >= next;
            });
            if (stopping) {
                return;
            }
            if (video.empty() || video_seq < next) {
                // Nothing new for this reader: also notice a page that closed
                // between frames, so the app stops encoding for it.
                lock.unlock();
                if (peer_closed(fd)) return;
                continue;
            }
            if (next < video.front().seq) {
                // Fell behind: resume at the newest keyframe in the queue.
                next = video.front().seq;
                waiting_for_key = true;
                for (const AccessUnit& au : video) {
                    if (au.key) next = au.seq;
                    waiting_for_key = !au.key;
                }
            }
            if (waiting_for_key) {
                if (!video[static_cast<std::size_t>(next - video.front().seq)].key) {
                    ++next;
                    continue;
                }
                waiting_for_key = false;
            }
            const std::size_t index = static_cast<std::size_t>(next - video.front().seq);
            if (index < video.size()) {
                bytes = video[index].bytes;
                ++next;
            }
        }
        if (bytes != nullptr &&
            !send_all(fd, reinterpret_cast<const char*>(bytes->data()), bytes->size())) {
            return;
        }
    }
}

void Viewer::State::stream_frames(int fd, const std::string& name) {
    if (!send_all(fd, "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n"
                      "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n")) {
        return;
    }
    // Send the newest frame at once, then one per change: a page that connects
    // while the picture is static (a game on pause) must still see it.
    std::uint64_t seen = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = streams.find(name);
        if (it != streams.end() && !it->second.jpeg.empty()) {
            const std::string header = "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                                       std::to_string(it->second.jpeg.size()) + "\r\n\r\n";
            if (!send_all(fd, header) || !send_all(fd, it->second.jpeg) || !send_all(fd, "\r\n")) {
                return;
            }
            seen = it->second.version;
        }
    }
    while (!stopping) {
        std::string jpeg;
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait_for(lock, std::chrono::milliseconds(500), [&] {
                return stopping || streams[name].version != seen;
            });
            if (stopping) {
                return;
            }
            Stream& stream = streams[name];
            if (stream.version == seen) {
                continue;
            }
            seen = stream.version;
            jpeg = stream.jpeg;
        }
        const std::string header = "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                                   std::to_string(jpeg.size()) + "\r\n\r\n";
        if (!send_all(fd, header) || !send_all(fd, jpeg) || !send_all(fd, "\r\n")) {
            return;
        }
    }
}

void Viewer::State::stream_events(int fd) {
    if (!send_all(fd, "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n"
                      "Content-Type: text/event-stream; charset=utf-8\r\n\r\n")) {
        return;
    }
    std::uint64_t seen = 0;
    std::uint64_t seen_state = 0;
    {
        // Replay the recent history so a fresh page has context.
        std::lock_guard<std::mutex> lock(mutex);
        if (!events.empty()) {
            seen = events.front().first - 1;
        }
    }
    while (!stopping) {
        std::string batch;
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait_for(lock, std::chrono::milliseconds(1000), [&] {
                return stopping || event_seq != seen || state_version != seen_state;
            });
            if (stopping) {
                return;
            }
            for (const auto& event : events) {
                if (event.first > seen) {
                    batch += "data: " + event.second + "\n\n";
                }
            }
            seen = event_seq;
            if (state_version != seen_state && !state_json.empty()) {
                batch += "data: " + state_json + "\n\n";
                seen_state = state_version;
            }
        }
        if (batch.empty()) {
            batch = ": keepalive\n\n";
        }
        if (!send_all(fd, batch)) {
            return;
        }
    }
}

void Viewer::State::serve(int fd) {
    std::string request;
    char buffer[4096];
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos && request.size() < 65536) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) {
            return;
        }
        request.append(buffer, static_cast<std::size_t>(n));
        header_end = request.find("\r\n\r\n");
    }
    if (header_end == std::string::npos) {
        return;
    }
    const std::size_t space1 = request.find(' ');
    const std::size_t space2 = request.find(' ', space1 + 1);
    const std::string method = request.substr(0, space1);
    // The path without its query string: the page appends a cache-buster to
    // every stream and frame URL (?v=3, ?1755…), and that must not become part
    // of the stream's name -- "/stream/oled?1755" used to look up a stream
    // called "oled?1755", find nothing, and leave the display blank.
    std::string path = request.substr(space1 + 1, space2 - space1 - 1);
    if (const std::size_t query = path.find('?'); query != std::string::npos) path.resize(query);

    if (method == "GET" && path == "/") {
        const std::string page = viewer_page();
        send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
                         std::to_string(page.size()) + "\r\n\r\n" + page);
        return;
    }
    if (method == "GET" && path.compare(0, 7, "/frame/") == 0) {
        // The newest JPEG of a stream: /frame/camera.jpg?anything
        std::string name = path.substr(7);
        name = name.substr(0, name.find('.'));
        std::string jpeg;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = streams.find(name);
            if (it != streams.end()) jpeg = it->second.jpeg;
        }
        if (jpeg.empty()) {
            send_all(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else {
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nCache-Control: no-store\r\n"
                         "Connection: close\r\nContent-Length: " +
                             std::to_string(jpeg.size()) + "\r\n\r\n" + jpeg);
        }
        return;
    }
    if (method == "GET" && path.compare(0, 8, "/stream/") == 0) {
        const std::string name = path.substr(8);
        if (name == "camera.h264") {
            stream_video(fd);
        } else {
            stream_frames(fd, name);
        }
        return;
    }
    if (method == "GET" && path == "/events") {
        stream_events(fd);
        return;
    }
    if (method == "POST" && path == "/cmd") {
        std::size_t length = 0;
        const std::size_t at = request.find("ontent-Length:");
        if (at != std::string::npos) {
            length = std::strtoul(request.c_str() + at + 14, nullptr, 10);
        }
        std::string body = request.substr(header_end + 4);
        while (body.size() < length && length < 4096) {
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            body.append(buffer, static_cast<std::size_t>(n));
        }
        body.resize(std::min(body.size(), length));
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (commands.size() < 64 && !body.empty()) {
                commands.push_back(body);
            }
        }
        send_all(fd, "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n");
        return;
    }
    send_all(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
}

Viewer::Viewer() : state_(std::make_shared<State>()) {}

Viewer::~Viewer() { stop(); }

bool Viewer::start(std::uint16_t port, std::string& error) {
    State& s = *state_;
    s.listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s.listen_fd < 0) {
        error = std::string("socket: ") + std::strerror(errno);
        return false;
    }
    close_on_exec(s.listen_fd);
    int one = 1;
    setsockopt(s.listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(s.listen_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::bind(s.listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(s.listen_fd, 16) != 0) {
        error = "查看器无法监听端口 " + std::to_string(port) + "：" + std::strerror(errno);
        ::close(s.listen_fd);
        s.listen_fd = -1;
        return false;
    }
    socklen_t len = sizeof(addr);
    getsockname(s.listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    s.port = ntohs(addr.sin_port);
    std::shared_ptr<State> shared = state_;
    s.acceptor = std::thread([shared] {
        for (;;) {
            const int fd = ::accept(shared->listen_fd, nullptr, nullptr);
            if (fd < 0) {
                if (shared->stopping) return;
                continue;
            }
            int on = 1;
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
            (void)on;
            close_on_exec(fd);
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                shared->clients.insert(fd);
            }
            // Detached, but holds the state alive until it returns.
            std::thread([shared, fd] {
                shared->serve(fd);
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->clients.erase(fd);
                }
                ::close(fd);
            }).detach();
        }
    });
    return true;
}

void Viewer::stop() {
    State& s = *state_;
    if (s.listen_fd < 0) {
        return;
    }
    s.stopping = true;
    ::shutdown(s.listen_fd, SHUT_RDWR);
    ::close(s.listen_fd);
    s.listen_fd = -1;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        for (int fd : s.clients) {
            ::shutdown(fd, SHUT_RDWR);
        }
    }
    s.changed.notify_all();
    if (s.acceptor.joinable()) {
        s.acceptor.join();
    }
}

std::uint16_t Viewer::port() const { return state_->port; }

void Viewer::publish_frame(const std::string& stream, std::string jpeg) {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        State::Stream& s = state_->streams[stream];
        s.jpeg = std::move(jpeg);
        ++s.version;
    }
    state_->changed.notify_all();
}

void Viewer::publish_video(std::vector<std::uint8_t> annexb, bool key) {
    if (annexb.empty()) return;
    if (state_->video_readers <= 0) {
        return;  // no page is watching: nothing to keep
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        State::AccessUnit au;
        au.seq = ++state_->video_seq;
        au.bytes = std::make_shared<const std::vector<std::uint8_t>>(std::move(annexb));
        au.key = key;
        state_->video.push_back(std::move(au));
        while (state_->video.size() > State::kMaxVideoQueue) {
            state_->video.pop_front();
        }
    }
    state_->changed.notify_all();
}

bool Viewer::video_wanted() const { return state_->video_readers > 0; }

void Viewer::publish_event(const std::string& json) {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->events.emplace_back(++state_->event_seq, json);
        while (state_->events.size() > 300) {
            state_->events.pop_front();
        }
    }
    state_->changed.notify_all();
}

void Viewer::publish_state(const std::string& json) {
    if (!json_balanced(json)) {
        // Keep the last good snapshot: a broken one would blank the page.
        static std::atomic<int> reported{0};
        if (reported++ == 0) {
            std::fprintf(stderr, "查看器：状态 JSON 括号不平衡，已丢弃（%zu 字节）\n", json.size());
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->state_json = json;
        ++state_->state_version;
    }
    state_->changed.notify_all();
}

bool Viewer::next_command(std::string& line) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->commands.empty()) {
        return false;
    }
    line = std::move(state_->commands.front());
    state_->commands.pop_front();
    return true;
}

FrameEncoder::FrameEncoder(Viewer& viewer) : viewer_(viewer) {
    thread_ = std::thread([this] { run(); });
}

FrameEncoder::~FrameEncoder() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

void FrameEncoder::submit(const std::string& stream, const FramePtr& frame, bool thumbnail) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_[stream] = {frame, thumbnail};  // Replaces an unencoded older frame.
    }
    wake_.notify_one();
}

void FrameEncoder::run() {
    for (;;) {
        std::map<std::string, Pending> work;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (stopping_) {
                return;
            }
            work.swap(pending_);
        }
        for (const auto& item : work) {
            const Frame& f = *item.second.frame;
            std::string jpeg;
            if (!item.second.thumbnail) {
                jpeg = encode_jpeg(f.rgb.data(), f.width, f.height, 70);
            } else if (f.nn_size > 0 && !f.nn.empty()) {
                jpeg = encode_jpeg(f.nn.data(), f.nn_size, f.nn_size, 85);  // The NPU's input.
            } else {
                jpeg = encode_jpeg_gray(f.thumb.data(), Frame::kThumbW, Frame::kThumbH, 90);
            }
            viewer_.publish_frame(item.first, std::move(jpeg));
        }
    }
}

}  // namespace agent::glasses
