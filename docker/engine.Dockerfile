# Motor de Cataclysm-DDA en Linux (servidor dedicado co-op). Contexto: raiz del
# repositorio (ver .dockerignore).
#   docker build --target build -f docker/engine.Dockerfile -t cdda-engine:build .
# Se compila con -j1: la maquina virtual de Docker tiene poca memoria.
# Sin directiva "# syntax": las cache mounts las soporta el BuildKit integrado.

FROM debian:13.8-slim AS toolchain
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates ccache cmake g++ libncurses-dev libpq-dev libssl-dev ninja-build pkg-config zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

# --- source: solo lo que necesita la configuracion y la compilacion.
FROM toolchain AS source
WORKDIR /src
COPY CMakeLists.txt cmake_uninstall.cmake.in ./
COPY CMakeModules ./CMakeModules
COPY lang/CMakeLists.txt ./lang/CMakeLists.txt
COPY data/CMakeLists.txt ./data/CMakeLists.txt
COPY src ./src
# Sin git en la imagen, src/version.cmake no escribe la version y src/version.cpp
# necesita VERSION: se genera aqui.
ARG CDDA_VERSION=linux-docker
RUN printf '// NOLINT(cata-header-guard)\n#define VERSION "%s"\n' "$CDDA_VERSION" > src/version.h

# --- build: ccache y el directorio de CMake son cache mounts; sobreviven a un RUN
# fallido o interrumpido, asi que repetir la orden reanuda la compilacion.
# CMAKE_CXX_FLAGS es el mismo que usa la compilacion de Windows (MSYS2).
FROM source AS build
ENV CCACHE_DIR=/ccache CCACHE_MAXSIZE=3G
RUN --mount=type=cache,id=cdda-engine-ccache,target=/ccache \
    --mount=type=cache,id=cdda-engine-cmake,target=/build \
    cmake -S /src -B /build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS=-Wno-maybe-uninitialized \
        -DCURSES=ON -DTILES=OFF -DSOUND=OFF -DNET=ON -DDB=ON \
        -DDYNAMIC_LINKING=ON -DTESTS=OFF -DLOCALIZE=OFF -DBACKTRACE=OFF \
    && cmake --build /build --target cataclysm-server cataclysm-probe -j1 -- -k 20 \
    && mkdir -p /out \
    && cp /build/src/cataclysm-server /build/src/cataclysm-probe /out/

# --- selftest: autotests del motor sin base de datos (infra/engine-linux-selftests.sh).
# Solo bibliotecas de ejecucion; data/ se copia aqui. Sin secretos, sin red.
FROM debian:13.8-slim AS selftest
RUN apt-get update \
    && apt-get install -y --no-install-recommends libncursesw6 libpq5 libssl3t64 zlib1g \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/ /usr/local/bin/
# Los autotests piden ejecutarse "desde la raiz del repo": data/ y el fuente que
# --ticket-selftest inspecciona (src/server_ticket.cpp) en /repo.
WORKDIR /repo
COPY data ./data
COPY src/server_ticket.cpp ./src/server_ticket.cpp
