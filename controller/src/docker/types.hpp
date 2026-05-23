// SPDX-License-Identifier: Apache-2.0
//
// Typed request/response structs for the Docker Engine API v1.43.
//
// Scope: only the verbs the controller actually uses today (container CRUD +
// log streaming). Image, network, volume, exec, and build endpoints are
// deferred (see TODO at bottom of file).
//
// Naming policy: C++ identifiers stay snake_case-free and use camelCase to
// match the JSON keys produced by `toJson` overloads in client.cpp — the
// (de)serializers are 1:1 with these field names so an audit reads top to
// bottom without surprises.
//
// All optionals are std::optional<T> so an unset field omits the
// corresponding key from the request body (matches Docker's "absent =
// keep daemon default" semantics, which is much safer than emitting an
// explicit zero/empty for every knob).

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace acc::docker {

// ---------- Port binding ----------

// One element of HostConfig.PortBindings[<container_port>/<proto>].
// Docker accepts a list per container port (multiple host bindings) — we
// expose a flat vector keyed by composite `{port, proto}` from above.
struct PortBinding {
    std::string hostIp;     // empty == 0.0.0.0
    std::string hostPort;   // string in the API ("0" == auto-assign)

    friend bool operator==(const PortBinding&,
                           const PortBinding&) = default;
};

// Key used in HostConfig.PortBindings and Config.ExposedPorts. The Docker
// API serializes as "<port>/<proto>" (e.g. "9231/udp"). We carry it
// structured so we can serialize without string parsing on the hot path.
struct ContainerPort {
    uint16_t    port{0};
    std::string proto{"tcp"};   // "tcp" | "udp" | "sctp"

    [[nodiscard]] std::string toKey() const
    {
        return std::to_string(port) + "/" + proto;
    }

    friend bool operator==(const ContainerPort&,
                           const ContainerPort&) = default;
};

// Hash for ContainerPort so it can serve as an unordered_map key.
struct ContainerPortHash {
    [[nodiscard]] std::size_t operator()(const ContainerPort& p) const noexcept
    {
        // FNV-1a-ish on (port, proto) — collision-free enough for the small
        // sets we'll ever have (single-digit ports per instance).
        const std::size_t h1 = std::hash<uint16_t>{}(p.port);
        const std::size_t h2 = std::hash<std::string>{}(p.proto);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

// ---------- Log config ----------

// Mirrors Docker Engine API HostConfig.LogConfig.
// driver: logging driver name ("json-file", "local", "none", …).
// opts:   driver-specific options as key/value pairs
//         (e.g. {{"max-size","10m"},{"max-file","3"}}).
//
// When driver is empty the daemon's default logging driver is used; when
// set, opts is passed as the Config object inside LogConfig. Both fields
// are optional so unset-in-DTO == "leave daemon default" (no key emitted).
struct ContainerLogConfig {
    std::string                                  driver;  // e.g. "json-file"
    std::vector<std::pair<std::string,std::string>> opts; // key/value pairs

    friend bool operator==(const ContainerLogConfig&,
                           const ContainerLogConfig&) = default;
};

// ---------- Volume mount ----------

// Single entry of HostConfig.Mounts. We use the modern Mounts API rather
// than the legacy Binds string array — Mounts is typed, future-proof, and
// works with named volumes the way socket-proxy is set up.
struct VolumeMount {
    std::string source;          // named volume or host path
    std::string target;          // path inside the container
    std::string type{"volume"};  // "bind" | "volume" | "tmpfs"
    bool        readOnly{false};

    friend bool operator==(const VolumeMount&,
                           const VolumeMount&) = default;
};

// ---------- Restart policy ----------

struct RestartPolicy {
    // "" | "no" | "always" | "unless-stopped" | "on-failure"
    std::string name{"no"};
    int32_t     maximumRetryCount{0};  // only meaningful for "on-failure"

    friend bool operator==(const RestartPolicy&,
                           const RestartPolicy&) = default;
};

// ---------- Create spec ----------

// Aggregates Config + HostConfig fields the controller actually sets when
// spawning an ACC instance container. Anything not listed here is left to
// the daemon's default (which is the safest forward-compat posture).
struct ContainerCreateSpec {
    // ---- top-level (POST /containers/create?name=...) ----
    std::string name;             // optional; daemon assigns if empty

    // ---- Config (image + per-container settings) ----
    std::string                                 image;
    std::vector<std::string>                    cmd;
    std::vector<std::string>                    env;       // "KEY=VALUE"
    std::optional<std::string>                  workingDir;
    std::optional<std::string>                  user;
    std::unordered_map<std::string, std::string> labels;
    std::vector<ContainerPort>                  exposedPorts;

    // ---- HostConfig ----
    // PortBindings: key is container port, value is list of host bindings.
    std::unordered_map<ContainerPort,
                       std::vector<PortBinding>,
                       ContainerPortHash>       portBindings;
    std::vector<VolumeMount>                    mounts;

    // Network mode (e.g. "host", "bridge", custom network name).
    std::optional<std::string>                  networkMode;

    // Restart policy. Default-constructed == "no" / 0.
    std::optional<RestartPolicy>                restartPolicy;

    // Memory limit in bytes. 0/unset == unlimited.
    std::optional<int64_t>                      memoryBytes;

    // CPU weight relative to other containers (Docker calls this CpuShares).
    // 0/unset == default (1024).
    std::optional<int64_t>                      cpuShares;

    // Hard CPU cap expressed as nanoseconds of CPU time per second.
    // 1 full core == 1_000_000_000. Docker maps this to
    // HostConfig.NanoCpus. 0/unset == unlimited.
    std::optional<int64_t>                      nanoCpus;

    // Maximum number of processes/threads the container may create.
    // Docker maps this to HostConfig.PidsLimit. -1 == unlimited (daemon
    // default); unset omits the key entirely (keeps daemon default).
    std::optional<int64_t>                      pidsLimit;

    // Capabilities to drop (e.g. {"ALL"}). Layered with capAdd.
    std::vector<std::string>                    capDrop;
    std::vector<std::string>                    capAdd;

    // SecurityOpt — e.g. {"no-new-privileges:true",
    // "seccomp=/path/to/profile.json"}. Pass-through to the daemon.
    std::vector<std::string>                    securityOpt;

    // AutoRemove == --rm
    std::optional<bool>                         autoRemove;

    // Container-level log driver + options. When set, emitted as
    // HostConfig.LogConfig { "Type": driver, "Config": {opts} }.
    // Absent/empty driver == let the daemon use its default (safe default).
    // Set to json-file + {max-size, max-file} to bound disk usage (M1).
    std::optional<ContainerLogConfig>           logConfig;

    // ReadonlyRootfs == --read-only. When true, the container's root filesystem
    // is mounted read-only. Writable paths must be supplied via `tmpfs` (or
    // named volume Mounts) or the container will fail to start if it needs to
    // write outside the Mounts list.
    std::optional<bool>                         readonlyRootfs;

    // Tmpfs mounts: path -> options string (e.g. "" or "size=64m,mode=1777").
    // Rendered as HostConfig.Tmpfs: {"<path>": "<opts>", ...}.
    // Ignored if empty. Typically used together with readonlyRootfs=true to
    // carve out writable scratch space for /tmp, /run, etc.
    std::vector<std::pair<std::string, std::string>> tmpfs;

    // disableHealthcheck == --health-cmd=NONE. When true, emits
    // Config.Healthcheck = {"Test": ["NONE"]} so the image-defined
    // HEALTHCHECK is suppressed for this container.
    //
    // Why we need this for paused instances: Docker's healthcheck runner
    // periodically `docker exec`s the configured CMD on the container.
    // On Docker 29 with cgroup-v2 the freezer cgroup is briefly unfrozen
    // to launch the exec, which DEFEATS `docker pause` — the container
    // alternates paused / unpaused every healthcheck interval (~30s),
    // and the wake-proxy keepalive heartbeat we install upstream gets
    // out of sync because the controller never knows about the
    // Docker-internal unpauses (no /api/internal/.../wake call ever
    // fires). Observed live 2026-05-23 — see audit-security-selfhosted.md
    // round-2 row N7. Setting Test=["NONE"] in the create spec keeps the
    // image's HEALTHCHECK definition intact for standalone use but
    // suppresses it for controller-spawned containers, restoring the
    // pause→stay-paused invariant.
    std::optional<bool>                         disableHealthcheck;

    friend bool operator==(const ContainerCreateSpec&,
                           const ContainerCreateSpec&) = default;
};

// ---------- Inspect / list results ----------

// One IP allocation entry from NetworkSettings.Networks[<name>].
struct NetworkEndpoint {
    std::string ipAddress;
    std::string macAddress;
    std::string gateway;
    int32_t     ipPrefixLen{0};

    friend bool operator==(const NetworkEndpoint&,
                           const NetworkEndpoint&) = default;
};

struct NetworkSettings {
    // Map from network name -> endpoint info.
    std::unordered_map<std::string, NetworkEndpoint> networks;

    // Reported published ports (key: "9231/udp", value: list of host
    // bindings). Mirrors PortBindings but read-only.
    std::unordered_map<std::string,
                       std::vector<PortBinding>>     ports;

    friend bool operator==(const NetworkSettings&,
                           const NetworkSettings&) = default;
};

// State block from /containers/{id}/json. Times are ISO-8601 strings from
// the daemon; we keep them as strings rather than std::chrono::time_point
// because the daemon returns "0001-01-01T00:00:00Z" sentinel for unset
// fields and parsing those into a chrono type forces a fallible API on
// every caller for no clear benefit. Callers that need durations can
// parse on demand.
struct ContainerState {
    std::string status;        // "running" | "paused" | "exited" | ...
    bool        running{false};
    bool        paused{false};
    bool        restarting{false};
    bool        oomKilled{false};
    bool        dead{false};
    int32_t     exitCode{0};
    std::string error;
    std::string startedAt;     // ISO-8601 timestamp (or sentinel)
    std::string finishedAt;    // ISO-8601 timestamp (or sentinel)

    friend bool operator==(const ContainerState&,
                           const ContainerState&) = default;
};

// Full inspect result. We deliberately surface only the fields the
// controller needs; the upstream JSON has dozens more (Mounts array,
// GraphDriver, HostConfig echo) that nobody upstream of us reads.
struct ContainerInspectResult {
    std::string                                  id;
    std::string                                  name;     // leading "/" stripped
    std::string                                  image;
    std::string                                  imageId;
    std::string                                  created;  // ISO-8601
    ContainerState                               state;
    NetworkSettings                              networkSettings;
    std::unordered_map<std::string, std::string> labels;

    friend bool operator==(const ContainerInspectResult&,
                           const ContainerInspectResult&) = default;
};

// Subset of inspect surfaced from /containers/json. Field names follow the
// list endpoint's response shape (which differs from inspect — e.g. `Names`
// is a JSON array there, `Name` a string in inspect).
struct ContainerSummary {
    std::string                                  id;
    std::vector<std::string>                     names;    // each may carry "/"
    std::string                                  image;
    std::string                                  imageId;
    std::string                                  command;
    int64_t                                      created{0};  // unix seconds
    std::string                                  status;       // free-form
    std::string                                  state;        // "running" etc
    std::unordered_map<std::string, std::string> labels;

    friend bool operator==(const ContainerSummary&,
                           const ContainerSummary&) = default;
};

// ---------- List filter ----------

// Filters mirror Docker's `filters` query param (URL-encoded JSON
// dictionary of arrays). We accept the typed inputs here and let
// client.cpp do the encoding so callers don't have to remember the
// "label=key=value" / "name=substr" / "status=running" syntax.
struct ContainerListFilter {
    bool                                         all{false};   // include stopped
    std::optional<std::string>                   status;       // running|paused|...
    std::optional<std::string>                   name;         // substring match
    std::unordered_map<std::string, std::string> labels;        // key -> value
    std::vector<std::string>                     ids;          // exact ID match

    friend bool operator==(const ContainerListFilter&,
                           const ContainerListFilter&) = default;
};

// ---------- Log options ----------

// Matches /containers/{id}/logs query params. `since` and `until` are
// std::chrono::system_clock::time_point so callers don't have to compute
// unix epoch seconds by hand — client.cpp does that conversion.
struct LogOptions {
    bool                                                       follow{false};
    bool                                                       stdoutStream{true};
    bool                                                       stderrStream{true};
    bool                                                       timestamps{false};
    std::optional<std::chrono::system_clock::time_point>       since;
    std::optional<std::chrono::system_clock::time_point>       until;
    // "all" or "<integer>". We keep it as an optional string because
    // Docker's spec literally accepts both.
    std::optional<std::string>                                 tail;
};

// ---------- TODO: deferred verbs ----------
//
// Not in scope for this milestone:
//   * Image pull/list/inspect       — controller uses one fixed image today.
//   * Network create/inspect/list    — host-network mode bypasses this.
//   * Volume create/list/inspect/rm  — handled outside Docker API for now.
//   * Container exec                 — explicitly denied by socket-proxy.
//   * Container build                — explicitly denied by socket-proxy.
//   * stats stream                   — wired up in a later idle-detection task.

}  // namespace acc::docker
