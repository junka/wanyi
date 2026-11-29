#pragma once

// The SoC vision-language model's server process (llama.cpp's llama-server),
// owned by the simulator: started before the glasses boot, stopped when the
// simulator exits, so it lives exactly as long as the simulated SoC.
//
// Configured to match the production build as closely as llama.cpp allows
// (docs/soc-llm.md, 7.5-7.6): InternVL3.5-1B (GGUF Q4_0 + f16 vision
// projector), 2k context, f16 KV cache, one request at a time, greedy.
//
// Lifetime guarantees:
//   - the destructor (normal exit, early return, window closed) stops it;
//   - SIGINT / SIGTERM / SIGHUP to the simulator stop it (install_signal_stop);
//   - if the simulator dies without running either (SIGKILL, crash), a
//     watchdog shell around the server notices within a second and stops it.
// The server runs in its own process group so Ctrl-C reaches the simulator
// first and shutdown order stays under its control.

#include <string>
#include <sys/types.h>

namespace agent::glasses {

struct LlamaServerOptions {
    std::string binary = "llama-server";  // looked up in PATH
    std::string model;                    // GGUF weights
    std::string mmproj;                   // GGUF vision projector
    int port = 0;                         // 0 picks a free local port
    int context = 2048;
    std::string log_path;                 // server output; empty discards it
    int ready_timeout_ms = 120000;        // model load, including first-run Metal compile
};

class LlamaServer {
public:
    LlamaServer() = default;
    ~LlamaServer();
    LlamaServer(const LlamaServer&) = delete;
    LlamaServer& operator=(const LlamaServer&) = delete;

    // Spawns the server and blocks until /health answers 200 (model loaded).
    bool start(const LlamaServerOptions& options, std::string& error);
    // Stops the server and waits for it (SIGTERM, then SIGKILL after 3 s).
    void stop();

    bool running() const { return pid_ > 0; }
    int port() const { return port_; }
    // OpenAI-compatible base URL, e.g. http://127.0.0.1:8091/v1.
    std::string base_url() const;

    // Makes SIGINT / SIGTERM / SIGHUP stop the running server before the
    // simulator terminates with the default action for that signal.
    static void install_signal_stop();

private:
    pid_t pid_ = -1;
    int port_ = 0;
};

// The bundled model files in a directory (sim/models by default).
LlamaServerOptions internvl_server_options(const std::string& models_dir);

}  // namespace agent::glasses
