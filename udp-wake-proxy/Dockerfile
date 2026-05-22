# build
FROM golang:1.23-alpine AS build
WORKDIR /src
COPY go.mod ./
COPY *.go ./
RUN CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o /udp-wake-proxy .

# runtime — distroless static, non-root, no shell, no docker access needed
FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=build /udp-wake-proxy /udp-wake-proxy
USER nonroot:nonroot
ENTRYPOINT ["/udp-wake-proxy"]
