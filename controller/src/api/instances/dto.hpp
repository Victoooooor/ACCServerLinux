// SPDX-License-Identifier: MIT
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
struct CreateInstanceRequest {
    std::string                     name;
    acc::instance::InstanceConfig   config;
    std::optional<int>              idleTimeoutSeconds;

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

}  // namespace acc::api::instances
