#pragma once

// The app's side of the process boundary (docs/app-host.md §12, step 2): the
// runtime that runs inside the app's own process and answers the host.
//
// An app does not call this directly. A process-mode app is a small program
// that creates its SocApp and hands it to run_app_process():
//
//   int main(int argc, char** argv) {
//       MyApp app;
//       return agent::glasses::run_app_process(app, agent::glasses::AppProcessOptions{});
//   }
//
// From then on the runtime owns the loop: it completes the handshake on the
// inherited channel, turns each call into the SocApp callback, and serves the
// app's SocContext calls (show, speak, ask, the camera, the card) back to the
// host. The app code sees the same SocApp / SocContext it sees in-process, so
// the same source builds as a plugin and as a process.
//
// Why this is a header + a small library and not part of the host: it must be
// linked into the app's binary, which cannot link the simulator. It is the
// mirror of app_process.hpp, and both speak app_ipc.hpp.

#include "app_api.hpp"
#include "app_ipc.hpp"

#include <cstdint>
#include <string>

namespace agent::glasses {

struct AppProcessOptions {
    // The numbers the host dup2s the channel to before exec (docs/app-host.md
    // §5.1). The camera ring's fd travels with the hello message instead, since
    // a ring is optional and the app must handle "no camera grant" anyway.
    // Overridable for a test that builds its own pair.
    int channel_fd = 3;
    // Where protocol problems go (stderr by default: the app's own stream).
    void (*log)(const char* text) = nullptr;
};

// Runs the app until the host says goodbye or the channel closes. Returns 0 on
// an orderly shutdown, non-zero when the protocol broke (the host will see the
// exit and count it as a crash).
int run_app_process(SocApp& app, const AppProcessOptions& options = {});

}  // namespace agent::glasses
