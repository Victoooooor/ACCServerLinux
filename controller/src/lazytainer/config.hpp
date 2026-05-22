// SPDX-License-Identifier: MIT
//
// Configuration struct for a single lazytainer sidecar.
//
// See docs/architecture.md "Lazytainer integration": the controller spawns
// one sidecar container per ACC instance to watch UDP/TCP packet counts on
// the host interface and pause/unpause the paired ACC container when idle.
//
// Field semantics map 1:1 to lazytainer's container labels — see
// sidecar.cpp::buildSpec for how each value becomes
// `lazytainer.group.<instanceId>.<knob>`.
//
// All defaults are taken from architecture.md / the upstream lazytainer
// README. Override per-instance where the user has tuned them in the UI.

#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace acc::lazytainer {

struct SidecarConfig {
    // UUID of the owning ACC instance — used to derive the sidecar's
    // container name (lazytainer-<instanceId>) and the lazytainer group
    // label (lazytainer.group=<instanceId>). MUST be unique per instance
    // so two sidecars never collide on `docker create`.
    std::string instanceId;

    // The two host ports lazytainer should watch. They are encoded into
    // the `lazytainer.group.<id>.ports` label as "udp,tcp" — lazytainer
    // counts packets on both and treats any traffic on either as "active".
    std::uint16_t udpPort{0};
    std::uint16_t tcpPort{0};

    // Docker container id of the ACC instance this sidecar should
    // pause/unpause. Lazytainer doesn't address it by id directly; it
    // discovers it through the matching `lazytainer.group=<instanceId>`
    // label that the ACC instance MUST also carry. This field is captured
    // here for traceability + future use (e.g. logging "sidecar X manages
    // container Y") and is not, by itself, emitted as a label.
    //
    // Contract: when the controller's instance CRUD code creates the ACC
    // container, it MUST attach the label `lazytainer.group=<instanceId>`.
    // Without that label the sidecar will run but find no target and log
    // a warning on every poll.
    std::string targetContainerId;

    // Network interface lazytainer sniffs packets on. Default `eth0`
    // matches the typical host-network setup; override for hosts with
    // multi-NIC routing.
    std::string netInterface{"eth0"};

    // Idle window: with zero qualifying traffic for this duration the
    // sidecar issues `docker pause` on the target. Default 30 minutes
    // matches architecture.md's recommended value (1800 seconds).
    std::chrono::seconds inactiveTimeout{std::chrono::minutes{30}};

    // Minimum number of packets per poll interval to be considered
    // "active". 5 is the lazytainer upstream default — keeps stray
    // background scans from holding an instance awake.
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

    // How often lazytainer samples the packet counters. This is the
    // upper bound on wake-from-paused latency: a driver's join packet
    // hits eno2, but the unpause() doesn't fire until the next poll.
    //
    // ACC client's connect timeout is ~10-15s. Default 5s gives a
    // comfortable margin so the FIRST connect attempt succeeds without
    // the driver seeing "server timed out" — they hit "Join", brief
    // wait, race. Higher value = lower CPU on dense hosts but worse
    // first-connect UX. UI exposes this so per-instance tuning is
    // possible.
    std::chrono::seconds pollRate{std::chrono::seconds{5}};
};

}  // namespace acc::lazytainer
