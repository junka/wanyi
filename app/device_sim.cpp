// Layer 2 device-side simulator (docs/device-sim.md): the minimal MCU + SoC
// software pair on the IPC wire, with no camera, UI or model runtime.
//
//   wanyi_device_sim                 in-process, scripted from stdin
//   wanyi_device_sim --split PATH    two processes over a Unix socket:
//                                    --role mcu (the MCU firmware side) and
//                                    --role soc (the SoC Linux side) meet at PATH
//
// stdin lines (MCU side): "wake [text]", "tap", "fall", "wait MS", "quit".

#include "device_link.hpp"
#include "device_mcu.hpp"
#include "device_node.hpp"
#include "device_soc.hpp"
#if defined(AGENT_DEVICE_HAVE_LINK)
#include "device_phone.hpp"
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <poll.h>
#include <unistd.h>
#include <thread>

namespace {

using namespace agent::device;

void log_line(std::uint64_t ms, const char* tag, const std::string& text) {
    std::cout << ms << " [" << tag << "] " << text << std::endl;
}

std::uint64_t now_ms_from(const std::chrono::steady_clock::time_point& start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
            .count());
}

int run_split(const std::string& path, const std::string& role) {
    const bool is_mcu = role == "mcu";
    int fd = -1;
    if (is_mcu) {
        bool ok = false;
        const int listen_fd = listen_unix(path.c_str(), ok);
        if (!ok) {
            std::cerr << "cannot listen on " << path << '\n';
            return 1;
        }
        log_line(0, "MCU", "等待 SoC 连接 " + path);
        fd = connect_or_listen(listen_fd);
        if (fd < 0) return 1;
    } else {
        bool ok = false;
        fd = connect_unix(path.c_str(), ok);
        if (!ok) {
            std::cerr << "cannot connect to " << path << '\n';
            return 1;
        }
    }
    FdEndpoint endpoint(fd);
    const auto start = std::chrono::steady_clock::now();
    if (is_mcu) {
        McuDevice mcu(endpoint, log_line);
        std::uint64_t last = 0;
        bool stdin_open = true;
        for (;;) {
            const std::uint64_t now = now_ms_from(start);
            for (std::uint64_t t = last + 1; t <= now; ++t) mcu.tick(t);
            last = now;
            if (!stdin_open) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            pollfd in{STDIN_FILENO, POLLIN, 0};
            if (::poll(&in, 1, 5) <= 0) continue;
            std::string line;
            if (!std::getline(std::cin, line)) {
                stdin_open = false;
                continue;
            }
            std::istringstream args(line);
            std::string command;
            args >> command;
            if (command == "quit") break;
            if (command == "wake") {
                std::string text;
                std::getline(args, text);
                const std::size_t at = text.find_first_not_of(' ');
                mcu.wake_word(at == std::string::npos ? nullptr : text.c_str() + at);
            } else if (command == "tap") {
                mcu.tap();
            } else if (command == "fall") {
                mcu.fall();
            }
        }
    } else {
        SocDevice soc(endpoint, SocDeviceConfig{}, log_line);
        std::uint64_t last = 0;
        for (;;) {
            const std::uint64_t now = now_ms_from(start);
            for (std::uint64_t t = last + 1; t <= now; ++t) soc.tick(t);
            last = now;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string split_path;
    std::string role = "mcu";
    bool with_phone = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--split" && i + 1 < argc) {
            split_path = argv[++i];
        } else if (arg == "--role" && i + 1 < argc) {
            role = argv[++i];
        } else if (arg == "--with-phone") {
            with_phone = true;
        } else {
            std::cerr << "usage: " << argv[0]
                      << " [--split PATH --role mcu|soc] [--with-phone]\n";
            return 2;
        }
    }
    if (with_phone && split_path.empty()) {
#if defined(AGENT_DEVICE_HAVE_LINK)
        // In-process run with the phone service over the real encrypted link.
        SocLinkClient client("123456", "device-soc");
        std::string error;
        if (!client.start(error)) {
            std::cerr << error << '\n';
            return 1;
        }
        PhoneDevice phone(client.port(), client.pair_code(), "device-phone",
                          [](const char* tag, const std::string& text) { log_line(0, tag, text); });
        if (!phone.start(error)) {
            std::cerr << error << '\n';
            return 1;
        }
        SocDeviceConfig config;
        config.router_link = &client.router();
        config.inference_link = &client.inference();
        config.pump = [&client] { client.pump(); };
        DeviceNode node(log_line, config);
        std::cout << "phone link on loopback port " << client.port() << ", pair code "
                  << client.pair_code() << std::endl;
        std::uint64_t now = 0;
        std::string line;
        while (std::getline(std::cin, line)) {
            std::istringstream in(line);
            std::string command;
            in >> command;
            if (command.empty()) continue;
            if (command == "quit") break;
            if (command == "wait") {
                std::uint64_t ms = 100;
                in >> ms;
                const std::uint64_t until = now + ms;
                while (node.now() < until) {
                    phone.tick();
                    node.run_until(node.now() + 5);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                now = node.now();
            } else if (command == "wake") {
                std::string text;
                std::getline(in, text);
                const std::size_t at = text.find_first_not_of(' ');
                node.wake_word(at == std::string::npos ? nullptr : text.c_str() + at);
            } else if (command == "tap") {
                node.tap();
            } else if (command == "fall") {
                node.fall();
            }
            phone.tick();
        }
        const McuDeviceStats& s = node.mcu().stats();
        std::cout << "stats: triggers=" << s.triggers << " hud=" << s.hud
                  << " wake_latency_ms=" << s.last_wake_latency_ms
                  << " ipc_runs=" << s.ipc_task.runs
                  << " sensor_runs=" << s.sensor_task.runs
                  << " rule_runs=" << s.rule_task.runs << std::endl;
        return 0;
#else
        std::cerr << "built without the link (agent_link missing)\n";
        return 2;
#endif
    }
    if (!split_path.empty()) return run_split(split_path, role);

    DeviceNode node(log_line);
    std::string line;
    std::uint64_t now = 0;
    while (std::getline(std::cin, line)) {
        std::istringstream in(line);
        std::string command;
        in >> command;
        if (command.empty()) continue;
        if (command == "quit") break;
        if (command == "wake") {
            std::string text;
            std::getline(in, text);
            const std::size_t at = text.find_first_not_of(' ');
            node.wake_word(at == std::string::npos ? nullptr : text.c_str() + at);
        } else if (command == "tap") {
            node.tap();
        } else if (command == "fall") {
            node.fall();
        } else if (command == "wait") {
            std::uint64_t ms = 100;
            in >> ms;
            now += ms;
            node.run_until(now);
        } else {
            std::cerr << "unknown command: " << command << '\n';
        }
    }
    return 0;
}
