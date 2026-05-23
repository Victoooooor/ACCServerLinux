#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# End-to-end smoke test for ACCServerLinux.
#
# Walks the canonical happy path: bring up the compose stack, log in as the
# bootstrapped admin, create/start/pause/wake/stop/delete an ACC instance,
# verify the Docker side-effects, and tear everything back down.
#
# Each step prints PASS/FAIL with elapsed milliseconds and the script exits
# non-zero on the first failure (set -e). Steps that fundamentally cannot
# run on this host (e.g. Docker not installed) are reported as SKIP rather
# than FAIL — the script always completes and reports what actually ran.
#
# Flags:
#   --keep-stack    Do NOT run `docker compose down -v` at the end. Useful
#                   when a step fails and you want to inspect containers.
#   --no-build      Pass --no-build to `docker compose up`. Speeds up
#                   repeated invocations if the image already exists.
#   --controller-port=N
#                   Host port for the controller (default 8080).
#   --no-cleanup-env
#                   Skip restoring the original .env file even if we
#                   backed it up. Default is to restore on exit.
#
# Exit status:
#   0  all steps PASS (SKIPs do not fail the run)
#   1  at least one step FAIL'd or the script aborted

set -euo pipefail

# -----------------------------------------------------------------------------
# Config / args
# -----------------------------------------------------------------------------
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOCKER_DIR="$REPO_ROOT/docker"
ENV_FILE="$DOCKER_DIR/.env"
ENV_BACKUP=""               # set if we back it up

KEEP_STACK=0
NO_BUILD=0
NO_CLEANUP_ENV=0
CONTROLLER_PORT=8080
ADMIN_PASSWORD="smoke-admin-pass-please-rotate"

for arg in "$@"; do
    case "$arg" in
        --keep-stack)            KEEP_STACK=1 ;;
        --no-build)              NO_BUILD=1 ;;
        --no-cleanup-env)        NO_CLEANUP_ENV=1 ;;
        --controller-port=*)     CONTROLLER_PORT="${arg#*=}" ;;
        --help|-h)
            sed -n '4,30p' "$0"
            exit 0
            ;;
        *)
            echo "unknown flag: $arg" >&2
            exit 2
            ;;
    esac
done

BASE_URL="http://127.0.0.1:${CONTROLLER_PORT}"
COOKIE_JAR="$(mktemp -t acc-smoke-cookies.XXXXXX)"

# -----------------------------------------------------------------------------
# Pretty-printing helpers. No third-party deps; works on a vanilla bash.
# -----------------------------------------------------------------------------
COLOR_RESET=$'\033[0m'
COLOR_GREEN=$'\033[0;32m'
COLOR_RED=$'\033[0;31m'
COLOR_YELLOW=$'\033[0;33m'
COLOR_CYAN=$'\033[0;36m'

declare -a STEP_NAMES=()
declare -a STEP_RESULTS=()   # PASS|FAIL|SKIP
declare -a STEP_NOTES=()
declare -a STEP_MILLIS=()
TOTAL_FAIL=0
TOTAL_SKIP=0
TOTAL_PASS=0

now_ms() {
    # gnu date supports %N; on macOS we'd need perl, but the target is linux.
    date +%s%3N
}

record() {
    local name="$1" result="$2" note="${3:-}" elapsed="${4:-0}"
    STEP_NAMES+=("$name")
    STEP_RESULTS+=("$result")
    STEP_NOTES+=("$note")
    STEP_MILLIS+=("$elapsed")
    case "$result" in
        PASS) TOTAL_PASS=$((TOTAL_PASS+1));
              printf "  %sPASS%s %s (%dms)" "$COLOR_GREEN" "$COLOR_RESET" "$name" "$elapsed"
              [[ -n "$note" ]] && printf " — %s" "$note"
              printf "\n" ;;
        SKIP) TOTAL_SKIP=$((TOTAL_SKIP+1));
              printf "  %sSKIP%s %s — %s\n" "$COLOR_YELLOW" "$COLOR_RESET" "$name" "$note" ;;
        FAIL) TOTAL_FAIL=$((TOTAL_FAIL+1));
              printf "  %sFAIL%s %s (%dms)" "$COLOR_RED" "$COLOR_RESET" "$name" "$elapsed"
              [[ -n "$note" ]] && printf " — %s" "$note"
              printf "\n" ;;
    esac
}

# Run a command, capture stdout/stderr, time it, and record the step.
# Usage:
#   step "name" command args...
# Pass FAIL_ON_NONZERO=0 to record a SKIP instead of FAIL on non-zero exit.
step() {
    local name="$1"; shift
    local start end elapsed rc
    start=$(now_ms)
    set +e
    local out
    out="$("$@" 2>&1)"
    rc=$?
    set -e
    end=$(now_ms)
    elapsed=$((end - start))
    if [[ $rc -eq 0 ]]; then
        record "$name" PASS "" "$elapsed"
    else
        # First line of stderr/output is usually the most useful note.
        local note="$(printf '%s' "$out" | head -n 1 | cut -c1-200)"
        record "$name" FAIL "${note:-exit $rc}" "$elapsed"
        printf '%s\n' "$out" >&2
        return 1
    fi
}

step_skip() {
    local name="$1" reason="$2"
    record "$name" SKIP "$reason" 0
}

# -----------------------------------------------------------------------------
# Cleanup hook — restores .env, tears down stack unless --keep-stack.
# -----------------------------------------------------------------------------
cleanup() {
    local exit_rc=$?
    if [[ -n "$ENV_BACKUP" && -f "$ENV_BACKUP" && $NO_CLEANUP_ENV -eq 0 ]]; then
        mv -f "$ENV_BACKUP" "$ENV_FILE"
        echo "  restored $ENV_FILE from backup"
    elif [[ -n "$ENV_BACKUP" && -f "$ENV_BACKUP" ]]; then
        echo "  --no-cleanup-env: original .env left at $ENV_BACKUP"
    fi
    rm -f "$COOKIE_JAR"
    if [[ $KEEP_STACK -eq 0 && -n "${STACK_UP:-}" ]]; then
        echo "  tearing down compose stack..."
        ( cd "$DOCKER_DIR" && docker compose down -v --remove-orphans ) \
            >/dev/null 2>&1 || true
    elif [[ $KEEP_STACK -eq 1 ]]; then
        echo "  --keep-stack: leaving compose stack running"
    fi
    print_summary
    # Preserve the original exit status; if anything failed inside the run
    # we already returned non-zero, otherwise summarise based on FAIL count.
    if [[ $exit_rc -eq 0 && $TOTAL_FAIL -gt 0 ]]; then
        exit 1
    fi
    exit "$exit_rc"
}
trap cleanup EXIT

print_summary() {
    local total=${#STEP_NAMES[@]}
    echo
    echo "============================================================"
    printf "Smoke summary: %d step(s) — %sPASS%s %d  %sFAIL%s %d  %sSKIP%s %d\n" \
        "$total" \
        "$COLOR_GREEN" "$COLOR_RESET" "$TOTAL_PASS" \
        "$COLOR_RED"   "$COLOR_RESET" "$TOTAL_FAIL" \
        "$COLOR_YELLOW" "$COLOR_RESET" "$TOTAL_SKIP"
    echo "============================================================"
}

# -----------------------------------------------------------------------------
# Preflight: docker availability
# -----------------------------------------------------------------------------
echo "${COLOR_CYAN}== ACCServerLinux smoke test ==${COLOR_RESET}"
echo "  repo : $REPO_ROOT"
echo "  base : $BASE_URL"
echo

HAVE_DOCKER=0
HAVE_COMPOSE=0
if command -v docker >/dev/null 2>&1; then
    if docker info >/dev/null 2>&1; then
        HAVE_DOCKER=1
        if docker compose version >/dev/null 2>&1; then
            HAVE_COMPOSE=1
        fi
    fi
fi

# -----------------------------------------------------------------------------
# Step 1 — bring up the stack
# -----------------------------------------------------------------------------
if [[ $HAVE_DOCKER -eq 0 ]]; then
    step_skip "stack-up" "docker not installed / daemon unreachable"
elif [[ $HAVE_COMPOSE -eq 0 ]]; then
    step_skip "stack-up" "'docker compose' plugin not installed (docker-compose v1 alone is not enough)"
else
    # Back up an existing .env so we don't clobber operator-set values.
    if [[ -f "$ENV_FILE" ]]; then
        ENV_BACKUP="$(mktemp -t acc-smoke-env-backup.XXXXXX)"
        cp -a "$ENV_FILE" "$ENV_BACKUP"
    fi
    # Compose .env with the smoke values. We start from .env.example so the
    # other comments / formatting are preserved.
    {
        if [[ -f "$DOCKER_DIR/.env.example" ]]; then
            cat "$DOCKER_DIR/.env.example"
        fi
        echo
        echo "# === smoke-test override ==="
        echo "CONTROLLER_FIRST_ADMIN_USERNAME=admin"
        echo "CONTROLLER_FIRST_ADMIN_PASSWORD=${ADMIN_PASSWORD}"
        echo "CONTROLLER_HTTP_PORT=${CONTROLLER_PORT}"
        echo "CONTROLLER_LOG_LEVEL=info"
        # Same-path bind mounts: pick host dirs that exist + are writable by
        # the controller (uid 1000). Defaults to repo's server/server/ for
        # the binary and /tmp/acc-cfg-smoke for per-instance cfg subdirs.
        ACC_BIN="${ACC_BINARY_HOST_PATH:-${REPO_ROOT}/server/server}"
        ACC_CFG="${ACC_CFG_HOST_PATH:-/tmp/acc-cfg-smoke}"
        mkdir -p "$ACC_CFG" 2>/dev/null || true
        chmod 777 "$ACC_CFG" 2>/dev/null || true
        echo "ACC_BINARY_HOST_PATH=${ACC_BIN}"
        echo "ACC_CFG_HOST_PATH=${ACC_CFG}"
    } > "$ENV_FILE"

    UP_ARGS=(up -d)
    [[ $NO_BUILD -eq 0 ]] && UP_ARGS+=(--build)
    if step "stack-up" bash -c "cd '$DOCKER_DIR' && docker compose ${UP_ARGS[*]}"; then
        STACK_UP=1
    fi
fi

# -----------------------------------------------------------------------------
# Step 2 — wait for /health
# -----------------------------------------------------------------------------
if [[ "${STACK_UP:-0}" -eq 1 ]]; then
    wait_health() {
        local start now_t deadline
        start=$(date +%s); deadline=$((start + 60))
        while (( $(date +%s) < deadline )); do
            if curl -fsS --max-time 2 "$BASE_URL/health" >/dev/null 2>&1; then
                return 0
            fi
            sleep 1
        done
        return 1
    }
    if ! step "health-ready" wait_health; then
        # Health never came up; everything downstream is going to fail.
        # Skip them rather than spamming failures.
        SKIP_DOWNSTREAM=1
    fi
else
    step_skip "health-ready" "stack didn't come up"
    SKIP_DOWNSTREAM=1
fi

# -----------------------------------------------------------------------------
# Helpers for API steps
# -----------------------------------------------------------------------------
api_login() {
    local body code
    body="$(curl -sS -c "$COOKIE_JAR" -w "%{http_code}" \
        -o /tmp/acc-smoke-login.json \
        -X POST "$BASE_URL/api/login" \
        -H 'Content-Type: application/json' \
        -d "{\"username\":\"admin\",\"password\":\"${ADMIN_PASSWORD}\"}")" || return 1
    code="$body"
    [[ "$code" == "200" ]] || { echo "login http=$code body=$(cat /tmp/acc-smoke-login.json)"; return 1; }
    grep -q acc_controller_session "$COOKIE_JAR" || { echo "no session cookie set"; return 1; }
}

api_me() {
    local body code
    code="$(curl -sS -b "$COOKIE_JAR" -o /tmp/acc-smoke-me.json -w "%{http_code}" \
        "$BASE_URL/api/me")" || return 1
    [[ "$code" == "200" ]] || { echo "/api/me http=$code"; return 1; }
    grep -q '"username":"admin"' /tmp/acc-smoke-me.json || { echo "username mismatch: $(cat /tmp/acc-smoke-me.json)"; return 1; }
    grep -q '"role":"admin"'     /tmp/acc-smoke-me.json || { echo "role mismatch: $(cat /tmp/acc-smoke-me.json)"; return 1; }
}

create_payload() {
    # Minimal-but-valid InstanceConfig: monza, 8-car limit, empty entrylist.
    # The server fills the rest with struct defaults; settings.serverName
    # is the practical floor (we set it so accServer would actually boot).
    cat <<'JSON'
{
  "name": "smoke-instance",
  "config": {
    "configuration": {
      "configVersion": 1,
      "udpPort": 9231,
      "tcpPort": 9232,
      "maxConnections": 8,
      "registerToLobby": 0,
      "lanDiscovery": 0,
      "publicIP": ""
    },
    "settings": {
      "configVersion": 1,
      "serverName": "smoke-test",
      "password": "racepw",
      "adminPassword": "adminpw",
      "spectatorPassword": "specpw",
      "trackMedalsRequirement": 0,
      "safetyRatingRequirement": -1,
      "racecraftRatingRequirement": -1,
      "ignorePrematureDisconnects": 0,
      "dumpLeaderboards": 0,
      "isRaceLocked": 1,
      "randomizeTrackWhenEmpty": 0,
      "maxCarSlots": 8,
      "centralEntryListPath": "",
      "shortFormationLap": 0,
      "allowAutoDQ": 1,
      "dumpEntryList": 0,
      "formationLapType": 3,
      "carGroup": "FreeForAll"
    },
    "event": {
      "configVersion": 1,
      "track": "monza",
      "preRaceWaitingTimeSeconds": 30,
      "sessionOverTimeSeconds": 120,
      "ambientTemp": 22,
      "cloudLevel": 0.3,
      "rain": 0.0,
      "weatherRandomness": 1,
      "sessions": [
        {"hourOfDay": 10, "dayOfWeekend": 3, "timeMultiplier": 1, "sessionType": "P", "sessionDurationMinutes": 10},
        {"hourOfDay": 14, "dayOfWeekend": 3, "timeMultiplier": 1, "sessionType": "R", "sessionDurationMinutes": 20}
      ],
      "metaData": "smoke",
      "postQualySeconds": 10,
      "postRaceSeconds": 15,
      "simracerWeatherConditions": 0,
      "isFixedConditionQualification": 0
    },
    "eventRules": {
      "configVersion": 1,
      "qualifyStandingType": 1,
      "pitWindowLengthSec": -1,
      "driverStintTimeSec": -1,
      "mandatoryPitstopCount": 0,
      "maxTotalDrivingTime": -1,
      "maxDriversCount": 1,
      "isRefuellingAllowedInRace": true,
      "isRefuellingTimeFixed": false,
      "isMandatoryPitstopRefuellingRequired": false,
      "isMandatoryPitstopTyreChangeRequired": false,
      "isMandatoryPitstopSwapDriverRequired": false,
      "tyreSetCount": 50
    },
    "entrylist": {
      "configVersion": 1,
      "entries": [],
      "forceEntryList": 0
    },
    "assistRules": {
      "configVersion": 1,
      "stabilityControlLevelMax": 100,
      "disableAutosteer": 0,
      "disableAutoLights": 0,
      "disableAutoWiper": 0,
      "disableAutoEngineStart": 0,
      "disableAutoPitLimiter": 0,
      "disableAutoGear": 0,
      "disableAutoClutch": 0,
      "disableIdealLine": 0
    },
    "bop": {"configVersion": 1, "entries": []}
  }
}
JSON
}

INSTANCE_ID=""

api_create_instance() {
    local code
    code="$(create_payload | curl -sS -b "$COOKIE_JAR" \
        -o /tmp/acc-smoke-create.json -w "%{http_code}" \
        -X POST "$BASE_URL/api/instances" \
        -H 'Content-Type: application/json' \
        -d @-)" || return 1
    [[ "$code" == "201" ]] || { echo "create http=$code body=$(cat /tmp/acc-smoke-create.json)"; return 1; }
    # Pull id out via grep (no jq dep). The DTO emits id inside summary{...}.
    INSTANCE_ID="$(grep -oE '"id":"[^"]+"' /tmp/acc-smoke-create.json | head -n1 | sed 's/.*"id":"//;s/"$//')"
    [[ -n "$INSTANCE_ID" ]] || { echo "no id in create response"; return 1; }
    grep -q '"udpPort"' /tmp/acc-smoke-create.json || { echo "no udpPort in response"; return 1; }
    echo "id=$INSTANCE_ID"
}

api_post_action() {
    local verb="$1" expected="${2:-200}"
    local code
    code="$(curl -sS -b "$COOKIE_JAR" \
        -o /tmp/acc-smoke-action.json -w "%{http_code}" \
        -X POST "$BASE_URL/api/instances/${INSTANCE_ID}/${verb}")" || return 1
    [[ "$code" == "$expected" ]] || { echo "$verb http=$code body=$(cat /tmp/acc-smoke-action.json)"; return 1; }
}

api_delete_instance() {
    local code
    code="$(curl -sS -b "$COOKIE_JAR" \
        -o /tmp/acc-smoke-delete.txt -w "%{http_code}" \
        -X DELETE "$BASE_URL/api/instances/${INSTANCE_ID}")" || return 1
    [[ "$code" == "204" ]] || { echo "delete http=$code body=$(cat /tmp/acc-smoke-delete.txt)"; return 1; }
}

verify_container_exists() {
    local count
    # Match the instance container by name. The wake-proxy sidecar shares the
    # acc.controller.instance_id label, so a label filter would return 2.
    count="$(docker ps -a --filter "name=acc-instance-${INSTANCE_ID}" --format '{{.ID}}' | wc -l)"
    [[ "$count" == "1" ]] || { echo "expected 1 instance container, found $count"; return 1; }
}

verify_sidecar_exists() {
    local count
    count="$(docker ps -a --filter "name=wake-proxy-${INSTANCE_ID}" --format '{{.ID}}' | wc -l)"
    [[ "$count" -ge "1" ]] || { echo "expected wake-proxy sidecar, found $count"; return 1; }
}

verify_container_paused() {
    local state
    state="$(docker ps -a --filter "name=acc-instance-${INSTANCE_ID}" --format '{{.Status}}' | head -n1)"
    [[ "$state" == *"Paused"* ]] || { echo "instance not paused: '$state'"; return 1; }
}

verify_container_running() {
    local state
    state="$(docker ps -a --filter "name=acc-instance-${INSTANCE_ID}" --format '{{.Status}}' | head -n1)"
    [[ "$state" == Up* ]] || { echo "instance not running: '$state'"; return 1; }
}

verify_container_stopped() {
    local count
    # Check the instance specifically; the wake-proxy sidecar lives until delete.
    count="$(docker ps --filter "name=acc-instance-${INSTANCE_ID}" --format '{{.ID}}' | wc -l)"
    [[ "$count" == "0" ]] || { echo "instance still running"; return 1; }
}

verify_container_gone() {
    local count
    count="$(docker ps -a --filter "label=acc.controller.instance_id=${INSTANCE_ID}" --format '{{.ID}}' | wc -l)"
    [[ "$count" == "0" ]] || { echo "container still exists"; return 1; }
}

# -----------------------------------------------------------------------------
# Steps 3-13: the API journey
# -----------------------------------------------------------------------------
if [[ "${SKIP_DOWNSTREAM:-0}" -eq 1 ]]; then
    for n in login api-me create-instance verify-acc-container verify-sidecar \
             start-instance pause-instance verify-paused wake-instance \
             stop-instance verify-stopped delete-instance verify-gone; do
        step_skip "$n" "no live controller"
    done
else
    step "login"             api_login
    step "api-me"            api_me
    if step "create-instance"  api_create_instance; then
        # step() runs in $() subshell, so INSTANCE_ID set inside api_create_instance
        # doesn't propagate back. Re-extract from the response file in parent scope.
        INSTANCE_ID="$(grep -oE '"id":"[^"]+"' /tmp/acc-smoke-create.json | head -n1 | sed 's/.*"id":"//;s/"$//')"
        step "verify-acc-container" verify_container_exists  || true
        step "verify-sidecar"       verify_sidecar_exists    || true
        step "start-instance"       api_post_action start    || true
        step "pause-instance"       api_post_action pause    || true
        step "verify-paused"        verify_container_paused  || true
        step "wake-instance"        api_post_action wake     || true
        step "stop-instance"        api_post_action stop     || true
        step "verify-stopped"       verify_container_stopped || true
        step "delete-instance"      api_delete_instance      || true
        step "verify-gone"          verify_container_gone    || true
    else
        for n in verify-acc-container verify-sidecar start-instance \
                 pause-instance verify-paused wake-instance stop-instance \
                 verify-stopped delete-instance verify-gone; do
            step_skip "$n" "create-instance failed"
        done
    fi
fi

# Final exit handled in cleanup trap.
