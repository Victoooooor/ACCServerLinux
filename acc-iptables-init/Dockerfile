# SPDX-License-Identifier: MIT
#
# acc-iptables-init — one-shot container that installs a single iptables
# OUTPUT DNAT rule and exits.
#
# Purpose: redirect accServer.exe's outbound TCP to Kunos's hardcoded lobby
# endpoint (131.153.158.178:909) into the wake-proxy sidecar on the same
# bridge, so the wake-proxy can keep the lobby TCP session alive while the
# instance is paused (see udp-wake-proxy/kunos.go).
#
# Runs in the SHARED network namespace of a "netholder" pause container
# (kubernetes-style). The netholder owns the netns; this container joins it
# via `--network=container:netholder-<id>`, installs the rule, exits. The
# actual instance container also joins the same netns and inherits the rule.
#
# Why a separate container rather than baking iptables into acc-server-wine:
# we keep the long-lived game container at cap_drop ALL. Only this tiny,
# short-lived init has CAP_NET_ADMIN. Compromise window: ~50ms of process
# uptime + the rule logic is fully visible in setup.sh below.
#
# Image is intentionally small — Alpine + iptables + bind-tools (for DNS).
# pin: replace with sha256 digest before prod, e.g. alpine:3.21@sha256:<digest>
FROM alpine:3.21

RUN apk add --no-cache iptables bind-tools

COPY setup.sh /setup.sh
RUN chmod 0755 /setup.sh

# Run as root — CAP_NET_ADMIN required for iptables writes. The container
# exits as soon as setup.sh returns, so the privileged process lifetime is
# bounded to a few milliseconds in practice.
ENTRYPOINT ["/setup.sh"]
