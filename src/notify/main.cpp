#include "notify/notify_daemon.hpp"

#include <csignal>
#include <iostream>

namespace {
lunar::NotifyDaemon* g_daemon = nullptr;

void on_signal(int) {
    if (g_daemon) {
        g_daemon->request_quit();
    }
}
} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sa.sa_flags = 0; // Interrupt poll() immediately with EINTR
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    lunar::NotifyDaemon daemon;
    g_daemon = &daemon;
    if (!daemon.init(nullptr)) {
        std::cerr << "lunar-notify: initialization failed\n";
        return 1;
    }
    const int rc = daemon.run();
    g_daemon = nullptr;
    return rc;
}
