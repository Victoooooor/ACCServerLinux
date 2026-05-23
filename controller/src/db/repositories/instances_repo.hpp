// SPDX-License-Identifier: Apache-2.0
//
// instances table — controller's view of running/idle ACC server instances.
//
// Schema (see migrations/0001_initial.sql):
//   id                   TEXT    PK             -- UUID v4 string
//   name                 TEXT    UNIQUE NOT NULL
//   container_id         TEXT    nullable       -- Docker container id
//   sidecar_container_id TEXT    nullable       -- paired lazytainer sidecar
//   udp_port             INTEGER NOT NULL UNIQUE
//   tcp_port             INTEGER NOT NULL UNIQUE
//   status               TEXT    NOT NULL
//   created_at           INTEGER NOT NULL
//   updated_at           INTEGER NOT NULL
//   config_dir           TEXT    NOT NULL       -- on-disk cfg/ path
//   owner_user_id        INTEGER REFERENCES users(id) ON DELETE SET NULL
//
// The unique indexes on (udp_port) and (tcp_port) make the database the
// authoritative port-reservation table. The allocator below uses a single
// SELECT to find a free pair, but the actual *write* is guarded by those
// indexes — concurrent insert attempts at the same pair will hit a
// SQLITE_CONSTRAINT error from sqlite, the loser can retry.

#pragma once

#include "db/connection.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace acc::db {

struct InstanceRow {
    std::string                id;
    std::string                name;
    std::optional<std::string> containerId;
    std::optional<std::string> sidecarContainerId;
    int                        udpPort{0};
    int                        tcpPort{0};
    std::string                status;
    int64_t                    createdAt{0};
    int64_t                    updatedAt{0};
    std::string                configDir;
    std::optional<int64_t>     ownerUserId;

    // Bearer token the per-instance lazytainer sidecar must include
    // in `X-Lazytainer-Token` when it POSTs the /api/internal/*
    // pause/wake callback. Generated at instance create time;
    // rotated on every recreate. NULL on rows created before
    // migration 0002 — handler accepts NULL-tokened rows without
    // header for backward compat with pre-0002 sidecars.
    std::optional<std::string> internalToken;

    // Bearer token the CONTROLLER includes in `X-Lazytainer-Token`
    // when it POSTs the wake-proxy's /pause and /wake control
    // endpoints (controller -> sidecar direction). Distinct from
    // internalToken (sidecar -> controller direction) to close the
    // confused-deputy in which one observed token enabled replay in
    // the opposite direction. Migration 0003 adds the column; NULL
    // on pre-0003 rows, in which case the controller logs a WARN
    // and skips the controller -> sidecar notify (the sidecar's
    // autonomous idle path keeps things consistent).
    std::optional<std::string> controlToken;

    friend bool operator==(const InstanceRow&,
                           const InstanceRow&) = default;
};

// CRUD ----------------------------------------------------------------------

void insertInstance(Connection& c, const InstanceRow& i);

// Updates every mutable column (NOT id). Returns true if a row matched.
bool updateInstance(Connection& c, const InstanceRow& i);

[[nodiscard]] std::optional<InstanceRow> findInstanceById(
    Connection& c, std::string_view id);

[[nodiscard]] std::optional<InstanceRow> findInstanceByName(
    Connection& c, std::string_view name);

// Full list in created_at order. Caller can paginate via the std::vector.
[[nodiscard]] std::vector<InstanceRow> listInstances(Connection& c);

bool deleteInstance(Connection& c, std::string_view id);

// Port allocator ------------------------------------------------------------

// Find the next available (udp, tcp) port pair starting from `basePort`,
// stepping by 2 each time (pattern from the architecture doc: idx N gets
// udp=base+2N, tcp=base+2N+1). The default base of 9231 matches accweb.
//
// Returns std::nullopt if every pair up to `basePort + 2*maxSlots - 1`
// is already claimed. Callers should treat that as a 503 (cluster full).
//
// Note this is *not* atomic with insertInstance — the returned pair could
// race with another writer between allocate and insert. The unique index
// on (udp_port)/(tcp_port) will reject the colliding insert; retry with a
// fresh allocateNextPortPair() call.
[[nodiscard]] std::optional<std::pair<int, int>> allocateNextPortPair(
    Connection& c,
    int         basePort = 9231,
    int         maxSlots = 100);

}  // namespace acc::db
