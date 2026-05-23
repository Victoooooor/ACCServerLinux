# syntax=docker/dockerfile:1.7
#
# ACC controller — multi-stage build.
#
# Stage 1 (cpp-builder): debian:12 + build tools + Drogon deps.
#                        Drogon itself is vendored via FetchContent.
# Stage 2 (web-builder): node:20-alpine builds the React SPA from web/.
# Stage 3 (runtime):     debian:12-slim + only required shared libs +
#                        controller binary + migrations + SPA dist.
#                        Non-root user (1000:1000). Stripped binary.
#
# Build context: repo root (../ from this file's dir), so both
# `controller/` and `web/` are reachable. The compose stack sets
# `build.context: ..` to match.

############################
# Stage 1 — C++ build
############################
# M4 supply-chain pin — TODO before production:
#   Replace the human-readable tag with a digest-pinned reference, e.g.:
#     FROM debian:12@sha256:<digest>
#   Resolve with: docker pull debian:12 && docker inspect --format='{{index .RepoDigests 0}}' debian:12
# pin: replace with sha256 digest before prod, e.g. debian:12@sha256:<digest>
FROM debian:12 AS cpp-builder

ENV DEBIAN_FRONTEND=noninteractive \
    CCACHE_DIR=/ccache

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        ccache \
        cmake \
        g++ \
        git \
        libbrotli-dev \
        libc-ares-dev \
        libjsoncpp-dev \
        libsqlite3-dev \
        libssl-dev \
        liboath-dev \
        ninja-build \
        pkg-config \
        uuid-dev \
        zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY controller/CMakeLists.txt ./
COPY controller/src ./src
COPY controller/tests ./tests
COPY controller/migrations ./migrations

# Note: --mount=type=cache requires BuildKit. Skipping it keeps the
# Dockerfile compatible with legacy `docker build` / older compose
# wrappers; ccache layer benefit is marginal vs Docker layer cache
# on this image.
RUN cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCONTROLLER_BUILD_TESTS=OFF \
 && cmake --build build --target controller -j"$(nproc)" \
 && strip build/controller

############################
# Stage 2 — SPA build
############################
# M4 supply-chain pin — TODO before production:
#   Replace the human-readable tag with a digest-pinned reference, e.g.:
#     FROM node:20-alpine@sha256:<digest>
#   Resolve with: docker pull node:20-alpine && docker inspect --format='{{index .RepoDigests 0}}' node:20-alpine
# pin: replace with sha256 digest before prod, e.g. node:20-alpine@sha256:<digest>
FROM node:20-alpine AS web-builder

WORKDIR /web

# Install deps first (cached layer)
COPY web/package.json web/package-lock.json ./
RUN npm ci --no-audit --no-fund

# Then sources, then build
COPY web/ ./
RUN npm run build

############################
# Stage 3 — runtime
############################
# M4 supply-chain pin — TODO before production:
#   Replace the human-readable tag with a digest-pinned reference, e.g.:
#     FROM debian:12-slim@sha256:<digest>
#   Resolve with: docker pull debian:12-slim && docker inspect --format='{{index .RepoDigests 0}}' debian:12-slim
# pin: replace with sha256 digest before prod, e.g. debian:12-slim@sha256:<digest>
FROM debian:12-slim AS runtime

ENV DEBIAN_FRONTEND=noninteractive

# Runtime-only shared libs + the bare-minimum tools the container's own
# HEALTHCHECK needs. `wget` (~500 KB, ~250 KB compressed) is the only
# non-library here — used by docker/compose.yml's healthcheck:
#   wget -qO- --tries=1 --timeout=4 http://127.0.0.1:8080/health
# Without it the in-container check exits 127 (command not found) and
# the container reports "unhealthy" even though the API is fine.
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libbrotli1 \
        libc-ares2 \
        libjsoncpp25 \
        liboath0 \
        libsqlite3-0 \
        libssl3 \
        libuuid1 \
        wget \
        zlib1g \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system --gid 1000 controller \
    && useradd  --system --uid 1000 --gid 1000 --home-dir /var/lib/controller \
                --shell /usr/sbin/nologin controller \
    && mkdir -p /var/lib/controller/static \
                /var/lib/controller/data \
                /usr/local/share/controller \
                /srv/acc/binary \
                /srv/acc/cfg \
    && chown -R controller:controller /var/lib/controller \
    && chown -R controller:controller /usr/local/share/controller \
    && chown -R controller:controller /srv/acc

# Controller binary
COPY --from=cpp-builder /src/build/controller /usr/local/bin/controller

# Schema migrations — the binary reads from this path on startup. Kept under
# /usr/local/share so it lives in the image, not on the writable data volume.
COPY --from=cpp-builder /src/migrations /usr/local/share/controller/migrations

# React SPA bundle, built in the web-builder stage. The controller serves
# these statically at / (with SPA fallback to index.html for client-side
# routes), per src/wiring/spa_fallback.cpp.
COPY --from=web-builder --chown=controller:controller \
     /web/dist /var/lib/controller/static

USER controller:controller
WORKDIR /var/lib/controller

EXPOSE 8080

ENTRYPOINT ["/usr/local/bin/controller"]
