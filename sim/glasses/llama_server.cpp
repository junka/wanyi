#include "llama_server.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace agent::glasses {
namespace {

// Process group of the running server, for the signal handler.
std::atomic<pid_t> g_server_group{0};

void stop_on_signal(int sig) {
    const pid_t group = g_server_group.load();
    if (group > 0) {
        ::kill(-group, SIGTERM);
    }
    std::signal(sig, SIG_DFL);
    ::raise(sig);
}

int free_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    int port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        port = ntohs(addr.sin_port);
    }
    ::close(fd);
    return port;
}

// HTTP status of GET /health, or 0 when nothing answers yet.
int health_status(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    timeval tv{1, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int status = 0;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        const char request[] = "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        if (::send(fd, request, sizeof(request) - 1, 0) > 0) {
            char reply[64] = {};
            if (::recv(fd, reply, sizeof(reply) - 1, 0) > 12 &&
                std::strncmp(reply, "HTTP/1.", 7) == 0) {
                status = std::atoi(reply + 9);
            }
        }
    }
    ::close(fd);
    return status;
}

bool exists(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

}  // namespace

LlamaServerOptions internvl_server_options(const std::string& models_dir) {
    LlamaServerOptions o;
    o.model = models_dir + "/InternVL3_5-1B-Q4_0.gguf";
    o.mmproj = models_dir + "/mmproj-InternVL3_5-1B-f16.gguf";
    return o;
}

LlamaServer::~LlamaServer() { stop(); }

std::string LlamaServer::base_url() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/v1";
}

bool LlamaServer::start(const LlamaServerOptions& options, std::string& error) {
    stop();
    for (const std::string* file : {&options.model, &options.mmproj}) {
        if (!exists(*file)) {
            error = "SoC 模型文件不存在：" + *file + "（运行 sim/tools/fetch_models.sh --internvl）";
            return false;
        }
    }
    port_ = options.port > 0 ? options.port : free_port();
    if (port_ <= 0) {
        error = "找不到空闲端口";
        return false;
    }

    // A watchdog shell: runs the server, stops it when asked (TERM / INT) or
    // when the simulator ($1) is gone, whichever comes first.
    const char* watchdog =
        "parent=$1; shift; \"$@\" & child=$!; "
        "trap 'kill $child 2>/dev/null; wait $child; exit 0' TERM INT HUP; "
        "while kill -0 $parent 2>/dev/null && kill -0 $child 2>/dev/null; do sleep 1; done; "
        "kill $child 2>/dev/null; wait $child";
    const std::string parent = std::to_string(::getpid());
    const std::string port = std::to_string(port_);
    const std::string context = std::to_string(options.context);
    std::vector<std::string> args = {
        "/bin/sh", "-c", watchdog, "wanyi-soc-vlm", parent,
        options.binary,
        "-m", options.model, "--mmproj", options.mmproj,
        "--host", "127.0.0.1", "--port", port,
        "-c", context, "--parallel", "1",
        "--cache-type-k", "f16", "--cache-type-v", "f16",
        "--temp", "0", "--no-webui"};
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    const char* log = options.log_path.empty() ? "/dev/null" : options.log_path.c_str();
    posix_spawn_file_actions_addopen(&files, STDOUT_FILENO, log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&files, STDOUT_FILENO, STDERR_FILENO);
    posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);  // own group: the shell and the server
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, "/bin/sh", &files, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        error = std::string("无法启动 llama-server：") + std::strerror(rc);
        return false;
    }
    pid_ = pid;
    g_server_group.store(pid);

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(options.ready_timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        int status = 0;
        if (::waitpid(pid_, &status, WNOHANG) == pid_) {
            pid_ = -1;
            g_server_group.store(0);
            error = "llama-server 启动后退出了（找不到命令时先 brew install llama.cpp；日志：" +
                    options.log_path + "）";
            return false;
        }
        if (health_status(port_) == 200) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    stop();
    error = "等待 llama-server 加载模型超时（日志：" + options.log_path + "）";
    return false;
}

void LlamaServer::stop() {
    if (pid_ <= 0) return;
    ::kill(-pid_, SIGTERM);
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (::waitpid(pid_, &status, WNOHANG) == 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(-pid_, SIGKILL);
            ::waitpid(pid_, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    pid_ = -1;
    g_server_group.store(0);
}

void LlamaServer::install_signal_stop() {
    std::signal(SIGINT, stop_on_signal);
    std::signal(SIGTERM, stop_on_signal);
    std::signal(SIGHUP, stop_on_signal);
}

}  // namespace agent::glasses
