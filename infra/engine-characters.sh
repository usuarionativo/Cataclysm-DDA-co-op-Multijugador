#!/usr/bin/env bash
# Envoltorio del autotest del repositorio de personajes y del escritor asincrono (I3, Task 8b):
# ejecuta
#   build-client/src/cataclysm-server.exe --characters-selftest
# contra la base de PRUEBAS cdda_test con el rol del motor (cdda_engine, a traves de
# infra/engine-env.sh) sobre las tablas REALES characters, world_clock y audit_log.
#
#   make -C infra engine-characters                   (MSYS2: make al final del PATH)
#   bash infra/engine-characters.sh
#   bash infra/engine-characters.sh --sweep-only      (solo el barrido de obsoletas; sin servidor)
#
# Al empezar BARRE lo que dejara una ejecucion matada sin pasar por el trap (SIGKILL): las cuentas
# chartest_* ('_' escapado en el LIKE), sus personajes y las filas de audit_log con actor
# chartest-*; solo en cdda_test.
#
# El rol del motor no puede insertar cuentas ni leer audit_log: este script, como PROPIETARIO (psql
# dentro del contenedor cdda-infra-postgres-1 por su socket local; ninguna credencial sale del
# contenedor),
#   1. crea 4 cuentas desechables chartest_<hex>_<n> y una baneada chartest_<hex>_b (no pueden
#      iniciar sesion: hash invalido),
#   2. lee el id de valle-muerto en cdda_test y su world_clock.current_turn,
#   3. ejecuta el servidor con CHARTEST_ACCOUNT_IDS, CHARTEST_BANNED_ACCOUNT_ID, CHARTEST_WORLD_ID y
#      CHARTEST_TOKEN SOLO en el entorno del hijo y el directorio actual en la raiz del repo,
#   4. si el autotest dio RESULT: PASS, VERIFICA las filas de audit_log del actor chartest-<hex>
#      contra la linea AUDIT-EXPECT (mismos event_type, en orden de id, sin duplicados ni perdidas),
#   5. al salir (trap EXIT, INT, TERM) borra los personajes, las filas de auditoria y las cuentas,
#      restaura world_clock y COMPRUEBA que no queda nada (si queda algo: mensaje y codigo 1).
# No imprime ninguna contrasena ni cadena de conexion.
#
# ENGINE_LINUX_IMAGE=<imagen> (opcional, I4): en lugar del .exe ejecuta el autotest en esa imagen
# Linux (stage selftest de docker/engine.Dockerfile) dentro de la red de compose (postgres:5432); la
# cadena de conexion y los CHARTEST_* pasan solo por el entorno (docker run -e NOMBRE).
set -u
export MSYS_NO_PATHCONV=1

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
CONTAINER=cdda-infra-postgres-1
DB=cdda_test
WORLD_SLUG=valle-muerto
SERVER="build-client/src/cataclysm-server.exe"
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'

say() { echo "[engine-characters] $*"; }
die() { echo "[engine-characters] ERROR: $*" >&2; exit 2; }

sweep_only=0
while [ $# -gt 0 ]; do
  case "$1" in
    --sweep-only) sweep_only=1; shift ;;
    *) die "argumento desconocido: $1 (uso: bash infra/engine-characters.sh [--sweep-only])" ;;
  esac
done
# Las cuentas desechables y el barrido solo se permiten en la base de PRUEBAS.
[ "$DB" = "cdda_test" ] || die "este script solo trabaja sobre cdda_test (DB=$DB)"

randhex() { od -An -tx1 -N"$1" /dev/urandom | tr -d ' \n'; }

# psql como propietario dentro del contenedor; SQL por stdin, valores como variables :'x'.
psql_owner() { # psql_owner "<sql>" [var=valor ...] -> salida -tA
  local sql="$1"; shift
  local vars=() kv
  for kv in "$@"; do vars+=(-v "$kv"); done
  printf '%s\n' "$sql" | docker exec -i "$CONTAINER" sh -c \
    'db="$1"; shift; psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$db" "$@"' \
    _ "$DB" "${vars[@]}" 2>&1 | tr -d '\r'
}

check_db() {
  local db_now
  db_now="$(psql_owner "select current_database();")"
  [ "$db_now" = "cdda_test" ] || die "la base conectada es '$db_now', no cdda_test; no se toca nada"
}

# Barrido de obsoletas: personajes de las cuentas chartest_*, auditoria chartest-* y cuentas, en una
# transaccion (characters.account_id es ON DELETE RESTRICT: primero los personajes).
sweep_stale() {
  local out
  check_db
  out="$(psql_owner "begin;
with c as (delete from characters where account_id in (select id from accounts where username like 'chartest\_%' escape '\') returning 1) select count(*) from c;
with l as (delete from audit_log where actor like 'chartest-%' returning 1) select count(*) from l;
with a as (delete from accounts where username like 'chartest\_%' escape '\' returning 1) select count(*) from a;
commit;")"
  out="${out//$'\n'/ }"
  [[ "$out" =~ ^[0-9]+\ [0-9]+\ [0-9]+$ ]] || die "barrido fallido: $out"
  read -r sc sl sa <<<"$out"
  say "INFO barrido de obsoletas chartest_*: personajes=$sc auditoria=$sl cuentas=$sa"
}

TOKEN="$(randhex 8)"
[[ "$TOKEN" =~ ^[0-9a-f]{16}$ ]] || die "no se pudo generar el token aleatorio (od /dev/urandom)"
PREFIX="chartest_${TOKEN}_"         # 26 caracteres + sufijo
ACTOR="chartest-${TOKEN}"
WLD=""
CLOCK0=""
LOG=""
CLEANED=0

cleanup() {
  local rc=$? left_c left_a left_l clock_now
  [ "$CLEANED" = "1" ] && return
  CLEANED=1
  trap - EXIT INT TERM
  say "limpieza: personajes, auditoria y cuentas ${PREFIX}* en $DB; world_clock"
  psql_owner "begin;
delete from characters where account_id in (select id from accounts where starts_with(username, :'p'));
delete from audit_log where actor = :'a';
delete from accounts where starts_with(username, :'p');
commit;" "p=$PREFIX" "a=$ACTOR" >/dev/null
  if [ -n "$WLD" ] && [ -n "$CLOCK0" ]; then
    psql_owner "update world_clock set current_turn = :'t'::bigint where world_id = :'w'::uuid;" \
      "t=$CLOCK0" "w=$WLD" >/dev/null
    clock_now="$(psql_owner "select current_turn from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
  else
    clock_now="$CLOCK0"
  fi
  left_c="$(psql_owner "select count(*) from characters c join accounts a on a.id = c.account_id where starts_with(a.username, :'p');" "p=$PREFIX")"
  left_a="$(psql_owner "select count(*) from accounts where starts_with(username, :'p');" "p=$PREFIX")"
  left_l="$(psql_owner "select count(*) from audit_log where actor = :'a';" "a=$ACTOR")"
  [ -n "$LOG" ] && rm -f -- "$LOG"
  if [ "$left_c" = "0" ] && [ "$left_a" = "0" ] && [ "$left_l" = "0" ] && [ "$clock_now" = "$CLOCK0" ]; then
    say "limpieza OK: characters=0 accounts=0 audit_log=0 de ${PREFIX}*/$ACTOR; world_clock=$clock_now (restaurado)"
  else
    say "LIMPIEZA FALLIDA: characters=$left_c accounts=$left_a audit_log=$left_l world_clock=$clock_now (esperado $CLOCK0)"
    rc=1
  fi
  exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

docker exec "$CONTAINER" true >/dev/null 2>&1 || die "el contenedor $CONTAINER no responde (make -C infra up)"
if [ "$sweep_only" = "1" ]; then
  CLEANED=1          # nada propio que limpiar
  trap - EXIT INT TERM
  sweep_stale
  exit 0
fi
ENGINE_LINUX_IMAGE="${ENGINE_LINUX_IMAGE:-}"
if [ -n "$ENGINE_LINUX_IMAGE" ]; then
  docker image inspect "$ENGINE_LINUX_IMAGE" >/dev/null 2>&1 || die "no existe la imagen $ENGINE_LINUX_IMAGE"
else
  [ -x "$ROOT/$SERVER" ] || die "no existe $SERVER (compila con cmake --build build-client --target cataclysm-server -j1)"
fi
sweep_stale

WLD="$(psql_owner "select id from worlds where slug = :'s';" "s=$WORLD_SLUG")"
[[ "$WLD" =~ $UUID_RE ]] || die "no se encuentra el mundo $WORLD_SLUG en $DB (make -C infra migrate-test): $WLD"
CLOCK0="$(psql_owner "select current_turn from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
[[ "$CLOCK0" =~ ^[0-9]+$ ]] || die "el mundo $WORLD_SLUG no tiene fila en world_clock: $CLOCK0"

ids=()
for n in 1 2 3 4; do
  id="$(psql_owner "insert into accounts (username, password_hash) values (:'u', '!chartest-no-login') returning id;" "u=${PREFIX}${n}")"
  [[ "$id" =~ $UUID_RE ]] || die "no se pudo crear la cuenta desechable ${PREFIX}${n}: $id"
  ids+=("$id")
done
BANNED="$(psql_owner "insert into accounts (username, password_hash, banned) values (:'u', '!chartest-no-login', true) returning id;" "u=${PREFIX}b")"
[[ "$BANNED" =~ $UUID_RE ]] || die "no se pudo crear la cuenta baneada: $BANNED"
IDS="$(IFS=,; echo "${ids[*]}")"
say "cuentas desechables ${PREFIX}1..4 + ${PREFIX}b (baneada), mundo $WORLD_SLUG ($WLD), world_clock=$CLOCK0"

LOG="$(mktemp)" || die "mktemp"
cd "$ROOT" || die "no se puede entrar en la raiz del repo"
if [ -n "$ENGINE_LINUX_IMAGE" ]; then
  # shellcheck disable=SC2016
  CHARTEST_ACCOUNT_IDS="$IDS" CHARTEST_BANNED_ACCOUNT_ID="$BANNED" CHARTEST_WORLD_ID="$WLD" \
  CHARTEST_TOKEN="$TOKEN" \
    bash "$HERE/engine-env.sh" --db "$DB" -- sh -c 'DATABASE_URL=$(printf %s "$DATABASE_URL" | sed "s#@127\.0\.0\.1:[0-9]*/#@postgres:5432/#"); export DATABASE_URL; exec docker run --rm --network cdda-infra_default -e DATABASE_URL -e CHARTEST_ACCOUNT_IDS -e CHARTEST_BANNED_ACCOUNT_ID -e CHARTEST_WORLD_ID -e CHARTEST_TOKEN "$0" cataclysm-server --characters-selftest' "$ENGINE_LINUX_IMAGE" | tee "$LOG"
  rc=${PIPESTATUS[0]}
else
  CHARTEST_ACCOUNT_IDS="$IDS" CHARTEST_BANNED_ACCOUNT_ID="$BANNED" CHARTEST_WORLD_ID="$WLD" \
  CHARTEST_TOKEN="$TOKEN" \
    bash "$HERE/engine-env.sh" --db "$DB" -- "./$SERVER" --characters-selftest | tee "$LOG"
  rc=${PIPESTATUS[0]}
fi
say "el servidor termino con codigo $rc"

if [ "$rc" = "0" ]; then
  # Verificacion de audit_log (el rol del motor no puede leerla): mismos event_type, en orden de id.
  line="$(grep -a '^\[characters-selftest\] AUDIT-EXPECT ' "$LOG" | tail -n 1)"
  want_actor="$(printf '%s' "$line" | sed -n 's/.* actor=\([^ ]*\) events=.*/\1/p')"
  want="$(printf '%s' "$line" | sed -n 's/.* events=\(.*\)$/\1/p')"
  got="$(psql_owner "select coalesce(string_agg(event_type, ',' order by id), '') from audit_log where actor = :'a';" "a=$ACTOR")"
  wrong_world="$(psql_owner "select count(*) from audit_log where actor = :'a' and world_id is distinct from :'w'::uuid;" "a=$ACTOR" "w=$WLD")"
  n_want="$(printf '%s' "$want" | tr ',' '\n' | grep -c .)"
  if [ "$want_actor" = "$ACTOR" ] && [ -n "$want" ] && [ "$got" = "$want" ] && [ "$wrong_world" = "0" ]; then
    say "OK auditoria: $n_want filas de $ACTOR en audit_log, mismos event_type en el mismo orden (por id), mundo correcto"
    say "RESULT: PASS (autotest + verificacion de audit_log)"
  else
    say "FAIL auditoria: actor esperado=$want_actor (propio $ACTOR) mundo_erroneo=$wrong_world"
    say "  esperado: $want"
    say "  obtenido: $got"
    say "RESULT: FAIL"
    rc=1
  fi
fi
exit "$rc"
