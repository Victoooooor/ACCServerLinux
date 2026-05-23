// SPDX-License-Identifier: Apache-2.0
//
// ACC controller — entrypoint.
//
// Responsibilities of main() in order:
//   1. Parse env vars -> ControllerConfig.
//   2. Configure logging.
//   3. Open the SQLite DB, run migrations, optionally seed first admin.
//   4. Construct long-lived service objects (Docker client, sidecar manager,
//      bus registry, log tailer, instance service, etc.).
//   5. Register HTTP routes (health + auth + instances), WS deps, SPA fallback.
//   6. Install signal handlers + run.
//   7. On quit: stop the log tailers, let stack unwinding close the DB.
//
// Everything that is testable lives in src/wiring/ or one of the subsystem
// libraries — this file is a coordinator only.

#include "api/audit/handlers.hpp"
#include "api/health.hpp"
#include "api/instances/handlers.hpp"
#include "api/instances/service.hpp"

#include "auth/endpoints.hpp"

#include "config.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/pool.hpp"

#include "docker/client.hpp"

#include "lazytainer/sidecar.hpp"

#include "log/parser.hpp"

#include "wiring/bootstrap.hpp"
#include "wiring/netholder_recovery.hpp"
#include "wiring/reconciler.hpp"
#include "wiring/spa_fallback.hpp"

#include "ws/bus_registry.hpp"
#include "ws/log_tailer.hpp"
#include "ws/logs_controller.hpp"

#include <drogon/HttpAppFramework.h>
#include <trantor/utils/Logger.h>

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

namespace {

// Drogon's HttpAppFramework is a singleton; signal handlers reach it via
// drogon::app(). Async-signal-safe path: drogon::app().quit() posts a
// quit event onto the main loop and returns.
extern "C" void handleShutdownSignal(int signum)
{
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
    // ---- 1. Config -------------------------------------------------------
    auto cfg = acc::loadConfigFromEnv();

    auto& app = drogon::app();

    // ---- 2. Logging ------------------------------------------------------
    {
        trantor::Logger::LogLevel lvl = trantor::Logger::kInfo;
        const bool levelOk = acc::wiring::parseLogLevel(cfg.logLevel, lvl);
        trantor::Logger::setLogLevel(lvl);
        app.setLogPath("");                       // empty path => stdout
        app.setLogLevel(lvl);
        if (!levelOk) {
            LOG_WARN << "CONTROLLER_LOG_LEVEL unrecognised (\""
                     << cfg.logLevel << "\"); falling back to info";
        }
    }
    // Flush warnings the config parser accumulated before the logger was up.
    for (const auto& w : cfg.warnings) {
        LOG_WARN << "config: " << w;
    }
    LOG_INFO << "ACC controller starting (version 0.0.1)";
    LOG_INFO << "  listen        : " << cfg.listenHost << ":" << cfg.listenPort;
    LOG_INFO << "  db            : " << cfg.dbPath.string();
    LOG_INFO << "  migrations    : " << cfg.migrationsDir.string();
    LOG_INFO << "  static root   : " << cfg.staticRoot.string();
    LOG_INFO << "  docker api    : " << cfg.dockerApiUrl;
    LOG_INFO << "  acc binary    : " << cfg.accBinaryPath.string();
    LOG_INFO << "  acc cfg root  : " << cfg.accCfgRoot.string();
    LOG_INFO << "  log level     : " << cfg.logLevel;
    LOG_INFO << "  idle timeout  : " << cfg.idleTimeoutSeconds << "s";
    LOG_INFO << "  secure cookie : " << (cfg.secureCookie ? "yes" : "no");
    LOG_INFO << "  wake-proxy img: " << cfg.wakeProxyImage;
    LOG_INFO << "  instance net  : " << cfg.instanceNetwork;

    // ---- 3. DB + migrations + first-admin --------------------------------
    try {
        acc::wiring::ensureDbParentDir(cfg.dbPath);
    } catch (const std::exception& ex) {
        LOG_ERROR << "could not create DB parent dir: " << ex.what();
        return EXIT_FAILURE;
    }

    // A single "boot" connection used for migrations + admin seeding. The
    // per-request connections opened later via the factory are independent
    // (per-thread sqlite handles, the recommended pattern).
    std::shared_ptr<acc::db::Connection> bootConn;
    try {
        bootConn = std::make_shared<acc::db::Connection>(cfg.dbPath);
    } catch (const std::exception& ex) {
        LOG_ERROR << "could not open DB " << cfg.dbPath.string()
                  << ": " << ex.what();
        return EXIT_FAILURE;
    }

    try {
        acc::db::Migrator migrator{*bootConn, cfg.migrationsDir};
        const int applied = migrator.applyAll();
        LOG_INFO << "applied " << applied << " migration(s); schema version="
                 << migrator.currentVersion();
    } catch (const std::exception& ex) {
        LOG_ERROR << "migrations failed: " << ex.what();
        return EXIT_FAILURE;
    }

    try {
        acc::wiring::seedFirstAdminIfNeeded(*bootConn, cfg);
    } catch (const std::exception& ex) {
        LOG_ERROR << "first-admin seed failed: " << ex.what();
        return EXIT_FAILURE;
    }

    // ---- 4. Service construction -----------------------------------------
    //
    // Order matters only for the deps that hand-off references. The shared
    // Docker client is the linchpin: it's borrowed by the sidecar manager,
    // the log tailer's adapter, and the instance service.

    acc::docker::Client dockerClient(
        acc::docker::Client::Config{.baseUrl = cfg.dockerApiUrl});

    acc::lazytainer::SidecarResourceLimits sidecarLimits;
    sidecarLimits.memoryBytes = cfg.sidecarMemoryBytes;
    sidecarLimits.nanoCpus    = cfg.sidecarNanoCpus;
    sidecarLimits.pidsLimit   = cfg.sidecarPidsLimit;
    // Task 9: wakeProxyImage from CONTROLLER_WAKE_PROXY_IMAGE (default acc-wake-proxy:latest).
    acc::lazytainer::SidecarManager sidecar(dockerClient,
                                            cfg.wakeProxyImage,
                                            sidecarLimits,
                                            cfg.containerLogMaxSize,
                                            cfg.containerLogMaxFiles);

    acc::ws::BusRegistry busRegistry;

    acc::ws::DockerLogStreamer logStreamer{dockerClient};
    acc::ws::LogTailer         logTailer{logStreamer, busRegistry};

    // Log-tail lifecycle adapters. logTailer outlives every closure here
    // (it lives until app.run() returns at the end of main), so capturing
    // it by reference is safe. start() runs a coroutine that completes only
    // when stop() is called, so we fire-and-forget it onto the event loop
    // via async_run rather than co_await-ing it. start()/stop() are both
    // idempotent for a given instance id.
    auto startTail = [&logTailer](const std::string& instanceId,
                                  const std::string& containerId) {
        drogon::async_run(
            [&logTailer, instanceId, containerId]() -> drogon::Task<void> {
                co_await logTailer.start(instanceId, containerId);
            });
    };
    auto stopTail = [&logTailer](const std::string& instanceId) {
        logTailer.stop(instanceId);
    };

    // Instance service requires the IDockerClient + ISidecarManager seams.
    // The adapters wrap our concrete instances.
    auto dockerAdapter  = acc::api::instances::makeDockerClientAdapter(dockerClient);
    auto sidecarAdapter = acc::api::instances::makeSidecarManagerAdapter(sidecar);

    // Bounded ConnectionPool replaces the previous per-request fresh-open
    // factory. The factory signature is unchanged — handlers still receive
    // a std::shared_ptr<Connection>, but the deleter quietly returns the
    // handle to the pool instead of closing it. This avoids the per-request
    // PRAGMA pass (journal_mode + foreign_keys + synchronous) which showed
    // up as a noticeable wall-clock floor in the 2026-05-23 perf review.
    //
    // Cap maxIdle to a generous bound for our deployment scale. SQLite is
    // opened OPEN_NOMUTEX so two threads MUST NOT touch the same handle
    // concurrently; the pool guarantees that by handing out at most one
    // shared_ptr per acquire and only returning the handle to the idle
    // list after the shared_ptr destructs.
    const auto dbPath  = cfg.dbPath;
    auto       dbPool  = acc::db::ConnectionPool::create(dbPath, /*maxIdle=*/8);
    auto connectionFactory =
        [dbPool]() -> std::shared_ptr<acc::db::Connection> {
            return dbPool->acquire();
        };

    acc::api::instances::ServiceDeps svcDeps;
    svcDeps.connectionFactory     = connectionFactory;
    svcDeps.docker                = dockerAdapter.get();
    svcDeps.sidecar               = sidecarAdapter.get();
    svcDeps.configRoot            = cfg.accCfgRoot;
    svcDeps.accBinaryHostPath     = cfg.accBinaryPath;
    svcDeps.maxInstances          = cfg.maxInstances;
    svcDeps.hostNetInterface      = cfg.hostNetInterface;
    svcDeps.controllerInternalUrl = cfg.controllerInternalUrl;
    svcDeps.instanceMemoryBytes   = cfg.instanceMemoryBytes;
    svcDeps.instanceNanoCpus      = cfg.instanceNanoCpus;
    svcDeps.instancePidsLimit     = cfg.instancePidsLimit;
    svcDeps.containerLogMaxSize   = cfg.containerLogMaxSize;
    svcDeps.containerLogMaxFiles  = cfg.containerLogMaxFiles;
    svcDeps.instanceReadonlyRootfs = cfg.instanceReadonlyRootfs;
    // Task 9: instanceNetwork from CONTROLLER_INSTANCE_NETWORK (default acc-instances).
    svcDeps.instanceNetwork       = cfg.instanceNetwork;
    // Lobby-keepalive (opt-in). When the operator sets
    // CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true, create() inserts a netholder
    // + iptables-init container per instance and flips the game container's
    // NetworkMode to share the netholder's netns. See acc-iptables-init/.
    svcDeps.lobbyKeepaliveEnabled = cfg.lobbyKeepaliveEnabled;
    svcDeps.netholderImage        = cfg.netholderImage;
    svcDeps.iptablesInitImage     = cfg.iptablesInitImage;
    svcDeps.memReclaimEnabled     = cfg.memReclaimEnabled;
    svcDeps.memReclaimImage       = cfg.memReclaimImage;
    // Wire log-tailing: start a tail when an instance starts, drop it on
    // stop/remove. Without this the WS log endpoint subscribes to a bus that
    // nothing ever publishes to.
    svcDeps.onInstanceStarted     = startTail;
    svcDeps.onInstanceStopped     = stopTail;
    acc::api::instances::InstanceService instanceService{std::move(svcDeps)};

    // ---- 5. Route registration ------------------------------------------
    //
    // Drogon's HTTP server takes app-wide knobs first so route registration
    // can rely on them. The static-files document root is what makes the
    // SPA bundle servable; the SPA fallback (registered below) handles any
    // unmatched GET.

    app.addListener(cfg.listenHost, cfg.listenPort);
    app.setDocumentRoot(cfg.staticRoot.string());
    app.setImplicitPageEnable(true);
    app.setImplicitPage("index.html");
    app.setClientMaxBodySize(8 * 1024 * 1024);    // 8 MiB
    app.setIdleConnectionTimeout(60);

    // 0 == auto; we set it explicitly to surface the value in the log.
    unsigned int threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 4;
    app.setThreadNum(threads);
    LOG_INFO << "  worker threads: " << threads;

    // Health (already-registered shape).
    acc::api::registerHealthRoutes(app);

    // Auth routes + filter dependencies. registerAuthRoutes() also calls
    // setAuthDependencies() internally so the RequireAuth / RequireMod /
    // RequireAdmin filters can resolve sessions per request.
    {
        acc::auth::EndpointDeps deps;
        deps.connectionFactory = connectionFactory;
        deps.secureCookie      = cfg.secureCookie;
        acc::auth::registerAuthRoutes(app, std::move(deps));
    }

    // Instance routes.
    {
        acc::api::instances::Dependencies deps;
        deps.service = &instanceService;
        acc::api::instances::registerInstanceRoutes(app, deps);
    }

    // Audit log routes (admin-only, RBAC enforced inside handlers).
    {
        acc::api::audit::Dependencies deps;
        acc::api::audit::registerAuditRoutes(app, deps);
    }

    // WS log streaming — controller auto-registers via DrObject, only its
    // deps need to be wired before the first connection.
    {
        acc::ws::LogsControllerDeps deps;
        deps.busRegistry        = &busRegistry;
        deps.connectionFactory  = connectionFactory;
        acc::ws::setLogsControllerDeps(std::move(deps));
    }

    // SPA fallback for unmatched GETs (must be registered AFTER the API
    // routes — Drogon dispatches matched routes first, falls through to
    // the custom error handler for unmatched).
    acc::wiring::registerSpaFallback(app, cfg.staticRoot);

    // ---- 5b. Schedule startup reconciliation -----------------------------
    //
    // Queue a one-shot DB-vs-Docker sync onto the main loop so it fires
    // once Drogon's event loop is up (the docker client uses Drogon's
    // HTTP client which needs the loop). Fire-and-forget — failures
    // don't block startup, the reconciler logs and moves on.
    {
        acc::wiring::ReconcilerDeps rdeps;
        rdeps.connectionFactory = connectionFactory;
        rdeps.docker            = dockerAdapter.get();
        // Re-arm log-tailing for instances already live (running/paused) when
        // the controller (re)starts — their start() fired in a previous process.
        rdeps.onRunningInstance = startTail;
        app.getLoop()->queueInLoop([rdeps]() mutable {
            drogon::async_run(
                [rdeps]() mutable -> drogon::Task<void> {
                    co_await acc::wiring::reconcileInstancesOnStartup(
                        std::move(rdeps));
                });
        });
    }

    // ---- 5b. Netholder-restart auto-recovery ------------------------------
    // Long-running poller that watches per-instance netholder containers
    // for restarts and re-runs acc-iptables-init to reinstall the OUTPUT
    // DNAT rule (the netholder's netns loses it on restart). No-op when
    // lobby keepalive is off — see netholder_recovery.hpp for rationale.
    std::unique_ptr<acc::wiring::NetholderRecovery> netholderRecovery;
    {
        acc::wiring::NetholderRecoveryDeps nrdeps;
        nrdeps.docker                = dockerAdapter.get();
        nrdeps.connectionFactory     = connectionFactory;
        nrdeps.iptablesInitImage     = cfg.iptablesInitImage;
        nrdeps.lobbyKeepaliveEnabled = cfg.lobbyKeepaliveEnabled;
        netholderRecovery =
            std::make_unique<acc::wiring::NetholderRecovery>(std::move(nrdeps));
        netholderRecovery->start();
    }

    // ---- 6. Signals + run ------------------------------------------------
    installSignalHandlers();

    LOG_INFO << "controller ready — listening on "
             << cfg.listenHost << ":" << cfg.listenPort;

    // run() blocks until quit() is called from the signal handler.
    app.run();

    // ---- 7. Shutdown -----------------------------------------------------
    //
    // Signal the netholder-recovery loop to exit at its next tick boundary.
    // The LogTailer destructor cancels every running tail; we don't have
    // to do that manually. The sqlite handles close as their shared_ptrs
    // drop. The Docker client cleans up its drogon::HttpClient on dtor.
    if (netholderRecovery) {
        netholderRecovery->stop();
    }
    LOG_INFO << "controller stopped cleanly";
    return EXIT_SUCCESS;
}
