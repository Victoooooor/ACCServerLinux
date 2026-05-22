#!/usr/bin/env bash
# install-acc-server.sh
#
# Downloads the Windows ACC Dedicated Server (Steam AppID 1430110) into
# ./server/ via steamcmd with the Windows-platform override, then writes
# the resolved absolute path to docker/.env so `docker compose up` picks
# it up without further manual editing.
#
# Re-runnable: validates the existing install if accServer.exe is already
# present; `--force` re-downloads from scratch.
#
# Prereqs (Arch):  sudo pacman -S steamcmd
#         Debian:  apt install steamcmd  (or build from AUR-equivalent)
#
# Usage:
#   scripts/install-acc-server.sh                       # interactive login
#   scripts/install-acc-server.sh victor__zz            # explicit username
#   scripts/install-acc-server.sh victor__zz --force    # blow away + re-download
#
# Exit codes:
#   0  ok
#   1  missing prereq or invalid arg
#   2  steamcmd failed (auth, network, manifest)
set -euo pipefail

# --- Resolve repo paths ------------------------------------------------------
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." >/dev/null 2>&1 && pwd)"
INSTALL_DIR="${REPO_ROOT}/server"
ENV_FILE="${REPO_ROOT}/docker/.env"

# --- Args --------------------------------------------------------------------
STEAM_USER="${1:-}"
FORCE=0
for arg in "$@"; do
    case "$arg" in
        --force) FORCE=1 ;;
        --help|-h)
            sed -n '2,28p' "$0"
            exit 0
            ;;
        *)
            if [[ -z "$STEAM_USER" || "$STEAM_USER" == "--"* ]]; then
                STEAM_USER="$arg"
            fi
            ;;
    esac
done

if [[ -z "$STEAM_USER" ]]; then
    read -r -p "Steam username: " STEAM_USER
fi
[[ -n "$STEAM_USER" ]] || { echo "error: Steam username required" >&2; exit 1; }

command -v steamcmd >/dev/null 2>&1 \
    || { echo "error: steamcmd not on PATH (try 'sudo pacman -S steamcmd')" >&2; exit 1; }

# --- Determine final paths ---------------------------------------------------
# SteamCMD's depot layout drops accServer.exe one level deeper than
# +force_install_dir, in $INSTALL_DIR/server/.
ACC_BINARY_DIR="${INSTALL_DIR}/server"
ACC_BINARY="${ACC_BINARY_DIR}/accServer.exe"

# --- Maybe-skip if already present -------------------------------------------
if [[ -f "$ACC_BINARY" && $FORCE -eq 0 ]]; then
    echo "[install-acc-server] accServer.exe already present at:"
    echo "  $ACC_BINARY"
    echo "  (use --force to re-download)"
else
    if [[ $FORCE -eq 1 && -d "$INSTALL_DIR" ]]; then
        echo "[install-acc-server] --force: removing existing $INSTALL_DIR"
        rm -rf "$INSTALL_DIR"
    fi

    mkdir -p "$INSTALL_DIR"
    echo "[install-acc-server] downloading via steamcmd (Steam Guard 2FA may prompt)..."
    steamcmd \
        +@sSteamCmdForcePlatformType windows \
        +force_install_dir "$INSTALL_DIR" \
        +login "$STEAM_USER" \
        +app_update 1430110 validate \
        +quit \
        || { echo "error: steamcmd failed" >&2; exit 2; }

    [[ -f "$ACC_BINARY" ]] \
        || { echo "error: steamcmd reported success but $ACC_BINARY is missing" >&2; exit 2; }
fi

echo "[install-acc-server] binary OK at: $ACC_BINARY"

# --- Mirror Steam runtime DLLs next to accServer.exe -------------------------
# SteamCMD's install layout puts steamclient*.dll / tier0_s*.dll / etc. at
# $INSTALL_DIR/*.dll, one directory above accServer.exe (at
# $INSTALL_DIR/server/accServer.exe). Wine's DLL search path is the .exe
# directory first, so accServer can't find them where they live.
#
# Symlinks DO NOT survive bind-mounting the inner `server/` dir into the
# instance container (the target of `../foo.dll` lands outside the mount).
# Copy the DLLs alongside accServer.exe so a flat bind of `server/server/`
# still finds them. Idempotent: skip files that are already up to date.
shopt -s nullglob || true
DLLS_MIRRORED=0
for dll in "$INSTALL_DIR"/*.dll; do
    dest="${ACC_BINARY_DIR}/$(basename "$dll")"
    if [[ ! -f "$dest" || "$dll" -nt "$dest" ]]; then
        cp -f "$dll" "$dest"
        DLLS_MIRRORED=$((DLLS_MIRRORED + 1))
    fi
done
echo "[install-acc-server] mirrored ${DLLS_MIRRORED} runtime DLL(s) into ${ACC_BINARY_DIR}/"

# --- Write / update docker/.env ----------------------------------------------
mkdir -p "$(dirname "$ENV_FILE")"
if [[ ! -f "$ENV_FILE" ]]; then
    if [[ -f "${ENV_FILE}.example" ]]; then
        cp "${ENV_FILE}.example" "$ENV_FILE"
        echo "[install-acc-server] seeded $ENV_FILE from .env.example"
    else
        : > "$ENV_FILE"
    fi
fi

# Upsert ACC_BINARY_HOST_PATH (absolute, no trailing slash)
ABS_PATH="$(realpath "$ACC_BINARY_DIR")"
if grep -qE '^ACC_BINARY_HOST_PATH=' "$ENV_FILE"; then
    # Replace existing line in-place.
    sed -i.bak -E "s|^ACC_BINARY_HOST_PATH=.*|ACC_BINARY_HOST_PATH=${ABS_PATH}|" "$ENV_FILE"
    rm -f "${ENV_FILE}.bak"
else
    printf '\nACC_BINARY_HOST_PATH=%s\n' "$ABS_PATH" >> "$ENV_FILE"
fi
echo "[install-acc-server] set ACC_BINARY_HOST_PATH=${ABS_PATH} in ${ENV_FILE}"

# --- Make sure ACC_CFG_HOST_PATH exists too ----------------------------------
# Default if missing: $REPO_ROOT/server-cfg (host-owned, writable by uid 1000).
if ! grep -qE '^ACC_CFG_HOST_PATH=' "$ENV_FILE"; then
    DEFAULT_CFG="${REPO_ROOT}/server-cfg"
    printf 'ACC_CFG_HOST_PATH=%s\n' "$DEFAULT_CFG" >> "$ENV_FILE"
    echo "[install-acc-server] set ACC_CFG_HOST_PATH=${DEFAULT_CFG} in ${ENV_FILE}"
fi

CFG_PATH="$(grep -E '^ACC_CFG_HOST_PATH=' "$ENV_FILE" | tail -n1 | cut -d= -f2-)"
mkdir -p "$CFG_PATH"
if [[ "$(stat -c '%u' "$CFG_PATH")" != "1000" ]]; then
    echo "[install-acc-server] $CFG_PATH not owned by uid 1000."
    echo "  Run: sudo chown 1000:1000 '$CFG_PATH'"
fi

echo
echo "Done. Next:"
echo "  cd docker && docker compose up -d --build"
echo
echo "Before exposing this stack to the public internet, harden the host:"
echo "  sudo scripts/harden-host.sh          # C1 firewall fix (uid-1000 → socket-proxy)"
echo "  sudo scripts/harden-host.sh --apply-userns  # also enable Docker userns-remap"
echo "  See docs/audit-security-selfhosted.md for full details."
