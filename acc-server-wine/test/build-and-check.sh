#!/usr/bin/env bash
# build-and-check.sh — build the acc-server-wine image and run minimal
# runtime sanity checks. Designed for local dev / CI.
#
# Checks performed:
#   1. Image builds.
#   2. wine64 --version runs inside the image.
#   3. Running with no binary mounted prints the expected error and exits 1.
#
# Cleanup is best-effort; the script removes the dev tag on exit unless
# KEEP_IMAGE=1 is set.

set -euo pipefail

IMAGE_TAG="${IMAGE_TAG:-acc-server-wine:dev}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
# Some daemons (e.g. rootless / restricted bridge) can't resolve external
# DNS during build. Set DOCKER_NETWORK=host to work around it.
DOCKER_NETWORK="${DOCKER_NETWORK:-}"
NETWORK_ARG=""
if [ -n "${DOCKER_NETWORK}" ]; then
    NETWORK_ARG="--network ${DOCKER_NETWORK}"
fi

cleanup() {
    if [ "${KEEP_IMAGE:-0}" != "1" ]; then
        docker rmi -f "${IMAGE_TAG}" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

echo "==> Building ${IMAGE_TAG} from ${HERE}"
# shellcheck disable=SC2086
docker build ${NETWORK_ARG} -t "${IMAGE_TAG}" "${HERE}"

echo "==> Reporting image size"
docker image inspect "${IMAGE_TAG}" --format '{{.Size}}' \
    | awk '{ printf "    %.1f MB\n", $1 / 1024 / 1024 }'

echo "==> Verifying wine64 --version works inside the image"
# Override entrypoint so we don't go through xvfb/wineboot for this probe.
WINE_VERSION="$(docker run --rm ${NETWORK_ARG} --entrypoint /usr/bin/wine64 "${IMAGE_TAG}" --version)"
echo "    wine64 reports: ${WINE_VERSION}"

echo "==> Verifying entrypoint fails gracefully with no binary mounted"
# Capture stderr; the entrypoint logs there. Exit code should be 1.
set +e
# shellcheck disable=SC2086
NO_BIN_OUT="$(docker run --rm ${NETWORK_ARG} "${IMAGE_TAG}" 2>&1)"
NO_BIN_RC=$?
set -e
echo "    exit code: ${NO_BIN_RC}"
if [ "${NO_BIN_RC}" -ne 1 ]; then
    echo "FAIL: expected exit code 1 (binary missing), got ${NO_BIN_RC}" >&2
    echo "--- output ---" >&2
    echo "${NO_BIN_OUT}" >&2
    exit 1
fi
if ! echo "${NO_BIN_OUT}" | grep -q "accServer.exe not found"; then
    echo "FAIL: expected 'accServer.exe not found' in output" >&2
    echo "--- output ---" >&2
    echo "${NO_BIN_OUT}" >&2
    exit 1
fi
echo "    entrypoint reported missing binary as expected"

echo "==> All checks passed"
