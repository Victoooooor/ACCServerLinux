// SPDX-License-Identifier: Apache-2.0

#include "wiring/netholder_recovery.hpp"

#include "api/instances/service.hpp"
#include "db/repositories/instances_repo.hpp"
#include "docker/errors.hpp"
#include "docker/types.hpp"

#include <drogon/HttpAppFramework.h>
#include <trantor/utils/Logger.h>

#include <chrono>
#include <exception>
#include <string>
#include <utility>

namespace acc::wiring {

namespace {

// Sentinel for "we observed this netholder but it had no StartedAt yet"
// (just-created, not started). Distinct from an empty initial map state.
constexpr const char* kNoStartedAt = "";

}  // namespace

NetholderRecovery::NetholderRecovery(NetholderRecoveryDeps deps)
    : deps_{std::move(deps)}
{
}

NetholderRecovery::~NetholderRecovery() = default;

void NetholderRecovery::start()
{
    if (started_.exchange(true)) {
        return;  // already running
    }
    if (!deps_.lobbyKeepaliveEnabled) {
        LOG_INFO << "netholder-recovery: lobby keepalive off, loop disabled";
        return;
    }
    if (deps_.iptablesInitImage.empty()) {
        LOG_WARN << "netholder-recovery: iptablesInitImage empty, disabling";
        return;
    }
    if (!deps_.docker || !deps_.connectionFactory) {
        LOG_WARN << "netholder-recovery: deps not wired, disabling";
        return;
    }
    LOG_INFO << "netholder-recovery: starting (interval "
             << deps_.pollInterval.count() << "s)";
    drogon::app().getLoop()->queueInLoop(
        [this]() { drogon::async_run([this]() -> drogon::Task<void> {
            co_await loop();
        }); });
}

void NetholderRecovery::stop()
{
    quit_.store(true);
}

drogon::Task<void> NetholderRecovery::loop()
{
    while (!quit_.load()) {
        try {
            co_await tick();
        } catch (const std::exception& ex) {
            // tick() catches its own per-instance errors; reaching here
            // means a top-level problem (DB unavailable, etc). Log and
            // keep polling — a transient failure shouldn't shut down
            // recovery for the entire process lifetime.
            LOG_WARN << "netholder-recovery: tick failed: " << ex.what();
        } catch (...) {
            LOG_WARN << "netholder-recovery: tick failed: unknown exception";
        }
        // Sleep until next tick OR until stop() is signalled. The sleep
        // uses Drogon's coroutine-aware delay so we don't block the IO
        // thread.
        const auto secs = static_cast<double>(deps_.pollInterval.count());
        co_await drogon::sleepCoro(drogon::app().getLoop(), secs);
    }
    LOG_INFO << "netholder-recovery: loop exited (quit signalled)";
    co_return;
}

drogon::Task<std::size_t> NetholderRecovery::runOnceForTest()
{
    co_return co_await tick();
}

drogon::Task<std::size_t> NetholderRecovery::tick()
{
    // Snapshot the instance ids from the DB. Per-tick we open a fresh
    // connection (or take one from the pool) so the loop never holds a
    // handle across the sleepCoro between ticks.
    std::vector<acc::db::InstanceRow> rows;
    {
        auto conn = deps_.connectionFactory();
        if (!conn) {
            throw std::runtime_error("connectionFactory returned null");
        }
        rows = acc::db::listInstances(*conn);
    }

    std::size_t reinits = 0;
    for (const auto& row : rows) {
        // Only instances that actually have a netholder are candidates.
        // Pre-0003 rows or non-keepalive rows do NOT have a netholder
        // container; inspect on the deterministic name returns 404 and
        // we skip silently.
        const std::string netholderName =
            std::string{"netholder-"} + row.id;

        acc::docker::ContainerInspectResult inspect;
        try {
            inspect = co_await deps_.docker->inspectContainer(netholderName);
        } catch (const acc::docker::DockerNotFound&) {
            // No netholder for this instance — non-keepalive instance,
            // or instance still mid-create. Nothing to recover.
            continue;
        } catch (const std::exception& ex) {
            LOG_WARN << "netholder-recovery: inspect netholder for "
                     << row.id << ": " << ex.what();
            continue;
        }

        const auto& startedAt = inspect.state.startedAt;
        auto it = lastSeenStartedAt_.find(row.id);

        bool shouldReinit = false;
        if (it == lastSeenStartedAt_.end()) {
            // First observation. We don't know whether the rule is
            // present. iptables-init is idempotent (setup.sh -C check
            // before -A), so re-running is safe — and it's the correct
            // action after a controller restart that we want to recover
            // from anyway. Skip only the obviously useless case where
            // the netholder isn't started yet.
            shouldReinit = !startedAt.empty() && startedAt != kNoStartedAt;
        } else if (it->second != startedAt) {
            // StartedAt changed since we last saw this netholder — a
            // restart happened. The new netns is empty; rule is gone.
            shouldReinit = !startedAt.empty();
            if (shouldReinit) {
                LOG_INFO << "netholder-recovery: " << row.id
                         << " restart detected (StartedAt "
                         << it->second << " -> " << startedAt
                         << "); re-running iptables-init";
            }
        }

        // Update the baseline regardless of whether we re-init. If
        // re-init fails the next tick will retry because startedAt
        // hasn't changed — but we don't want to spin every tick on an
        // unstarted netholder.
        lastSeenStartedAt_[row.id] = startedAt;

        if (shouldReinit) {
            const bool ok = co_await reinitFor(row.id);
            if (ok) {
                ++reinits;
            }
        }
    }
    co_return reinits;
}

drogon::Task<bool> NetholderRecovery::reinitFor(const std::string& instanceId)
{
    // Pre-delete any leftover init container by deterministic name.
    // setup.sh's container has autoRemove=true so it normally cleans
    // itself up; if a previous re-run is still in flight we'd 409 on
    // create. removeContainer is idempotent on 404.
    const std::string initName =
        std::string{"iptables-init-"} + instanceId;
    try {
        co_await deps_.docker->removeContainer(initName, /*force=*/true);
    } catch (const acc::docker::DockerNotFound&) {
        // expected on the common path — nothing to clean
    } catch (const std::exception& ex) {
        LOG_WARN << "netholder-recovery: pre-clean of " << initName
                 << " failed: " << ex.what() << " (continuing)";
    }

    try {
        const auto spec = acc::api::instances::buildIptablesInitSpec(
            instanceId, deps_.iptablesInitImage,
            std::string{"wake-proxy-"} + instanceId);
        auto created = co_await deps_.docker->createContainer(spec);
        if (created.id.empty()) {
            LOG_WARN << "netholder-recovery: createContainer returned empty id for "
                     << instanceId;
            co_return false;
        }
        co_await deps_.docker->startContainer(created.id);

        // Wait up to 20 s for it to exit. iptables-init is a sh script
        // that does one DNS lookup + one iptables call; ~50 ms typical.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (std::chrono::steady_clock::now() < deadline) {
            try {
                auto ins = co_await deps_.docker->inspectContainer(created.id);
                if (!ins.state.running) {
                    if (ins.state.exitCode != 0) {
                        LOG_WARN << "netholder-recovery: iptables-init for "
                                 << instanceId << " exited with code "
                                 << ins.state.exitCode;
                        co_return false;
                    }
                    co_return true;
                }
            } catch (const acc::docker::DockerNotFound&) {
                // autoRemove fired after success — treat as success;
                // setup.sh has no work after the iptables call.
                co_return true;
            }
            co_await drogon::sleepCoro(drogon::app().getLoop(), 0.2);
        }
        LOG_WARN << "netholder-recovery: iptables-init for " << instanceId
                 << " did not exit within 20s";
        co_return false;
    } catch (const std::exception& ex) {
        LOG_WARN << "netholder-recovery: reinit for " << instanceId
                 << " failed: " << ex.what();
        co_return false;
    }
}

}  // namespace acc::wiring
