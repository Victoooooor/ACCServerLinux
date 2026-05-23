#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Install one iptables OUTPUT DNAT rule that redirects accServer.exe's
# outbound TCP to Kunos's hardcoded lobby endpoint into the wake-proxy
# sidecar on the same bridge.
#
# Runs inside the shared network namespace of a netholder pause container
# (joined via Docker's `--network=container:netholder-<instance-id>`). The
# rule persists in that netns for the netholder's entire lifetime — the
# actual instance container, which also joins the netholder's netns, sees
# the rule for free without holding NET_ADMIN itself.
#
# Idempotent: safe to re-run (we add the rule only if not already present).
#
# Required env:
#   WAKE_PROXY_HOST   Docker DNS name of the wake-proxy sidecar (resolved
#                     on the shared bridge — typically "wake-proxy-<uuid>").
#
# Optional env:
#   KUNOS_IP          target IP to intercept (default 131.153.158.178)
#   KUNOS_PORT        target TCP port (default 909)
#   WAKE_PROXY_PORT   wake-proxy's KUNOS_RELAY_LISTEN port (default 9090)
#
# Exits 0 on success, non-zero on any failure. The controller waits for
# this exit before starting the instance container.

set -eu

: "${WAKE_PROXY_HOST:?WAKE_PROXY_HOST is required (Docker DNS name of the wake-proxy sidecar)}"
: "${KUNOS_IP:=131.153.158.178}"
: "${KUNOS_PORT:=909}"
: "${WAKE_PROXY_PORT:=9090}"

# Resolve via the netns's own DNS resolver (Docker's embedded DNS, since the
# netholder joined a user-defined bridge). Retry briefly so we don't race
# the wake-proxy's network attachment on cold start.
relay_ip=""
for attempt in 1 2 3 4 5; do
    relay_ip="$(getent hosts "$WAKE_PROXY_HOST" 2>/dev/null | awk 'NR==1 {print $1}')"
    [ -n "$relay_ip" ] && break
    sleep 1
done
if [ -z "$relay_ip" ]; then
    echo "iptables-init: failed to resolve $WAKE_PROXY_HOST after 5 attempts" >&2
    exit 1
fi

# Idempotency: -C tests for an existing rule with these exact match params;
# if absent, -A appends it. This lets the same init container be re-run
# safely (e.g., on instance restart) without stacking duplicate rules.
if iptables -t nat -C OUTPUT -p tcp -d "$KUNOS_IP" --dport "$KUNOS_PORT" \
        -j DNAT --to-destination "${relay_ip}:${WAKE_PROXY_PORT}" 2>/dev/null; then
    echo "iptables-init: rule already present"
    exit 0
fi

iptables -t nat -A OUTPUT -p tcp -d "$KUNOS_IP" --dport "$KUNOS_PORT" \
    -j DNAT --to-destination "${relay_ip}:${WAKE_PROXY_PORT}"

echo "iptables-init: ${KUNOS_IP}:${KUNOS_PORT} -> ${relay_ip}:${WAKE_PROXY_PORT}"
