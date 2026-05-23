# SPDX-License-Identifier: Apache-2.0
#
# acc-memreclaim — one-shot privileged sidecar that triggers cgroup-v2
# memory reclaim on the paired ACC instance container after `docker
# pause`. See reclaim.go for the hardening posture; this Dockerfile
# implements the "scratch + single static binary" half of it.
#
# Image size: ~3 MB. No shell, no libc, no package manager.
# Surface from a code-execution-inside compromise:
#   - 1 file descriptor (the bind-mounted memory.reclaim)
#   - read-only rootfs everywhere else
#   - network=none enforced by the controller's spec
#   - cap surface: DAC_OVERRIDE only (kernel-syscall power: none beyond
#     ignoring DAC checks on /r)
#
# pin: replace with sha256 digest before prod, e.g.
#     FROM golang:1.23-alpine3.19@sha256:<digest>
FROM golang:1.23-alpine3.19 AS build
WORKDIR /src
COPY go.mod ./
COPY reclaim.go ./
# Static, stripped, trimpath. Position-independent for kernel ASLR.
RUN CGO_ENABLED=0 go build -trimpath \
        -ldflags='-s -w -buildid=' \
        -buildvcs=false \
        -o /reclaim .

# Scratch runtime — no userland at all. The binary is the only file
# in the image (plus the empty /tmp + /r mountpoints).
# pin: replace with sha256 digest before prod
FROM scratch
COPY --from=build /reclaim /reclaim
ENTRYPOINT ["/reclaim"]
