# Gateway de cuentas (I2). Etapas: base, test (go test en tiempo de ejecución,
# contra el Postgres/Redis de compose), build (binario estático) y runtime.
# Sin directiva "# syntax": las cache mounts las soporta el BuildKit integrado
# y así no se descarga la imagen del frontend.

FROM golang:1.22-alpine AS base
# GOTOOLCHAIN=local: nunca descargar otra versión de Go aunque una dependencia la pida.
ENV GOTOOLCHAIN=local CGO_ENABLED=0
WORKDIR /src

# --- test: "make test" ejecuta "go test -p 1 ./..." en un contenedor de esta etapa.
# Los módulos se descargan en una capa de la imagen (no en una cache mount), porque
# hacen falta en tiempo de ejecución; la capa solo se rehace si cambian go.mod/go.sum.
FROM base AS test
COPY go.mod go.sum* ./
RUN go mod download
COPY . .
CMD ["go", "test", "-p", "1", "./..."]

# --- build: caché de módulos y de compilación de BuildKit (no quedan en la imagen).
FROM base AS build
COPY go.mod go.sum* ./
RUN --mount=type=cache,target=/go/pkg/mod go mod download
COPY . .
RUN --mount=type=cache,target=/go/pkg/mod --mount=type=cache,target=/root/.cache/go-build \
    go build -trimpath -ldflags="-s -w" -o /out/gateway ./cmd/gateway

# --- runtime: alpine mínimo, usuario sin privilegios. wget (busybox) sirve al healthcheck.
FROM alpine:3.20 AS runtime
RUN adduser -D -H -u 10001 gateway
COPY --from=build /out/gateway /usr/local/bin/gateway
USER 10001:10001
EXPOSE 8080
ENTRYPOINT ["/usr/local/bin/gateway"]
