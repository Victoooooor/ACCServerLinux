# M4 supply-chain pin — TODO before production:
#   Replace human-readable tags with digest-pinned references, e.g.:
#     FROM golang:1.23-alpine3.19@sha256:<digest>
#   Resolve with: docker pull golang:1.23-alpine3.19 && \
#     docker inspect --format='{{index .RepoDigests 0}}' golang:1.23-alpine3.19
# pin: replace with sha256 digest before prod, e.g. golang:1.23-alpine3.19@sha256:<digest>
FROM golang:1.23-alpine3.19 AS build
WORKDIR /src
COPY go.mod ./
COPY *.go ./
RUN CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o /udp-wake-proxy .

# M4 supply-chain pin — TODO before production:
#   `gcr.io/distroless/static-debian12:nonroot` (no digest) can silently change.
#   Pin to a digest, e.g.:
#     FROM gcr.io/distroless/static-debian12:nonroot@sha256:<digest>
#   Resolve with: docker pull gcr.io/distroless/static-debian12:nonroot && \
#     docker inspect --format='{{index .RepoDigests 0}}' gcr.io/distroless/static-debian12:nonroot
# pin: replace with sha256 digest before prod, e.g. gcr.io/distroless/static-debian12:nonroot@sha256:<digest>
# runtime — distroless static, non-root, no shell, no docker access needed
FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=build /udp-wake-proxy /udp-wake-proxy
USER nonroot:nonroot
ENTRYPOINT ["/udp-wake-proxy"]
