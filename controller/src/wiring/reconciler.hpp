// SPDX-License-Identifier: Apache-2.0
//
// Startup reconciliation: walk every `instances` row, ask Docker what the
// container's real state is, and patch the row if they disagree.
//
// Why this exists:
//   The lazytainer sidecar reaches the controller via the callback endpoint
//   to flip status running<->paused. The endpoint updates the DB row first
//   and then asks Docker to pause/unpause (or vice versa for wake). If the
//   controller crashes or is restarted between those two steps, the row and
//   the daemon diverge. Without reconciliation, the UI lies until an
//   operator triggers a state change that re-syncs.
//
// What this DOESN'T do:
//   * Periodic polling — fires exactly once at controller boot. The
//     callback path is the steady-state authority; reconciliation only
//     covers the boot-after-crash window.
//   * Containers that vanished — we log a warning instead of mutating the
//     row. A missing container with a DB row is almost certainly an
//     out-of-band `docker rm`; making it destructive (clearing
//     container_id, setting status to "stopped") would mask the bug.
//   * Sidecar containers — only the ACC container is inspected. The
//     sidecar's role is to call the callback, not to be reflected in
//     `instances.status`.
//
// Failure semantics:
//   Per-row failures (transient daemon errors, parse errors) are logged
//   and skipped; the function does not throw. The boot path treats
//   reconciliation as best-effort — a controller that can't reach Docker
//   at startup should still come up so an operator can debug.

#pragma once

#include <drogon/utils/coroutine.h>

#include <functional>
#include <memory>

namespace acc::db {
class Connection;
}
namespace acc::api::instances {
class IDockerClient;
}

namespace acc::wiring {

struct ReconcilerDeps {
    // Per-call sqlite handle factory. Same pattern as the auth + instance
    // services; reconciliation runs as ONE batch but each docker hop is
    // async, so we open a fresh connection on the worker thread.
    std::function<std::shared_ptr<acc::db::Connection>()> connectionFactory;

    // Docker seam. Borrowed; lifetime managed by main.cpp.
    acc::api::instances::IDockerClient* docker{nullptr};

    // Boot-time log-tail hook. Fired once per instance whose container is
    // live (running OR paused) at startup, so the LogTailer resumes
    // streaming docker logs into the event bus after a controller restart
    // — instances started in a previous controller process would otherwise
    // never get tailed (start() already fired in that dead process). Wired
    // by main.cpp to logTailer.start(); null => no-op (tests).
    std::function<void(const std::string& instanceId,
                       const std::string& containerId)> onRunningInstance;
};

// Walk every row, inspect each container_id, patch row.status where it
// diverges from `state`. Coroutine because the Docker hop is async.
//
// Sync rule (matches the lifecycle state machine in service.cpp):
//   * inspect 200 + state.paused           -> row.status = "paused"
//   * inspect 200 + state.running          -> row.status = "running"
//   * inspect 200 + neither running/paused -> row.status = "stopped"
//   * inspect 404 (DockerNotFound)         -> log warn, no mutation
//   * inspect raises any other exception   -> log warn, no mutation
//
// Returns nothing; the only "failure" surfaced upstream is the log.
drogon::Task<void> reconcileInstancesOnStartup(ReconcilerDeps deps);

}  // namespace acc::wiring
