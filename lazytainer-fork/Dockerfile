# M4 supply-chain pin — TODO before production:
#   Replace human-readable tags with digest-pinned references, e.g.:
#     FROM golang:1.23-alpine3.19@sha256:<digest>
#   Resolve with: docker pull golang:1.23-alpine3.19 && \
#     docker inspect --format='{{index .RepoDigests 0}}' golang:1.23-alpine3.19
# pin: replace with sha256 digest before prod, e.g. golang:1.23-alpine3.19@sha256:<digest>
FROM golang:1.23-alpine3.19 as build
RUN apk add --update build-base gcc wget git libpcap-dev
WORKDIR /app
COPY src/* /app/
RUN go mod tidy && \
    CGO_ENABLED=1 go build -trimpath -ldflags="-s -w" -o lazytainer ./...

# M4 supply-chain pin — TODO before production:
#   `alpine` (no tag) resolves to `alpine:latest`, which can silently change
#   on every pull.  Pin to the same Alpine version used in the build stage AND
#   add a digest, e.g.:
#     FROM alpine:3.19@sha256:<digest>
#   Resolve with: docker pull alpine:3.19 && \
#     docker inspect --format='{{index .RepoDigests 0}}' alpine:3.19
# pin: replace with sha256 digest before prod, e.g. alpine:3.19@sha256:<digest>
FROM alpine:3.19
RUN apk add --update libpcap-dev
COPY --from=build /app/lazytainer /app/lazytainer
ENTRYPOINT [ "./app/lazytainer" ]

