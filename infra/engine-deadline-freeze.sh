#!/usr/bin/env bash
# PostgreSQL REAL congelado (docker pause) contra el plazo de consulta del cliente (I4, Task 3).
#   bash infra/engine-deadline-freeze.sh [--via red|anfitrion|windows]
# Ejecuta `cataclysm-server --db-deadline-selftest` con DEADLINE_LIVE=1 y la cadena del rol del motor
# contra cdda_test (solo `select 1`: no escribe nada). Cuando el autotest imprime FREEZE-NOW congela el
# postgres de cdda-infra (docker pause) y cuando imprime UNFREEZE-NOW lo descongela; el trap lo
# descongela SIEMPRE (EXIT/INT/TERM). Nunca para, borra ni reinicia contenedores. El autotest da 3 s tras
# cada marca (este guion reacciona en ~0,2 s + lo que tarde docker pause).
#   --via red        (por defecto) imagen Linux IMAGE en la red de compose, directo a postgres:5432
#   --via anfitrion  imagen Linux IMAGE contra host.docker.internal:<PG_PORT> (proxy de puertos de
#                    Docker Desktop: el par TCP sigue vivo durante la congelación, como en I3)
#   --via windows    build-client/src/cataclysm-server.exe por 127.0.0.1:<PG_PORT>
set -u
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
IMAGE="${IMAGE:-cdda-engine:selftest}"
PG_CONTAINER="${PG_CONTAINER:-cdda-infra-postgres-1}"
NETWORK="${NETWORK:-cdda-infra_default}"
via=red
while [ $# -gt 0 ]; do
  case "$1" in
    --via) [ $# -ge 2 ] || { echo "uso: $0 [--via red|anfitrion|windows]"; exit 2; }; via="$2"; shift 2 ;;
    *) echo "uso: $0 [--via red|anfitrion|windows]"; exit 2 ;;
  esac
done
case "$via" in red|anfitrion|windows) ;; *) echo "--via red|anfitrion|windows"; exit 2 ;; esac

say() { printf '[deadline-freeze] %s\n' "$*"; }
WORK="$(mktemp -d)"
PAUSED=0
unfreeze() { if [ "$PAUSED" = "1" ]; then docker unpause "$PG_CONTAINER" >/dev/null 2>&1 && PAUSED=0; fi; }
cleanup() { unfreeze; [ -n "${CHILD:-}" ] && kill "$CHILD" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT
trap 'exit 130' INT TERM

docker exec "$PG_CONTAINER" true >/dev/null 2>&1 || { say "el contenedor $PG_CONTAINER no responde"; exit 1; }
if [ "$via" = windows ]; then
  [ -x "$ROOT/build-client/src/cataclysm-server.exe" ] || { say "falta build-client/src/cataclysm-server.exe"; exit 1; }
  # shellcheck disable=SC2016
  RUN=( bash "$HERE/engine-env.sh" --db cdda_test -- sh -c 'DEADLINE_LIVE=1 exec ./build-client/src/cataclysm-server.exe --db-deadline-selftest' )
else
  docker image inspect "$IMAGE" >/dev/null 2>&1 || { say "falta la imagen $IMAGE (docker build --target selftest ...)"; exit 1; }
  if [ "$via" = red ]; then
    sub='s#@127\.0\.0\.1:[0-9]*/#@postgres:5432/#'; net="--network $NETWORK"
  else
    sub='s#@127\.0\.0\.1:#@host.docker.internal:#'; net=""
  fi
  # La cadena solo existe en el entorno de los hijos (nunca en argv ni en pantalla).
  RUN=( bash "$HERE/engine-env.sh" --db cdda_test -- sh -c \
        "DATABASE_URL=\$(printf %s \"\$DATABASE_URL\" | sed '$sub'); export DATABASE_URL; exec docker run --rm $net -e DATABASE_URL -e DEADLINE_LIVE=1 $IMAGE cataclysm-server --db-deadline-selftest" )
fi

LOG="$WORK/out.log"
( cd "$ROOT" && "${RUN[@]}" < /dev/null > "$LOG" 2>&1 ) &
CHILD=$!
froze=0; thawed=0; start=$(date +%s)
while kill -0 "$CHILD" 2>/dev/null; do
  if [ $froze = 0 ] && grep -q 'FREEZE-NOW' "$LOG"; then
    docker pause "$PG_CONTAINER" >/dev/null && PAUSED=1 && froze=1 && say "postgres congelado (docker pause)"
  fi
  if [ $froze = 1 ] && [ $thawed = 0 ] && grep -q 'UNFREEZE-NOW' "$LOG"; then
    unfreeze; thawed=1; say "postgres descongelado"
  fi
  [ $(( $(date +%s) - start )) -gt 300 ] && { say "más de 300 s: se aborta"; break; }
  sleep 0.2
done
wait "$CHILD" 2>/dev/null; rc=$?
unfreeze
cat "$LOG"
# El healthcheck falla durante la congelación: se espera (<= 90 s) a que vuelva a healthy.
for _ in $(seq 1 90); do
  health="$(docker inspect -f '{{.State.Health.Status}}' "$PG_CONTAINER" 2>/dev/null)"
  [ "$health" = healthy ] && break
  sleep 1
done
say "via=$via rc=$rc postgres=${health:-?}"
if [ $rc -eq 0 ] && grep -q '^RESULT: PASS' "$LOG" && grep -q 'step 10/10 OK' "$LOG"; then
  say "RESULT: PASS"; exit 0
fi
say "RESULT: FAIL"; exit 1
