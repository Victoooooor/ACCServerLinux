// SPDX-License-Identifier: MIT
//
// Configuration struct for a single wake-proxy sidecar (SidecarConfig).
//
// See docs/architecture.md "Wake-proxy integration": the controller spawns
// one sidecar container per ACC instance. The sidecar is the UDP/TCP
// wake-proxy: it joins the acc-instances bridge, publishes host ports, and
// forwards game traffic to the paired ACC container by Docker-DNS name
// (acc-instance-<instanceId>). When idle traffic drops below the threshold
// for inactiveTimeout seconds the proxy fires the controller's token-gated
// HTTP pause callback; incoming traffic fires the wake callback.
//
// The proxy locates its target by Docker-DNS name on the shared bridge —
// there are no lazytainer.group.* labels and no label scanning. See
// sidecar.cpp::buildSpec for how each field is mapped to env vars passed
// to the proxy container.
//
// All defaults are taken from architecture.md. Override per-instance where
// the user has tuned them in the UI.

#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace acc::lazytainer {

struct SidecarConfig {
    // UUID of the owning ACC instance — used to derive the sidecar's
    // container name (wake-proxy-<instanceId>) and the Docker-DNS target
    // name (acc-instance-<instanceId>) the proxy forwards traffic to.
    // MUST be unique per instance so two sidecars never collide on
    // `docker create`.
    std::string instanceId;

    // The two host ports the wake-proxy listens on and publishes to the
    // host. The proxy forwards inbound traffic on these ports to the paired
    // ACC instance container on the shared bridge, using the same port
    // numbers on both sides.
    std::uint16_t udpPort{0};
    std::uint16_t tcpPort{0};

    // Docker container id of the ACC instance this sidecar manages.
    // The wake-proxy does NOT use this to locate its target — it resolves
    // the instance by Docker-DNS name (acc-instance-<instanceId>) on the
    // shared bridge. This field is retained for traceability and future
    // use (e.g. logging "sidecar X manages container Y") only; it is not
    // emitted as an env var or label.
    std::string targetContainerId;

    // DEAD under wake-proxy (no pcap/poll); retained until the
    // lazytainer-fork removal task, then delete.
    std::string netInterface{"eth0"};

    // Idle window: with zero qualifying traffic for this duration the
    // sidecar issues `docker pause` on the target. Default 30 minutes
    // matches architecture.md's recommended value (1800 seconds).
    std::chrono::seconds inactiveTimeout{std::chrono::minutes{30}};

    // DEAD under wake-proxy (no pcap/poll); retained until the
    // lazytainer-fork removal task, then delete.
    int minPacketThreshold{5};

    // Optional callback URLs the patched lazytainer fork POSTs to
    // instead of hitting the Docker pause/unpause API directly. When
    // set, the sidecar treats these as authoritative — Docker is
    // touched ONLY by the controller's lifecycle endpoint that the
    // callback hits, which keeps the SQLite `instances.status` column
    // and the actual container state in sync. Leave empty to fall back
    // to upstream lazytainer behaviour (direct Docker API calls — fast
    // but desyncs the controller DB).
    //
    // Typical values are
    //   http://127.0.0.1:8080/api/internal/instances/<id>/pause
    //   http://127.0.0.1:8080/api/internal/instances/<id>/wake
    // The controller's handler validates the X-Lazytainer-Token header
    // against the matching instances row before accepting the verb (see
    // api/instances/handlers.cpp registerInternalVerb).
    std::string pauseCallbackUrl;
    std::string wakeCallbackUrl;

    // Bearer token the patched lazytainer fork includes in the
    // `X-Lazytainer-Token` header on every callback POST. The controller
    // checks the header against `instances.internal_token` for the
    // matching row and 401s on mismatch. The matching column is generated
    // and persisted by InstanceService::create() at the same moment this
    // config is built; rotated when the instance is recreated (sidecar +
    // ACC container both destroyed and respawned with a fresh token).
    // Empty -> callback emitted without the header (legacy compat for
    // pre-0002 rows; the handler accepts NULL-token rows without the
    // header).
    std::string callbackToken;

    // Docker bridge network the wake-proxy and its paired ACC instance
    // share. The proxy resolves acc-instance-<id> via Docker DNS on this
    // network; both containers MUST join the same bridge or the DNS
    // lookup fails and wake-on-packet breaks. Defaults to "acc-instances"
    // (the value created by the compose stack) and is overridden from
    // CONTROLLER_INSTANCE_NETWORK via ServiceDeps::instanceNetwork.
    std::string network{"acc-instances"};

    // DEAD under wake-proxy (no pcap/poll); retained until the
    // lazytainer-fork removal task, then delete.
    std::chrono::seconds pollRate{std::chrono::seconds{5}};
};

}  // namespace acc::lazytainer
