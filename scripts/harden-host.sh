#!/usr/bin/env bash
# harden-host.sh
#
# Host-level firewall and user-namespace hardening for the ACCServerLinux stack.
# Closes the critical C1 host-root path described in docs/audit-security-selfhosted.md.
#
# Background (WHY this is needed):
#   ACC game instances run with --network=host so game UDP traffic skips NAT.
#   The Docker socket-proxy is published on 127.0.0.1:2375 so lazytainer
#   sidecars (uid 0, host-net) can reach it for container discovery.
#   Host-network containers share the host loopback, so a compromised game
#   process (uid 1000 inside the container) can reach 127.0.0.1:2375 too.
#   The Tecnativa proxy allows CONTAINERS=1 + POST=1, meaning
#   POST /containers/create with Binds:["/:/host"], Privileged:true is valid —
#   followed by /start — giving host root from inside the game container.
#
# Fix #1 (this script, always):
#   iptables OUTPUT rules rejecting loopback TCP:2375 from uid 1000.
#   - The game binary is pinned to uid 1000 (image USER acc + capDrop:ALL +
#     no-new-privileges — it cannot change uid).
#   - lazytainer sidecars run as root (uid 0) → not affected.
#   - The controller talks to the proxy via the internal bridge DNS name,
#     not via loopback → not affected.
#   Check-before-insert keeps runs idempotent (no duplicate rules).
#
# Fix #2 (this script, --apply-userns flag):
#   Adds {"userns-remap":"default"} to /etc/docker/daemon.json.
#   Provides defence-in-depth: even if the firewall is bypassed, a created
#   container's "root" maps to an unprivileged host uid, and
#   --privileged + host-bind escalation is refused/neutered by the kernel.
#   WARNING: enabling userns-remap remaps UID/GID inside all containers.
#   Existing named volumes and bind-mount ownership may need adjustment.
#   Always re-test instance spawn (`scripts/smoke-test.sh`) after enabling.
#
# Fix #3 (not implemented here, deferred):
#   Make the lazytainer fork Docker-free so the 127.0.0.1:2375 publish can
#   be removed entirely. See docs/audit-security-selfhosted.md § C1.
#
# Usage:
#   sudo scripts/harden-host.sh                   # firewall rules only (default)
#   sudo scripts/harden-host.sh --apply-userns    # also write daemon.json
#   sudo scripts/harden-host.sh --help
#
# Re-runnable: iptables check-before-insert; daemon.json write is idempotent
# when the remap key is already present.
#
# Prerequisites:
#   iptables, ip6tables (usually in iptables package)
#   python3 or jq (only if --apply-userns is used, for daemon.json editing)
#
# Exit codes:
#   0  success (rules installed / already present; userns guidance printed)
#   1  missing prerequisite, bad argument, or must be run as root
#   2  iptables command failed
#   3  daemon.json write failed (--apply-userns only)
set -euo pipefail

# --- Resolve repo paths -------------------------------------------------------
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." >/dev/null 2>&1 && pwd)"

# --- Args ---------------------------------------------------------------------
APPLY_USERNS=0
for arg in "$@"; do
    case "$arg" in
        --apply-userns) APPLY_USERNS=1 ;;
        --help|-h)
            sed -n '2,55p' "$0"
            exit 0
            ;;
        *)
            echo "[harden-host] error: unknown argument: $arg" >&2
            echo "  Run with --help for usage." >&2
            exit 1
            ;;
    esac
done

# --- Require root -------------------------------------------------------------
if [[ "$(id -u)" -ne 0 ]]; then
    echo "[harden-host] error: this script must run as root (try: sudo $0 $*)" >&2
    exit 1
fi

# --- Check prerequisites ------------------------------------------------------
for cmd in iptables ip6tables; do
    command -v "$cmd" >/dev/null 2>&1 \
        || { echo "[harden-host] error: '$cmd' not found — install iptables" >&2; exit 1; }
done

# --- Fix #1: iptables OUTPUT rules for uid 1000 on loopback:2375 -------------
#
# How loopback rules work:
#   Packets from host-network containers to 127.0.0.1 are locally-generated
#   from the host kernel's perspective, so they traverse the OUTPUT chain.
#   The 'owner' module matches on the UID of the process that created the
#   socket — uid 1000 is the game process uid, pinned by the container image.
#
RULE_ARGS=(-o lo -p tcp --dport 2375 -m owner --uid-owner 1000 -j REJECT)

echo "[harden-host] checking IPv4 OUTPUT rule for uid 1000 → 127.0.0.1:2375..."
if iptables -C OUTPUT "${RULE_ARGS[@]}" 2>/dev/null; then
    echo "[harden-host]   already present — skipping insert."
else
    echo "[harden-host]   inserting rule."
    iptables -A OUTPUT "${RULE_ARGS[@]}" \
        || { echo "[harden-host] error: iptables -A failed" >&2; exit 2; }
    echo "[harden-host]   IPv4 rule inserted."
fi

echo "[harden-host] checking IPv6 OUTPUT rule for uid 1000 → lo:2375..."
if ip6tables -C OUTPUT "${RULE_ARGS[@]}" 2>/dev/null; then
    echo "[harden-host]   already present — skipping insert."
else
    echo "[harden-host]   inserting rule."
    ip6tables -A OUTPUT "${RULE_ARGS[@]}" \
        || { echo "[harden-host] error: ip6tables -A failed" >&2; exit 2; }
    echo "[harden-host]   IPv6 rule inserted."
fi

echo
echo "[harden-host] Fix #1 complete: uid 1000 is now blocked from reaching 127.0.0.1:2375."
echo "  Game containers cannot initiate Docker API calls via the socket-proxy."
echo "  lazytainer sidecars (uid 0) and the controller (bridge DNS) are unaffected."
echo
echo "  IMPORTANT: iptables rules are not persistent across reboots by default."
echo "  To persist them, install 'iptables-persistent' (Debian/Ubuntu) or"
echo "  'iptables' systemd service (Arch) and save the ruleset:"
echo "    Debian/Ubuntu: sudo netfilter-persistent save"
echo "    Arch:          sudo iptables-save > /etc/iptables/iptables.rules"
echo "                   sudo ip6tables-save > /etc/iptables/ip6tables.rules"
echo "                   sudo systemctl enable --now iptables ip6tables"
echo

# --- Fix #2: Docker userns-remap guidance / application ----------------------
DAEMON_JSON="/etc/docker/daemon.json"

if [[ $APPLY_USERNS -eq 0 ]]; then
    echo "[harden-host] Fix #2: Docker userns-remap (guidance only; not applied)."
    echo
    echo "  Defence-in-depth recommendation: enable Docker user-namespace remapping."
    echo "  This maps the 'root' uid inside containers to an unprivileged host uid,"
    echo "  neutering Privileged+bind-mount escalation even if Fix #1 is bypassed."
    echo
    echo "  To apply manually, add the following to $DAEMON_JSON:"
    echo '    {"userns-remap": "default"}'
    echo "  Then restart Docker: sudo systemctl restart docker"
    echo
    echo "  WARNING: userns-remap changes uid/gid mapping for ALL containers."
    echo "  Bind-mount directories (ACC_BINARY_HOST_PATH, ACC_CFG_HOST_PATH) may"
    echo "  need ownership adjustment. Re-run scripts/smoke-test.sh afterwards."
    echo
    echo "  To let this script apply userns-remap automatically, re-run with:"
    echo "    sudo $0 --apply-userns"
else
    echo "[harden-host] Fix #2: applying Docker userns-remap to $DAEMON_JSON..."
    echo
    echo "  WARNING: this will restart Docker. All running containers will stop."
    read -r -p "  Continue? [y/N] " confirm
    case "$confirm" in
        [yY]|[yY][eE][sS]) ;;
        *)
            echo "[harden-host] Aborted. Fix #2 not applied."
            echo "  Re-run with --apply-userns and answer 'y' when ready."
            exit 0
            ;;
    esac

    # Check for python3 or jq to merge JSON safely.
    MERGE_TOOL=""
    if command -v python3 >/dev/null 2>&1; then
        MERGE_TOOL="python3"
    elif command -v jq >/dev/null 2>&1; then
        MERGE_TOOL="jq"
    else
        echo "[harden-host] error: python3 or jq required to safely edit $DAEMON_JSON" >&2
        echo "  Install one and retry, or edit the file manually:" >&2
        echo '    {"userns-remap": "default"}' >&2
        exit 3
    fi

    # Check if userns-remap is already set.
    if [[ -f "$DAEMON_JSON" ]] && grep -q '"userns-remap"' "$DAEMON_JSON"; then
        echo "[harden-host]   'userns-remap' key already present in $DAEMON_JSON — skipping write."
    else
        # Merge {"userns-remap":"default"} into existing daemon.json (or create it).
        if [[ "$MERGE_TOOL" == "python3" ]]; then
            python3 - "$DAEMON_JSON" <<'PYEOF'
import sys, json, os

path = sys.argv[1]
data = {}
if os.path.exists(path) and os.path.getsize(path) > 0:
    with open(path) as f:
        data = json.load(f)

data["userns-remap"] = "default"

tmp = path + ".harden-host.tmp"
with open(tmp, "w") as f:
    json.dump(data, f, indent=2)
    f.write("\n")
os.replace(tmp, path)
print(f"[harden-host]   wrote {path}")
PYEOF
        else
            # jq path
            if [[ -f "$DAEMON_JSON" && "$(wc -c < "$DAEMON_JSON")" -gt 0 ]]; then
                TMP_JSON=$(mktemp)
                jq '. + {"userns-remap": "default"}' "$DAEMON_JSON" > "$TMP_JSON" \
                    || { echo "[harden-host] error: jq merge failed" >&2; rm -f "$TMP_JSON"; exit 3; }
                mv "$TMP_JSON" "$DAEMON_JSON"
            else
                printf '{"userns-remap": "default"}\n' > "$DAEMON_JSON"
            fi
            echo "[harden-host]   wrote $DAEMON_JSON"
        fi
    fi

    echo "[harden-host]   restarting Docker daemon..."
    if command -v systemctl >/dev/null 2>&1; then
        systemctl restart docker \
            || { echo "[harden-host] error: 'systemctl restart docker' failed" >&2; exit 3; }
    else
        echo "[harden-host] error: systemctl not found — restart Docker manually." >&2
        exit 3
    fi

    echo "[harden-host] Fix #2 complete: userns-remap=default is active."
    echo
    echo "  IMPORTANT next steps:"
    echo "    1. Verify that ACC instance containers still start:"
    echo "         bash ${REPO_ROOT}/scripts/smoke-test.sh"
    echo "    2. Check ownership of bind-mount dirs (ACC_BINARY_HOST_PATH,"
    echo "       ACC_CFG_HOST_PATH) — the Docker subordinate uid range may differ"
    echo "       from what the container expects. Adjust with chown if needed."
    echo "    3. See 'docker info | grep -i userns' to confirm remapping is active."
fi

echo
echo "[harden-host] Done. C1 host-root path mitigations applied."
echo "  See docs/audit-security-selfhosted.md § C1 for full context and Fix #3"
echo "  (Docker-free lazytainer, deferred) which closes the loopback publish entirely."
