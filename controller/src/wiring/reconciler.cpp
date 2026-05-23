// SPDX-License-Identifier: Apache-2.0

#include "wiring/reconciler.hpp"

#include "api/instances/service.hpp"
#include "db/connection.hpp"
#include "db/repositories/instances_repo.hpp"
#include "docker/errors.hpp"
#include "docker/types.hpp"

#include <trantor/utils/Logger.h>

#include <chrono>
#include <exception>
#include <string>

namespace acc::wiring {

namespace {

// Mirror the status strings in api/instances/service.cpp. Kept here as
// constants so a typo in one place doesn't silently turn into an
// out-of-set status that the SPA chokes on.
constexpr std::string_view kStatusRunning = "running";
constexpr std::string_view kStatusPaused  = "paused";
constexpr std::string_view kStatusStopped = "stopped";

// Decide what status the row SHOULD have given a Docker inspect result.
std::string_view statusFor(const acc::docker::ContainerState& s)
{
    if (s.paused)  return kStatusPaused;
    if (s.running) return kStatusRunning;
    return kStatusStopped;
}

}  // namespace

drogon::Task<void> reconcileInstancesOnStartup(ReconcilerDeps deps)
{
    if (!deps.connectionFactory || !deps.docker) {
        LOG_WARN << "reconciler: deps not wired, skipping";
        co_return;
    }

    std::vector<acc::db::InstanceRow> rows;
    try {
        auto conn = deps.connectionFactory();
        if (!conn) {
            LOG_WARN << "reconciler: db connection unavailable, skipping";
            co_return;
        }
        rows = acc::db::listInstances(*conn);
    } catch (const std::exception& ex) {
        LOG_WARN << "reconciler: listInstances failed: " << ex.what();
        co_return;
    }

    // M2 security check: warn if any instances still carry a NULL token
    // (created before migration 0002). Those rows rely on a loopback-only
    // peer check instead of the cryptographic token; operators should
    // recreate them so each sidecar picks up a token-bearing env.
    {
        int nullTokenCount = 0;
        for (const auto& r : rows) {
            if (!r.internalToken.has_value() || r.internalToken->empty()) {
                ++nullTokenCount;
            }
        }
        if (nullTokenCount > 0) {
            LOG_WARN << "reconciler: " << nullTokenCount
                     << " instance(s) have no internal_token (legacy rows from"
                        " before migration 0002). Their /api/internal/*/pause"
                        " and /wake callbacks accept loopback-only peers."
                        " Recreate these instances to issue a per-instance"
                        " token and remove this warning.";
        }
    }

    LOG_INFO << "reconciler: inspecting " << rows.size() << " row(s)";

    int patched   = 0;
    int unchanged = 0;
    int skipped   = 0;

    for (auto& row : rows) {
        if (!row.containerId.has_value() || row.containerId->empty()) {
            // "created" rows that never reached the docker step: nothing
            // to inspect. The status they carry is already authoritative.
            ++skipped;
            continue;
        }

        acc::docker::ContainerInspectResult inspect;
        try {
            inspect = co_await deps.docker->inspectContainer(*row.containerId);
        } catch (const acc::docker::DockerNotFound&) {
            // Container is gone but the row points at it. Don't rewrite
            // — see reconciler.hpp "What this DOESN'T do".
            LOG_WARN << "reconciler: container missing for row id="
                     << row.id << " container_id=" << *row.containerId
                     << " (left untouched)";
            ++skipped;
            continue;
        } catch (const std::exception& ex) {
            LOG_WARN << "reconciler: inspect failed for row id=" << row.id
                     << ": " << ex.what();
            ++skipped;
            continue;
        }

        const auto desired = std::string{statusFor(inspect.state)};

        // Resume log-tailing for any container that's live (running or
        // paused) — independent of whether the DB status needs patching, so
        // an already-correct "running" row still gets its tail re-armed
        // after a controller restart. (*row.containerId is present: rows
        // without a container_id were skipped above.)
        if (deps.onRunningInstance
            && (desired == kStatusRunning || desired == kStatusPaused)) {
            deps.onRunningInstance(row.id, *row.containerId);
        }

        if (desired == row.status) {
            ++unchanged;
            continue;
        }

        LOG_INFO << "reconciler: id=" << row.id << " status "
                 << row.status << " -> " << desired
                 << " (docker.state.running=" << inspect.state.running
                 << " paused=" << inspect.state.paused << ")";

        try {
            auto conn = deps.connectionFactory();
            if (!conn) {
                LOG_WARN << "reconciler: db connection unavailable mid-loop, "
                            "aborting remaining rows";
                co_return;
            }
            row.status = desired;
            row.updatedAt =
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            acc::db::updateInstance(*conn, row);
            ++patched;
        } catch (const std::exception& ex) {
            LOG_WARN << "reconciler: updateInstance failed for id=" << row.id
                     << ": " << ex.what();
            ++skipped;
        }
    }

    LOG_INFO << "reconciler: done — patched=" << patched
             << " unchanged=" << unchanged << " skipped=" << skipped;
    co_return;
}

}  // namespace acc::wiring
