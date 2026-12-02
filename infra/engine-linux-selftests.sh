#!/usr/bin/env bash
# Autotests del motor SIN base de datos dentro de un contenedor Linux (I4, Task 2).
#   make -C infra engine-linux-selftests      (o: bash infra/engine-linux-selftests.sh)
# Imagen: docker build --target selftest -f docker/engine.Dockerfile -t cdda-engine:selftest .
#   (se construye aqui si no existe; IMAGE=... para otra). data/ va dentro de la imagen
#   (stage selftest, en /repo = directorio de trabajo); solo el fichero de vectores se monta (ro).
# Cada autotest: contenedor propio (--rm, --network none, sin secretos ni BD), --user-dir
# temporal dentro del contenedor, limite de tiempo y vigilante (docker kill si se cuelga).
set -u
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
IMAGE="${IMAGE:-cdda-engine:selftest}"
VECTORS="$ROOT/infra/gateway/testdata/ticket_vectors.json"
LOGDIR="$(mktemp -d)"
trap 'rm -rf "$LOGDIR"' EXIT

[ -f "$VECTORS" ] || { echo "[engine-linux-selftests] falta $VECTORS"; exit 1; }
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "[engine-linux-selftests] construyendo $IMAGE"
    (cd "$ROOT" && docker build --target selftest -f docker/engine.Dockerfile -t "$IMAGE" .) || exit 1
fi

# nombre:argumento:limite_en_segundos
TESTS="headless:--headless-selftest:900
world:--world-selftest:900
avatars:--avatars-selftest:900
zones:--zones-selftest:1200
headless-mode:--headless-mode-selftest:900
ticket:--ticket-selftest:300
deadline:--db-deadline-selftest:300"

rows=""; fail=0
for t in $TESTS; do
    name="${t%%:*}"; rest="${t#*:}"; arg="${rest%%:*}"; limit="${rest##*:}"
    cname="cdda-selftest-$name-$$"
    log="$LOGDIR/$name.log"
    extra=""; [ "$name" = ticket ] && extra="--vectors /vectors/ticket_vectors.json"
    start=$(date +%s)
    docker run --rm --name "$cname" --network none \
        -v "$VECTORS:/vectors/ticket_vectors.json:ro" "$IMAGE" \
        sh -c "d=\$(mktemp -d) && exec cataclysm-server $arg $extra --user-dir \$d/" > "$log" 2>&1 &
    pid=$!
    ( sleep "$limit"; docker kill "$cname" >/dev/null 2>&1 ) &
    wd=$!
    wait $pid; rc=$?
    kill $wd 2>/dev/null; wait $wd 2>/dev/null
    secs=$(( $(date +%s) - start ))
    if [ $rc -eq 0 ] && grep -q '^RESULT: PASS' "$log"; then
        res=PASS
    else
        res=FAIL; fail=1
        echo "--- $name (rc=$rc), final del log:"; tail -n 15 "$log"
    fi
    rows="$rows$(printf '%-14s %-6s rc=%-4s %5ss' "$name" "$res" "$rc" "$secs")
"
done
echo "== engine-linux-selftests =="
printf '%s' "$rows"
if [ $fail -eq 0 ]; then echo "ALL PASS"; else echo "FAILED"; fi
exit $fail
