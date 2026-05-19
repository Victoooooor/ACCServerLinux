#!/bin/sh
# entrypoint.sh — boot Xvfb, ensure a Wine prefix exists, exec accServer.exe.
#
# Runs as user `acc`. Anything written must land on a path owned by acc or
# on one of the mounted RW volumes (/opt/server/cfg, /opt/server/log,
# /home/acc/.wine).
#
# Exit codes:
#   0   wine exited cleanly (rare; ACC server runs until killed)
#   1   accServer.exe missing from the binary mount
#   2   xvfb failed to start
#   3   wineboot --init failed
#
set -eu

XVFB_DISPLAY="${DISPLAY:-:99}"
XVFB_SCREEN_GEOMETRY="${XVFB_SCREEN_GEOMETRY:-1024x768x16}"
BIN_DIR="/opt/server/binary"
BIN_EXE="${BIN_DIR}/accServer.exe"
CFG_DIR="/opt/server/cfg"
LOG_DIR="/opt/server/log"
WINE_PREFIX="${WINEPREFIX:-/home/acc/.wine}"

log() {
    # Prepend a marker so these lines stand out from wine/accServer output.
    printf '[entrypoint] %s\n' "$*" >&2
}

start_xvfb() {
    if pgrep -f "Xvfb ${XVFB_DISPLAY}" >/dev/null 2>&1; then
        log "Xvfb already running on ${XVFB_DISPLAY}"
        return 0
    fi
    # docker restart does NOT wipe the writable layer, so any X lockfile left
    # by a previous crashing wine64 process persists and blocks Xvfb on
    # restart with "Server is already active for display <n>". Clear them
    # before launch (paths are root-owned in some images; rm -f tolerates that).
    display_num="${XVFB_DISPLAY#:}"
    rm -f "/tmp/.X${display_num}-lock" "/tmp/.X11-unix/X${display_num}" 2>/dev/null || true
    log "starting Xvfb on ${XVFB_DISPLAY} (${XVFB_SCREEN_GEOMETRY})"
    # -nolisten tcp: refuse remote X clients; -ac: skip host-based access checks
    # (irrelevant here since we're the only client, but quiets warnings).
    Xvfb "${XVFB_DISPLAY}" -screen 0 "${XVFB_SCREEN_GEOMETRY}" -nolisten tcp -ac &
    XVFB_PID=$!
    # Poll for the X socket up to ~5s. /tmp/.X11-unix/X<n>.
    socket="/tmp/.X11-unix/X${XVFB_DISPLAY#:}"
    i=0
    while [ $i -lt 50 ]; do
        if [ -S "${socket}" ]; then
            log "Xvfb ready (pid=${XVFB_PID})"
            return 0
        fi
        # 100ms increments
        sleep 0.1
        i=$((i + 1))
    done
    log "ERROR: Xvfb failed to create ${socket}"
    return 2
}

init_wine_prefix() {
    # system.reg appears after wineboot --init completes successfully.
    if [ -f "${WINE_PREFIX}/system.reg" ]; then
        log "wine prefix already initialized at ${WINE_PREFIX}"
        return 0
    fi
    log "initializing wine prefix at ${WINE_PREFIX} (cold start, ~15-30s)"
    # wineboot --init creates the prefix synchronously, but spawns wineserver
    # in the background. wineserver -w waits for it to finish so subsequent
    # wine64 invocations don't race the still-initializing prefix.
    if ! wineboot --init; then
        log "ERROR: wineboot --init failed"
        return 3
    fi
    wineserver -w || true
    log "wine prefix initialized"
}

check_binary() {
    if [ ! -f "${BIN_EXE}" ]; then
        log "ERROR: ${BIN_EXE} not found."
        log "Mount the ACC dedicated server directory to ${BIN_DIR} (read-only),"
        log "e.g. -v /srv/acc/binary:${BIN_DIR}:ro"
        log "The binary must be obtained via Steam (app id 1430110) — it is"
        log "deliberately not bundled in this image for licensing reasons."
        return 1
    fi
    log "found ${BIN_EXE}"
}

# --- main ---------------------------------------------------------------

# Make sure writable dirs exist on first boot of a fresh volume.
mkdir -p "${CFG_DIR}" "${LOG_DIR}" "${WINE_PREFIX}"

start_xvfb
init_wine_prefix
check_binary

# accServer expects its install-dir layout: parent dir contains `cfg/`,
# `log/`, `results/`. The handbook (III.1) places the server in
# Steam\steamapps\common\Assetto Corsa Competizione\server, and the
# binary reads configs at `./cfg/<file>.json` relative to cwd. Our cfg
# bind is at /opt/server/cfg, so cwd must be /opt/server (the parent)
# for `./cfg/*.json` to resolve to our files.
cd /opt/server
log "exec wine64 ${BIN_EXE} (cwd=$(pwd))"
# exec so tini sees wine64 as the supervised PID; signals propagate correctly.
exec wine64 "${BIN_EXE}"
