// SPDX-License-Identifier: Apache-2.0
//
// Netholder-restart auto-recovery.
//
// Background: under the lobby-keepalive overlay each instance has a
// `netholder-<id>` pause container that owns the netns shared with the
// game container. The iptables OUTPUT DNAT rule that redirects
// accServer's outbound to `131.153.158.178:909` into the wake-proxy's
// Kunos relay lives in THAT netns. Created once at instance create by
// the short-lived `acc-iptables-init-<id>` container.
//
// Problem: if Docker restarts the netholder (host reboot,
// `unless-stopped` policy kicks back in, operator `docker restart`,
// OOM kill + restart), the new netholder gets a FRESH netns — the
// iptables rule is gone. accServer's lobby TCP still works (goes
// direct to Kunos), but the wake-proxy's relay no longer sees it and
// the keepalive heartbeat won't sustain a paused instance's lobby
// listing.
//
// Recovery: this component periodically polls every netholder's
// startedAt timestamp; when it observes a change (vs the in-memory
// baseline), it re-spawns the `acc-iptables-init` container for that
// instance. setup.sh's `iptables -C` check makes the install
// idempotent — re-running on an already-OK netns is a no-op. Also
// fires once at startup for every netholder so a controller restart
// recovers from any restart it didn't witness.
//
// Disabled when `lobbyKeepaliveEnabled` is false; in that case there
// are no netholders to recover.

#pragma once

#include <drogon/utils/coroutine.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

namespace acc::db {
class Connection;
}
namespace acc::api::instances {
class IDockerClient;
}

namespace acc::wiring {

struct NetholderRecoveryDeps {
    // Docker seam. Borrowed; lifetime managed by main.cpp. Required.
    acc::api::instances::IDockerClient* docker{nullptr};

    // Per-call SQLite factory — same pattern as the reconciler.
    std::function<std::shared_ptr<acc::db::Connection>()> connectionFactory;

    // Image to use for the re-spawn. Should match
    // ControllerConfig::iptablesInitImage. Empty disables (no-op).
    std::string iptablesInitImage;

    // Polling cadence. 15 s by default — the netholder restart window
    // is bounded by `unless-stopped`'s exponential backoff (1-10 s) +
    // a small grace. Faster polls add cost; slower polls extend the
    // listing-drop window after a restart.
    std::chrono::seconds pollInterval{std::chrono::seconds{15}};

    // Master switch. False -> no-op (no polling, no recovery). Wired
    // from ControllerConfig::lobbyKeepaliveEnabled.
    bool lobbyKeepaliveEnabled{false};
};

class NetholderRecovery {
public:
    explicit NetholderRecovery(NetholderRecoveryDeps deps);
    ~NetholderRecovery();

    NetholderRecovery(const NetholderRecovery&)            = delete;
    NetholderRecovery& operator=(const NetholderRecovery&) = delete;
    NetholderRecovery(NetholderRecovery&&)                 = delete;
    NetholderRecovery& operator=(NetholderRecovery&&)      = delete;

    // Launch the periodic loop on Drogon's main loop. Idempotent (a
    // second call is a no-op). Returns immediately; the loop runs in
    // the background until `stop()` is called or the process exits.
    void start();

    // Signal the loop to exit at its next tick boundary. Cheap; safe to
    // call before `start()`. Idempotent.
    void stop();

    // Test seam: run exactly one tick body synchronously. Returns the
    // number of (re-)inits fired during that tick. Bypasses the
    // start/stop loop; used by unit tests to drive the recovery on a
    // FakeDockerClient.
    drogon::Task<std::size_t> runOnceForTest();

private:
    drogon::Task<void> loop();
    drogon::Task<std::size_t> tick();

    // Spawn the iptables-init container for one instance and wait for
    // it to exit (or autoRemove). Returns true on success. Logs + swallows
    // failures (a transient init failure shouldn't crash the recovery
    // loop — next tick will retry).
    drogon::Task<bool> reinitFor(const std::string& instanceId);

    NetholderRecoveryDeps deps_;
    std::atomic<bool>     started_{false};
    std::atomic<bool>     quit_{false};

    // Per-instance last observed netholder StartedAt. ISO-8601 string
    // straight from `docker inspect`; never parsed, only compared
    // string-equal. Mutated only on the polling thread, no locking
    // needed (single-coroutine ownership).
    std::unordered_map<std::string, std::string> lastSeenStartedAt_;
};

}  // namespace acc::wiring
