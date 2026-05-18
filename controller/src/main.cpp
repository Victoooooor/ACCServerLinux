// SPDX-License-Identifier: MIT
//
// ACC controller — entrypoint.
//
// Scaffold only. No business logic. Drogon framework + one /health endpoint
// + SPA static mount + graceful SIGTERM/SIGINT shutdown.

#include "api/health.hpp"

#include <drogon/HttpAppFramework.h>
#include <trantor/utils/Logger.h>

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

namespace {

constexpr std::string_view kListenAddr = "0.0.0.0";
constexpr uint16_t         kListenPort = 8080;
constexpr std::string_view kStaticRoot = "/var/lib/controller/static";

// Drogon's HttpAppFramework is a singleton; signal handlers reach it via
// drogon::app(). We only need to remember whether shutdown was requested.
extern "C" void handleShutdownSignal(int signum)
{
    // async-signal-safe path: just enqueue quit() and return.
    // drogon::app().quit() is documented as safe to call from signal handlers
    // because it posts to the main event loop.
    LOG_WARN << "received signal " << signum << " — shutting down";
    drogon::app().quit();
}

void installSignalHandlers()
{
    struct sigaction sa{};
    sa.sa_handler = &handleShutdownSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART — let blocking syscalls return EINTR.

    if (::sigaction(SIGTERM, &sa, nullptr) != 0) {
        std::cerr << "failed to install SIGTERM handler\n";
    }
    if (::sigaction(SIGINT, &sa, nullptr) != 0) {
        std::cerr << "failed to install SIGINT handler\n";
    }
    // Ignore SIGPIPE — Drogon handles dead sockets via return codes.
    std::signal(SIGPIPE, SIG_IGN);
}

}  // namespace

int main(int /*argc*/, char* /*argv*/[])
{
    auto& app = drogon::app();

    // Logging: stdout, INFO level. Drogon's logger is built on Trantor.
    trantor::Logger::setLogLevel(trantor::Logger::kInfo);
    app.setLogPath("");                       // empty path => stdout
    app.setLogLevel(trantor::Logger::kInfo);

    app.addListener(std::string{kListenAddr}, kListenPort);

    // Static SPA bundle. Directory may not exist yet in dev — Drogon tolerates
    // a missing document root and will simply 404. Real bundle lands here in
    // the production image (see Dockerfile).
    app.setDocumentRoot(std::string{kStaticRoot});
    // SPA fallback: any unmatched GET should serve index.html so client-side
    // router (react-router) can take over.
    app.setImplicitPageEnable(true);
    app.setImplicitPage("index.html");

    // Sensible defaults for an admin-facing API service.
    app.setClientMaxBodySize(8 * 1024 * 1024);    // 8 MiB
    app.setIdleConnectionTimeout(60);
    app.setThreadNum(0);                          // 0 => one per CPU core

    // Routes.
    acc::api::registerHealthRoutes(app);

    installSignalHandlers();

    LOG_INFO << "ACC controller starting — listening on "
             << kListenAddr << ":" << kListenPort;
    LOG_INFO << "static root: " << kStaticRoot;

    app.run();  // blocks until quit() called.

    LOG_INFO << "ACC controller stopped cleanly";
    return EXIT_SUCCESS;
}
