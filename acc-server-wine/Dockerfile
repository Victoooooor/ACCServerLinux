# syntax=docker/dockerfile:1.6
#
# acc-server-wine
# ---------------
# Per-instance ACC dedicated server runtime: Windows binary executed
# under Wine64 inside a headless Xvfb display. The ACC binary itself
# is NEVER baked into the image (Kunos licensing); the controller
# mounts it from a host-side directory at run time.
#
# Layout:
#   /opt/server/binary  (RO mount, host:/srv/acc/binary)
#   /opt/server/cfg     (RW named volume, per instance)
#   /opt/server/log     (writable, per instance)
#   /home/acc/.wine     (RW named volume, per instance — prefix cache)
#
# Init: tini PID1 -> entrypoint.sh -> wineboot (cold start) -> wine64 accServer.exe
#
FROM debian:12.8-slim

ARG DEBIAN_FRONTEND=noninteractive

# Single RUN layer for apt: install runtime deps and purge caches.
#
# WHY WineHQ, not Debian's stock wine:
#   Debian 12 ships Wine 8.0 (~2023). ACC dedicated server v256 (current as
#   of this writing) initialises Steam SDK very late in boot, and Wine 8 has
#   known incompatibilities with the Steam wrapper DLLs ACC bundles — server
#   reaches `RegisterToLobby succeeded`, then exits silently. WineHQ's
#   stable channel ships Wine 11.x with NTSYNC support, which fixes both
#   the Steam DLL load path and the cross-thread sync issues that kill the
#   server. The repo is the standard upstream-supported one:
#     https://wiki.winehq.org/Debian
#
# We deliberately skip enabling i386 multiarch: accServer.exe is 64-bit and
# pulling in libwine:i386 + libc6:i386 + a hundred X11 32-bit deps roughly
# doubles the image size for no benefit. Wine will print a one-time
# "wine32 missing" warning at first wineboot — harmless for pure-x64
# prefixes (accServer is x64).
#
# WineHQ ships `wine` and `wine64` launchers in /opt/wine-stable/bin/, so
# we PATH-link them into /usr/bin for compatibility with the existing
# entrypoint + test scripts.
RUN set -eux; \
    # Refresh apt with current Debian patch level — the WineHQ packages
    # depend on the exact gcc-12-base version in stable-updates, not the
    # one in the original debian:12-slim layer.
    apt-get update; \
    apt-get upgrade -y; \
    apt-get install -y --no-install-recommends \
        ca-certificates \
        cabextract \
        gnupg \
        tini \
        winbind \
        wget \
        xvfb; \
    # WineHQ apt source (Debian bookworm channel)
    mkdir -p /etc/apt/keyrings; \
    wget -qO /etc/apt/keyrings/winehq-archive.key \
        https://dl.winehq.org/wine-builds/winehq.key; \
    wget -qO /etc/apt/sources.list.d/winehq-bookworm.sources \
        https://dl.winehq.org/wine-builds/debian/dists/bookworm/winehq-bookworm.sources; \
    # i386 multiarch — winehq-stable metapackage hard-depends on
    # wine-stable-i386 even for x64-only workloads. We tried installing
    # wine-stable-amd64 in isolation: it provides only the loader at
    # /opt/wine-stable/lib/wine/x86_64-unix/wine; no `wineserver`, no
    # `bin/wine` launcher script, no `wineboot`. WineHQ ships those in
    # the i386 package on purpose (multilib support gluing PE32 + PE64
    # code paths). Multiarch adds ~200MB but is the only supported path.
    dpkg --add-architecture i386; \
    apt-get update; \
    apt-get install -y --no-install-recommends winehq-stable; \
    rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*; \
    ln -sf /opt/wine-stable/bin/wine       /usr/bin/wine; \
    ln -sf /opt/wine-stable/bin/wineboot   /usr/bin/wineboot; \
    ln -sf /opt/wine-stable/bin/wineserver /usr/bin/wineserver; \
    # Wine 11 unified `wine` and `wine64` into a single binary; the
    # `wine64` name is gone upstream. Shim it back so entrypoint.sh and
    # docs that say `wine64` keep working unchanged.
    printf '#!/bin/sh\nexec /opt/wine-stable/bin/wine "$@"\n' > /usr/bin/wine64; \
    chmod 0755 /usr/bin/wine64; \
    # Sanity probe.
    wine --version; \
    wine64 --version

# Non-root user matching host UID/GID 1000:1000 (common single-user host setup).
# The controller will pass --user 1000:1000 anyway; baking this in lets the
# image run as non-root by default for ad-hoc testing too.
RUN set -eux; \
    groupadd --gid 1000 acc; \
    useradd --uid 1000 --gid 1000 --home-dir /home/acc --shell /usr/sbin/nologin --create-home acc; \
    mkdir -p /opt/server/binary /opt/server/cfg /opt/server/log /home/acc/.wine; \
    chown -R acc:acc /opt/server /home/acc

# Wine + display tuning
#   WINEDEBUG=-all          : silence wine's chatter (huge log noise reduction)
#   WINEDLLOVERRIDES        : skip .NET / mshtml installer prompts on first boot
#   WINEARCH=win64          : pure 64-bit prefix; accServer.exe is x64
#   WINEPREFIX              : per-instance prefix lives on a named volume
#   DISPLAY=:99             : the Xvfb display entrypoint.sh starts
ENV WINEDEBUG=-all \
    WINEDLLOVERRIDES="mscoree,mshtml=" \
    WINEARCH=win64 \
    WINEPREFIX=/home/acc/.wine \
    DISPLAY=:99

COPY entrypoint.sh /usr/local/bin/entrypoint.sh
RUN chmod 0755 /usr/local/bin/entrypoint.sh

USER acc
WORKDIR /opt/server/cfg

# Game UDP, game TCP, HTTP admin (defaults; controller may re-map by config)
EXPOSE 9231/udp 9232/tcp 9600/tcp

# Liveness check: confirm the ACC TCP admin port is listening.
#
# accServer.exe opens its TCP port (9232 by default, matching the EXPOSE above)
# only after a successful Steam/lobby registration — so a passing check means
# Wine is alive AND the game process reached its ready state. We use bash's
# built-in /dev/tcp redirection to probe the port without requiring nc/curl
# (both absent from the minimal image); bash is present in debian:12-slim.
#
# Tuning rationale:
#   --interval=30s    One probe every 30 s keeps overhead negligible.
#   --timeout=5s      TCP connect on loopback completes in <1 s; 5 s is a
#                     generous allowance for a transiently busy host.
#   --start-period=90s  Wine prefix init + accServer lobby registration takes
#                     20-60 s on cold start; give 90 s before failure counts.
#   --retries=3       Three consecutive misses → unhealthy (daemon restarts the
#                     container if the compose restart policy says so).
#
# The port (9232) is the ACC TCP default and matches the EXPOSEd port above.
# If an operator changes the TCP port in the ACC configuration JSON they can
# override this at build time: docker build --build-arg ACC_TCP_PORT=<port>.
ARG ACC_TCP_PORT=9232
HEALTHCHECK --interval=30s --timeout=5s --start-period=90s --retries=3 \
    CMD bash -c "exec 3<>/dev/tcp/127.0.0.1/${ACC_TCP_PORT} 2>/dev/null"

# tini as PID 1, -g forwards signals to the whole process group so docker
# pause / stop reach Xvfb + wineserver + accServer cleanly.
ENTRYPOINT ["/usr/bin/tini", "-g", "--", "/usr/local/bin/entrypoint.sh"]
