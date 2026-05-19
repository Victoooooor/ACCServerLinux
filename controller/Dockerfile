# syntax=docker/dockerfile:1.7
#
# ACC controller — multi-stage build.
#
# Stage 1 (builder): debian:12 + build tools + Drogon deps.
#                    Drogon itself is vendored via FetchContent.
# Stage 2 (runtime): debian:12-slim + only required shared libs.
#                    Non-root user (1000:1000). Stripped binary.

############################
# Stage 1 — build
############################
FROM debian:12 AS builder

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
        ninja-build \
        pkg-config \
        uuid-dev \
        zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY src ./src
COPY tests ./tests
COPY migrations ./migrations

RUN --mount=type=cache,target=/ccache \
    cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCONTROLLER_BUILD_TESTS=OFF \
 && cmake --build build --target controller -j"$(nproc)" \
 && strip build/controller

############################
# Stage 2 — runtime
############################
FROM debian:12-slim AS runtime

ENV DEBIAN_FRONTEND=noninteractive

# Runtime-only shared libs. Keep this list narrow.
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libbrotli1 \
        libc-ares2 \
        libjsoncpp25 \
        libsqlite3-0 \
        libssl3 \
        libuuid1 \
        zlib1g \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system --gid 1000 controller \
    && useradd  --system --uid 1000 --gid 1000 --home-dir /var/lib/controller \
                --shell /usr/sbin/nologin controller \
    && mkdir -p /var/lib/controller/static \
                /var/lib/controller/data \
                /usr/local/share/controller \
    && chown -R controller:controller /var/lib/controller \
    && chown -R controller:controller /usr/local/share/controller

COPY --from=builder /src/build/controller /usr/local/bin/controller

# Schema migrations — the binary reads from this path on startup. Kept under
# /usr/local/share so it lives in the image, not on the writable data volume.
COPY --from=builder /src/migrations /usr/local/share/controller/migrations

# Note: the SPA bundle (web/dist) is intentionally NOT copied here. The web/
# tree lives in a separate top-level directory and is currently not part of
# this multi-stage build. To ship the SPA, either:
#   (a) Add a third stage that runs `npm ci && npm run build` in /web and
#       copies the resulting dist/ into /var/lib/controller/static, OR
#   (b) Build the SPA out-of-band and bind-mount it over /var/lib/controller/static.
# Until then, the controller serves a placeholder index.html via the SPA
# fallback handler (see src/wiring/spa_fallback.cpp); REST + WS endpoints
# remain fully functional.

USER controller:controller
WORKDIR /var/lib/controller

EXPOSE 8080

ENTRYPOINT ["/usr/local/bin/controller"]
