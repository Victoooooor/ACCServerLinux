// SPDX-License-Identifier: Apache-2.0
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

    // Optional override for PROXY_UPSTREAM_HOST. Empty (default) ⇒
    // "acc-instance-<instanceId>" (the current bridged-instance pattern).
    // Set to "netholder-<instanceId>" under the lobby-keepalive flow
    // because the game container has NetworkMode=container:netholder-...
    // and therefore no Docker DNS entry of its own — the netholder owns
    // the bridge endpoint and answers DNS on the shared bridge.
    std::string upstreamHost;

    // DEAD under wake-proxy — unused (full field removal deferred; touches the DTO/web schema).
    std::string netInterface{"eth0"};

    // Idle window: with zero qualifying traffic for this duration the
    // sidecar issues `docker pause` on the target. Default 30 minutes
    // matches architecture.md's recommended value (1800 seconds).
    std::chrono::seconds inactiveTimeout{std::chrono::minutes{30}};

    // DEAD under wake-proxy — unused (full field removal deferred; touches the DTO/web schema).
    int minPacketThreshold{5};

    // Callback URLs the wake-proxy POSTs to on idle/wake events. The
    // controller's handler validates the X-Lazytainer-Token header against
    // `instances.internal_token` for the matching row and 401s on
    // mismatch. The wake-proxy has no Docker socket access; leaving these
    // empty means no callbacks are emitted and DB status will drift.
    //
    // Typical values (bridge model — resolved via Docker DNS):
    //   http://acc-controller:8080/api/internal/instances/<id>/pause
    //   http://acc-controller:8080/api/internal/instances/<id>/wake
    // See api/instances/handlers.cpp registerInternalVerb.
    std::string pauseCallbackUrl;
    std::string wakeCallbackUrl;

    // Per-instance token the wake-proxy includes in the X-Lazytainer-Token
    // header on every callback POST (sidecar -> controller direction).
    // The controller checks it against `instances.internal_token` and
    // 401s on mismatch. Generated and persisted by InstanceService::
    // create(); rotated when the instance is recreated (sidecar + ACC
    // container both destroyed and respawned with a fresh token). Empty
    // -> callback accepted only for legacy NULL-token rows (pre-0002
    // migration).
    std::string callbackToken;

    // SECOND per-instance token — gates the REVERSE direction
    // (controller -> sidecar). The wake-proxy's control_http server at
    // :9091 validates the inbound `X-Lazytainer-Token` against this
    // value; the controller sends `controlToken` (NOT `callbackToken`)
    // in notifyWakeProxyControl. Splitting the two directions closes
    // the confused-deputy from the 2026-05-23 review: an attacker
    // observing the sidecar -> controller token cannot use it to drive
    // a force-pause/wake on any instance. Empty -> no env emitted,
    // wake-proxy's control endpoint stays disabled (legacy pre-0003
    // behaviour where the relay's own idle path was the only driver).
    std::string controlToken;

    // Docker bridge network the wake-proxy and its paired ACC instance
    // share. The proxy resolves acc-instance-<id> via Docker DNS on this
    // network; both containers MUST join the same bridge or the DNS
    // lookup fails and wake-on-packet breaks. Defaults to "acc-instances"
    // (the value created by the compose stack) and is overridden from
    // CONTROLLER_INSTANCE_NETWORK via ServiceDeps::instanceNetwork.
    std::string network{"acc-instances"};

    // DEAD under wake-proxy — unused (full field removal deferred; touches the DTO/web schema).
    std::chrono::seconds pollRate{std::chrono::seconds{5}};
};

}  // namespace acc::lazytainer
