// SPDX-License-Identifier: Apache-2.0
//
// Request / response DTOs for the /api/instances endpoints.
//
// Naming + serialisation rules (consistent with auth/endpoints.cpp):
//   * camelCase JSON keys (matches userToJson).
//   * Every DTO carries `toJson() const` + a static `fromJson(const Json::Value&)`
//     so callers can compose round-trippable JSON without a string-typed map.
//   * `fromJson` throws std::invalid_argument with a precise field path on
//     schema violations — handlers translate the exception into a 400.
//   * Optional request fields are `std::optional<T>`; optional response
//     fields render as JSON null so the SPA can tell "unset" apart from
//     "empty".
//
// Why a thin DTO layer between handlers and domain types:
//   * The wire shape is allowed to drift from the on-disk InstanceConfig
//     or DB InstanceRow shape — DTOs absorb the version-skew without
//     leaking SQL columns into the API surface.
//   * `InstanceDetail` extends `InstanceSummary` by composition, not by
//     inheritance, so list-vs-detail rendering is one explicit method
//     call (`detail.summary().toJson()`) instead of slicing risk.

#pragma once

#include "instance/config.hpp"

#include <json/value.h>

#include <cstdint>
#include <optional>
#include <string>

namespace acc::api::instances {

// ---------------------------------------------------------------------------
// Request: POST /api/instances
// ---------------------------------------------------------------------------
//
// `name` is the human-readable identifier — must be unique across instances.
// The on-disk config directory is keyed by the assigned UUID, not the name,
// so renames are technically possible later (not in scope today).
//
// `idleTimeoutSeconds` overrides the lazytainer sidecar's default 1800s.
// nullopt -> use the architecture-default (30 minutes).
//
// `pollRateSeconds` overrides how often the sidecar samples packet
// counters; it's also the upper bound on wake-from-paused latency.
// Default 5s (in SidecarConfig::pollRate) keeps a driver's first
// connect attempt well within ACC's 10-15s client timeout.
//
// NOTE: currently a no-op — the wake-proxy has no poll interval.
// Accepted for API compat; pending removal.
struct CreateInstanceRequest {
    std::string                     name;
    acc::instance::InstanceConfig   config;
    std::optional<int>              idleTimeoutSeconds;
    std::optional<int>              pollRateSeconds;

    [[nodiscard]] Json::Value toJson() const;
    [[nodiscard]] static CreateInstanceRequest fromJson(const Json::Value& v);
};

// ---------------------------------------------------------------------------
// Response: GET /api/instances (list element) + nested in detail responses
// ---------------------------------------------------------------------------
//
// Status values mirror the DB column ("created" | "running" | "paused" |
// "stopped"). The SPA cares more about the four-state machine than about
// the underlying Docker state, so we never surface "exited" / "dead" /
// "restarting" raw — those are folded into "stopped" by the service layer
// based on the container's last command.
struct InstanceSummary {
    std::string                id;
    std::string                name;
    std::string                status;
    std::uint16_t              udpPort{0};
    std::uint16_t              tcpPort{0};
    std::int64_t               createdAt{0};       // unix epoch seconds
    std::optional<std::string> ownerUsername;       // null after user delete

    [[nodiscard]] Json::Value toJson() const;
    [[nodiscard]] static InstanceSummary fromJson(const Json::Value& v);
};

// ---------------------------------------------------------------------------
// Response: GET /api/instances/{id} + POST /api/instances response body
// ---------------------------------------------------------------------------
//
// `containerId` / `sidecarContainerId` are nullable because the rollback
// path inside InstanceService briefly persists a row before the Docker
// resources exist — the SPA tolerates either being null but uses them
// (when present) as debug hints in error toasts.
struct InstanceDetail {
    InstanceSummary                summary;
    acc::instance::InstanceConfig  config;
    std::optional<std::string>     containerId;
    std::optional<std::string>     sidecarContainerId;

    [[nodiscard]] Json::Value toJson() const;
    [[nodiscard]] static InstanceDetail fromJson(const Json::Value& v);
};

// ---------------------------------------------------------------------------
// Response-side scrubbing for SettingsConfig.password / .adminPassword /
// .spectatorPassword.
//
// Why: GET /api/instances/{id} and GET /api/instances/{id}/config are
// readable by any viewer+ user. Echoing the three plaintext per-instance
// ACC passwords back in those responses lets a read-only operator recover
// the in-game admin password — the same vulnerability as accweb's F4
// (audit-security.md, "Read-only users can `GET /api/instance/:id/export`
// and recover the per-instance ACC `AdminPassword`/`Password`/
// `SpectatorPassword` in plaintext"). The /export equivalent was fixed at
// the export endpoint; here we close the matching hole on the config
// read paths.
//
// Sentinel choice: we use the empty string ("") rather than a literal
// marker like "<<UNCHANGED>>". Rationale:
//   * The on-disk SettingsConfig fields default to "" in the C++ struct,
//     so "" already has the natural meaning "no value provided".
//   * accweb's settings.vue used the same empty-string convention.
//   * One less magic constant to maintain on the wire and one less
//     parsing branch on the client (any empty -> keep current).
//   * If an operator wants to clear a password entirely they can't do it
//     through this form, which is fine — clearing an ACC admin password
//     would disable the only in-game admin path and is almost always a
//     mistake; the operator can edit settings.json directly on disk for
//     that corner case.
//
// Called from InstanceDetail::toJson() and from the GET-config handler.
void stripPasswordsFromResponse(InstanceDetail& detail);
void stripPasswordsFromResponse(acc::instance::InstanceConfig& cfg);

}  // namespace acc::api::instances
