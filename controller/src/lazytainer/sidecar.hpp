// SPDX-License-Identifier: MIT
//
// Lazytainer sidecar lifecycle manager.
//
// One SidecarManager talks to one acc::docker::Client and orchestrates the
// `lazytainer-<instanceId>` containers paired with each ACC server. The
// manager owns:
//   * Building the ContainerCreateSpec (labels + caps + mounts) that
//     turns vanilla lazytainer into the per-instance watchdog architecture.md
//     describes.
//   * spawn / recreate / destroy, all returning drogon::Task so they
//     compose with the rest of the controller's async machinery.
//   * isRunning probe for callers that want to refuse to update an
//     instance's config when its sidecar is unhealthy.
//
// The manager is intentionally stateless beyond its Client reference and
// imageRef — sidecar state of record is the SQLite `instances.sidecar_container_id`
// column, written by the caller after spawn() returns.
//
// Threading: same rules as acc::docker::Client. Methods are safe to call
// concurrently from any Drogon event loop; the underlying HttpClient is
// shared_ptr-managed.

#pragma once

#include "docker/client.hpp"
#include "docker/types.hpp"
#include "lazytainer/config.hpp"

#include <drogon/utils/coroutine.h>

#include <string>
#include <string_view>

namespace acc::lazytainer {

// Resource limits applied to each sidecar container. Defaults match the
// CONTROLLER_SIDECAR_* environment variables documented in config.hpp.
// Zero means "daemon default" (unlimited) for each field.
struct SidecarResourceLimits {
    int64_t memoryBytes{64LL * 1024 * 1024};  // 64 MiB
    int64_t nanoCpus{100'000'000LL};           // 0.1 CPU
    int64_t pidsLimit{64LL};
};

class SidecarManager {
public:
    // Default image ref points at acc-lazytainer:latest — our local fork
    // of vmorganp/Lazytainer with a small patch (in lazytainer-fork/)
    // that honors LAZYTAINER_SELF_NAME env so self-discovery works under
    // --network=host. Upstream relies on os.Hostname()-matches-container-
    // short-id which breaks because Docker sets the container's hostname
    // to the HOST's hostname in host-network mode. See docs/known-issues.md
    // and SidecarManager::buildSpec for the matching env wiring.
    //
    // Build from this repo: `cd lazytainer-fork && docker build -t acc-lazytainer:latest .`
    // logMaxSize / logMaxFiles: json-file logging driver limits emitted as
    // HostConfig.LogConfig on every sidecar container (M1 disk cap fix).
    // Defaults match ControllerConfig::containerLogMaxSize/Files.
    explicit SidecarManager(
        acc::docker::Client&  docker,
        std::string           imageRef    = "acc-lazytainer:latest",
        SidecarResourceLimits limits      = {},
        std::string           logMaxSize  = "10m",
        std::string           logMaxFiles = "3");

    // Non-copyable, non-movable: the manager holds a Client& reference,
    // so moving it would invalidate the bound docker_ in callers.
    SidecarManager(const SidecarManager&)            = delete;
    SidecarManager& operator=(const SidecarManager&) = delete;
    SidecarManager(SidecarManager&&)                 = delete;
    SidecarManager& operator=(SidecarManager&&)      = delete;
    ~SidecarManager()                                = default;

    // Create + start a sidecar for the given instance.
    // Returns the Docker container id of the new sidecar.
    //
    // On failure throws acc::docker::DockerError or its subclasses —
    // callers should treat DockerConflict on "name already taken" as
    // "stale sidecar from a previous run; destroy + retry".
    drogon::Task<std::string> spawn(const SidecarConfig& cfg);

    // Replace an existing sidecar with one built from `newCfg`. Implemented
    // as destroy(old) + spawn(new) — there is no in-place Docker mutation
    // for labels/env in the Engine API, so a recreate is the only way to
    // change inactiveTimeout, ports, etc.
    //
    // Returns the new sidecar's container id.
    drogon::Task<std::string> recreate(std::string_view      oldSidecarId,
                                       const SidecarConfig& newCfg);

    // Stop + remove a sidecar. Idempotent: a 404 from either call is
    // swallowed (the caller's goal — "make it gone" — is already true).
    drogon::Task<void> destroy(std::string_view sidecarId);

    // True iff the sidecar container's state is "running" (not paused,
    // not exited). A paused sidecar would be a bug — lazytainer is the
    // pauser, never the pausee — so we treat any non-running state as
    // "unhealthy" for the manager's purposes.
    drogon::Task<bool> isRunning(std::string_view sidecarId);

    // Visible to tests so the label/cap/network/mount shape can be
    // asserted without needing a Docker daemon. Production code calls
    // this only through spawn().
    [[nodiscard]] acc::docker::ContainerCreateSpec buildSpec(
        const SidecarConfig& cfg) const;

private:
    acc::docker::Client&  docker_;
    std::string           imageRef_;
    SidecarResourceLimits limits_;
    std::string           logMaxSize_;
    std::string           logMaxFiles_;
};

}  // namespace acc::lazytainer
