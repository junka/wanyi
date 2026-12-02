#include "video_encoder.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <optional>

extern char** environ;

namespace agent::glasses {
namespace {

// True when ffmpeg can encode H.264 through VAAPI on this machine (one short
// encode decides, rather than trusting a driver list).
bool vaapi_works(const std::string& ffmpeg) {
    if (::access("/dev/dri/renderD128", R_OK) != 0) {
        return false;
    }
    const std::string command = ffmpeg +
                                " -v error -nostdin -f lavfi -i color=black:s=64x64:d=0.1"
                                " -vaapi_device /dev/dri/renderD128 -vf format=nv12,hwupload"
                                " -c:v h264_vaapi -f null - </dev/null >/dev/null 2>&1";
    return std::system(command.c_str()) == 0;
}

std::vector<std::string> encoder_args(const std::string& backend, const VideoEncoderOptions& o) {
    std::vector<std::string> args = {
        o.ffmpeg, "-v", "error", "-nostdin", "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", std::to_string(o.width) + "x" + std::to_string(o.height), "-r",
        std::to_string(o.fps), "-i", "-"};
    if (backend == "vaapi") {
        const char* tail[] = {"-vaapi_device", "/dev/dri/renderD128", "-vf",
                              "format=nv12,hwupload", "-c:v", "h264_vaapi", "-rc_mode",
                              "CQP", "-qp", "26", "-g", "15", "-bf", "0",
                              // One access unit delimiter before each picture, so the
                              // splitter below does not have to parse slices.
                              "-bsf:v", "h264_metadata=aud=insert", "-f", "h264", "-"};
        args.insert(args.end(), std::begin(tail), std::end(tail));
    } else {
        // A keyframe every 15 frames, so a viewer joining mid-stream waits at
        // most half a second; no B-frames keeps coded order = display order.
        const char* tail[] = {"-c:v",    "libx264",   "-preset", "superfast",
                              "-tune",   "zerolatency", "-crf",  "26",
                              "-g",      "15",        "-bf",     "0",
                              "-bsf:v",  "h264_metadata=aud=insert", "-f", "h264", "-"};
        args.insert(args.end(), std::begin(tail), std::end(tail));
    }
    return args;
}

bool write_all(int fd, const std::uint8_t* data, std::size_t size) {
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

// Splits the encoder's byte stream into coded pictures. The encoder inserts
// an access unit delimiter (NAL type 9) before every picture, so a picture
// is exactly what lies between two delimiters. Only complete pictures are
// emitted, so the page never gets a truncated frame.
//
// Every keyframe carries the SPS/PPS: both encoders already repeat them in
// front of an IDR, but the splitter keeps its own copy and adds it when they
// are missing, so a viewer joining mid-stream never depends on an encoder
// default that a flag could change.
}  // namespace

std::size_t H264AccessUnits::start_code(const std::vector<std::uint8_t>& b, std::size_t i) {
    if (i + 3 > b.size() || b[i] != 0 || b[i + 1] != 0) return 0;
    if (b[i + 2] == 1) return 3;
    if (i + 4 <= b.size() && b[i + 2] == 0 && b[i + 3] == 1) return 4;
    return 0;
}

void H264AccessUnits::parse() {
    std::size_t pos = scanned_;
    for (;;) {
        const std::size_t len = start_code(buffer_, pos);
        if (len == 0) {
            // Keep the last 3 bytes: they may be the start of a start code.
            if (pos + 3 > buffer_.size()) {
                scanned_ = pos;
                return;
            }
            ++pos;
            continue;
        }
        const std::size_t nal = pos + len;
        if (nal >= buffer_.size()) {
            scanned_ = pos;
            return;
        }
        const int type = buffer_[nal] & 0x1f;
        if (type == 9) {
            // A new picture starts: emit the one before it.
            if (au_start_) emit(*au_start_, pos);
            au_start_ = pos;
        } else if (type == 7 || type == 8) {
            remember_parameter_set(pos, type);
        }
        pos = nal + 1;
    }
    // Drop everything before the open picture so the buffer does not grow
    // with the stream. The parameter-set copies are already made.
    if (au_start_ && *au_start_ > 0) {
        buffer_.erase(buffer_.begin(),
                      buffer_.begin() + static_cast<std::ptrdiff_t>(*au_start_));
        scanned_ -= *au_start_;
        au_start_ = 0;
    }
}

// The SPS and PPS are small; keeping a copy lets a keyframe be made
// self-contained without re-scanning the stream later.
void H264AccessUnits::remember_parameter_set(std::size_t at, int type) {
    if (!au_start_ || at <= *au_start_) return;  // before the first delimiter
    const std::size_t end = next_start_code(at + 3);
    std::vector<std::uint8_t>& dst = (type == 7) ? sps_ : pps_;
    dst.assign(buffer_.begin() + static_cast<std::ptrdiff_t>(at),
               buffer_.begin() + static_cast<std::ptrdiff_t>(end));
}

std::size_t H264AccessUnits::next_start_code(std::size_t from) const {
    std::size_t pos = from;
    while (pos + 3 <= buffer_.size()) {
        if (start_code(buffer_, pos) != 0) return pos;
        ++pos;
    }
    return buffer_.size();
}

void H264AccessUnits::emit(std::size_t from, std::size_t to) {
    if (to <= from || to - from < 4) return;
    // Trim trailing zero bytes of the previous access unit's padding.
    while (to > from && buffer_[to - 1] == 0) --to;
    bool key = false;
    bool has_params = false;
    bool has_slice = false;
    for (std::size_t i = from; i + 3 < to;) {
        const std::size_t len = start_code(buffer_, i);
        if (len == 0) {
            ++i;
            continue;
        }
        if (i + len < to) {
            const int type = buffer_[i + len] & 0x1f;
            if (type == 5) key = true;
            if (type == 7) has_params = true;
            if (type >= 1 && type <= 5) has_slice = true;
        }
        i += len + 1;
    }
    if (!has_slice) return;  // just a delimiter: no picture was coded
    std::vector<std::uint8_t> au;
    if (key && !has_params && !sps_.empty() && !pps_.empty()) {
        // The parameter sets belong to this picture: put them right after
        // the access unit delimiter, the order x264 itself writes.
        std::size_t at = from;
        const std::size_t first = start_code(buffer_, at);
        if (first != 0 && at + first < to && (buffer_[at + first] & 0x1f) == 9) {
            at = next_start_code(at + first + 1);
            at = at < to ? at : to;
        }
        au.insert(au.end(), buffer_.begin() + static_cast<std::ptrdiff_t>(from),
                  buffer_.begin() + static_cast<std::ptrdiff_t>(at));
        au.insert(au.end(), sps_.begin(), sps_.end());
        au.insert(au.end(), pps_.begin(), pps_.end());
        au.insert(au.end(), buffer_.begin() + static_cast<std::ptrdiff_t>(at),
                  buffer_.begin() + static_cast<std::ptrdiff_t>(to));
        sink_(std::move(au), key);
        return;
    }
    au.insert(au.end(), buffer_.begin() + static_cast<std::ptrdiff_t>(from),
              buffer_.begin() + static_cast<std::ptrdiff_t>(to));
    sink_(std::move(au), key);
}

void H264AccessUnits::push(const std::uint8_t* data, std::size_t size) {
    buffer_.insert(buffer_.end(), data, data + size);
    parse();
}

void H264AccessUnits::finish() {
    // The encoder closed: what is left is one last picture, or only the
    // delimiter of a picture that never came.
    if (au_start_) emit(*au_start_, buffer_.size());
    buffer_.clear();
    au_start_ = std::nullopt;
    scanned_ = 0;
}


VideoEncoder::~VideoEncoder() { stop(); }

bool VideoEncoder::start(const VideoEncoderOptions& options, Sink sink) {
    stop();
    options_ = options;
    if (options_.width <= 0 || options_.height <= 0) {
        return false;
    }
    backend_ = options_.backend;
    if (backend_ != "vaapi" && backend_ != "x264") {
        backend_ = vaapi_works(options_.ffmpeg) ? "vaapi" : "x264";
    }

    int to_pipe[2] = {-1, -1};
    int from_pipe[2] = {-1, -1};
    // The child gets its ends through dup2 (which clears close-on-exec); the
    // parent's copies stay out of any other process spawned later.
    if (::pipe2(to_pipe, O_CLOEXEC) != 0) return false;
    if (::pipe2(from_pipe, O_CLOEXEC) != 0) {
        ::close(to_pipe[0]);
        ::close(to_pipe[1]);
        return false;
    }
    std::vector<std::string> args = encoder_args(backend_, options_);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (std::string& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, to_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&files, from_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&files, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Not a new process group: ffmpeg then lives in the simulator's group, so
    // a Ctrl-C at the terminal and the simulator's own signal handler reach
    // it, and there is no extra group to become orphaned if the simulator is
    // killed outright.
    posix_spawnattr_setflags(&attr, 0);
    pid_t pid = -1;
    // posix_spawnp, so "ffmpeg" is looked up in PATH like a shell would.
    const int rc = ::posix_spawnp(&pid, args.front().c_str(), &files, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    ::close(to_pipe[0]);
    ::close(from_pipe[1]);
    if (rc != 0) {
        ::close(to_pipe[1]);
        ::close(from_pipe[0]);
        return false;
    }
    pid_ = pid;
    to_encoder_ = to_pipe[1];
    from_encoder_ = from_pipe[0];
    sink_ = std::move(sink);
    input_stopping_ = false;

    // An encoder that cannot run (bad arguments, no such codec) exits right
    // away; catch that here instead of leaving the page waiting for video.
    for (int i = 0; i < 30; ++i) {
        int status = 0;
        if (::waitpid(pid_, &status, WNOHANG) == pid_) {
            pid_ = -1;
            ::close(to_encoder_);
            ::close(from_encoder_);
            to_encoder_ = from_encoder_ = -1;
            sink_ = nullptr;
            return false;
        }
        ::usleep(10 * 1000);
    }

    writer_ = std::thread([this] {
        // A dead encoder must return EPIPE to write(), not kill the app.
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &block, nullptr);
        for (;;) {
            FramePtr frame;
            {
                std::unique_lock<std::mutex> lock(input_mutex_);
                input_wake_.wait(lock, [this] { return input_stopping_ || pending_ != nullptr; });
                if (input_stopping_) return;
                frame = std::move(pending_);
            }
            const std::size_t size = static_cast<std::size_t>(frame->width) * frame->height * 3;
            if (frame->rgb.size() < size || !write_all(to_encoder_, frame->rgb.data(), size)) {
                return;
            }
        }
    });
    reader_ = std::thread([this] {
        H264AccessUnits splitter([this](std::vector<std::uint8_t>&& au, bool key) {
            if (sink_) sink_(std::move(au), key);
        });
        std::vector<std::uint8_t> chunk(1 << 16);
        for (;;) {
            const ssize_t n = ::read(from_encoder_, chunk.data(), chunk.size());
            if (n > 0) {
                splitter.push(chunk.data(), static_cast<std::size_t>(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                splitter.finish();
                return;
            }
        }
    });
    return true;
}

void VideoEncoder::submit(const FramePtr& frame) {
    if (!running() || frame == nullptr || frame->width != options_.width ||
        frame->height != options_.height) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        pending_ = frame;  // An unencoded older frame is dropped, never queued.
    }
    input_wake_.notify_one();
}

void VideoEncoder::stop() {
    if (pid_ <= 0) return;
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        input_stopping_ = true;
        pending_.reset();
    }
    input_wake_.notify_one();
    if (to_encoder_ >= 0) {
        ::close(to_encoder_);  // EOF: the encoder flushes and exits.
        to_encoder_ = -1;
    }
    if (writer_.joinable()) writer_.join();
    if (reader_.joinable()) reader_.join();
    if (from_encoder_ >= 0) {
        ::close(from_encoder_);
        from_encoder_ = -1;
    }
    // Wait for it, but never forever: an encoder stuck on a driver must not
    // keep the simulator from exiting.
    int status = 0;
    for (int i = 0; i < 100; ++i) {
        if (::waitpid(pid_, &status, WNOHANG) == pid_) {
            pid_ = -1;
            sink_ = nullptr;
            return;
        }
        ::usleep(10 * 1000);
    }
    ::kill(pid_, SIGKILL);
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
    sink_ = nullptr;
}

}  // namespace agent::glasses
