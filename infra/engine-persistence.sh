#!/usr/bin/env bash
# Envoltorio del autotest de persistencia del servidor dedicado (I3, Task 10): ejecuta
#   build-client/src/cataclysm-server.exe --persistence-selftest --user-dir .perstest-user-<hex>/
# contra la base de PRUEBAS cdda_test con el rol del motor (cdda_engine, a traves de
# infra/engine-env.sh). El autotest lanza el propio servidor DOS veces como proceso hijo (--db,
# arranca el motor sin pantalla: 2 arranques de 1-3 min cada uno) y lo maneja por ENet.
#
#   make -C infra engine-persistence                  (MSYS2: make al final del PATH)
#   bash infra/engine-persistence.sh
#   bash infra/engine-persistence.sh --sweep-only     (solo el barrido de obsoletas; sin servidor)
#
# Al empezar BARRE lo que dejara una ejecucion matada sin pasar por el trap (SIGKILL): las cuentas
# perstest_* ('_' escapado en el LIKE), sus personajes y las filas de audit_log cuyo actor es una de
# esas cuentas; solo en cdda_test.
#
# Como PROPIETARIO (psql dentro del contenedor cdda-infra-postgres-1 por su socket local; ninguna
# credencial sale del contenedor):
#   1. crea 13 cuentas desechables perstest_<hex>_<n> (hash invalido: no pueden iniciar sesion),
#   2. lee el id de valle-muerto en cdda_test y su world_clock.current_turn,
#   3. genera un TICKET_SECRET de PRUEBA nuevo para esta ejecucion (64 hex de /dev/urandom; nunca el
#      de infra/.env, nunca en la linea de comandos: solo en el entorno del hijo) y un --user-dir
#      nuevo (.perstest-user-<hex>/ en la raiz del repo, ignorado por git),
#   4. ejecuta el servidor con PERSTEST_* SOLO en el entorno del hijo,
#   5. si el autotest dio RESULT: PASS, VERIFICA las filas de audit_log de esas cuentas: al menos los
#      recuentos de la linea AUDIT-EXPECT-MIN por event_type, payload solo con claves permitidas y
#      mundo correcto,
#   6. al salir (trap EXIT, INT, TERM) borra personajes, auditoria y cuentas, restaura world_clock si
#      cambio, borra el --user-dir y COMPRUEBA que no queda nada (si queda algo: mensaje y codigo 1).
# No imprime ninguna contrasena, cadena de conexion, secreto ni ticket.
set -u
export MSYS_NO_PATHCONV=1

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
CONTAINER=cdda-infra-postgres-1
DB=cdda_test
WORLD_SLUG=valle-muerto
SERVER="build-client/src/cataclysm-server.exe"
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'
N_ACCOUNTS=13

say() { echo "[engine-persistence] $*"; }
die() { echo "[engine-persistence] ERROR: $*" >&2; exit 2; }

sweep_only=0
while [ $# -gt 0 ]; do
  case "$1" in
    --sweep-only) sweep_only=1; shift ;;
    *) die "argumento desconocido: $1 (uso: bash infra/engine-persistence.sh [--sweep-only])" ;;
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

# Barrido de obsoletas en una transaccion (characters.account_id es ON DELETE RESTRICT: primero los
# personajes; la auditoria antes que las cuentas porque se localiza por sus ids).
sweep_stale() {
  local out
  check_db
  out="$(psql_owner "begin;
with c as (delete from characters where account_id in (select id from accounts where username like 'perstest\_%' escape '\') returning 1) select count(*) from c;
with l as (delete from audit_log where actor in (select id::text from accounts where username like 'perstest\_%' escape '\') returning 1) select count(*) from l;
with a as (delete from accounts where username like 'perstest\_%' escape '\' returning 1) select count(*) from a;
commit;")"
  out="${out//$'\n'/ }"
  [[ "$out" =~ ^[0-9]+\ [0-9]+\ [0-9]+$ ]] || die "barrido fallido: $out"
  read -r sc sl sa <<<"$out"
  say "INFO barrido de obsoletas perstest_*: personajes=$sc auditoria=$sl cuentas=$sa"
  # --user-dir de ejecuciones matadas (solo el patron exacto, en la raiz del repo).
  local d
  for d in "$ROOT"/.perstest-user-*/; do
    [ -d "$d" ] || continue
    case "$(basename "$d")" in
      .perstest-user-[0-9a-f]*) rm -rf -- "$d"; say "INFO user-dir obsoleto borrado: $(basename "$d")" ;;
    esac
  done
}

TOKEN="$(randhex 8)"
[[ "$TOKEN" =~ ^[0-9a-f]{16}$ ]] || die "no se pudo generar el token aleatorio (od /dev/urandom)"
PREFIX="perstest_${TOKEN}_"
USER_DIR=".perstest-user-${TOKEN:0:12}/"
WLD=""
CLOCK0=""
LOG=""
CLEANED=0

cleanup() {
  local rc=$? left_c left_a left_l clock_now
  [ "$CLEANED" = "1" ] && return
  CLEANED=1
  trap - EXIT INT TERM
  say "limpieza: personajes, auditoria y cuentas ${PREFIX}* en $DB; world_clock; user-dir $USER_DIR"
  psql_owner "begin;
delete from characters where account_id in (select id from accounts where starts_with(username, :'p'));
delete from audit_log where actor in (select id::text from accounts where starts_with(username, :'p'));
delete from accounts where starts_with(username, :'p');
commit;" "p=$PREFIX" >/dev/null
  clock_now="$CLOCK0"
  if [ -n "$WLD" ] && [ -n "$CLOCK0" ]; then
    clock_now="$(psql_owner "select current_turn from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
    if [ "$clock_now" != "$CLOCK0" ]; then
      say "AVISO: world_clock cambio ($CLOCK0 -> $clock_now); se restaura"
      psql_owner "update world_clock set current_turn = :'t'::bigint where world_id = :'w'::uuid;" \
        "t=$CLOCK0" "w=$WLD" >/dev/null
      clock_now="$(psql_owner "select current_turn from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
    fi
  fi
  left_c="$(psql_owner "select count(*) from characters c join accounts a on a.id = c.account_id where starts_with(a.username, :'p');" "p=$PREFIX")"
  left_a="$(psql_owner "select count(*) from accounts where starts_with(username, :'p');" "p=$PREFIX")"
  left_l="$(psql_owner "select count(*) from audit_log where actor in (select id::text from accounts where starts_with(username, :'p'));" "p=$PREFIX")"
  [ -n "$LOG" ] && rm -f -- "$LOG"
  [ -d "$ROOT/$USER_DIR" ] && rm -rf -- "${ROOT:?}/$USER_DIR"
  if [ "$left_c" = "0" ] && [ "$left_a" = "0" ] && [ "$left_l" = "0" ] && [ "$clock_now" = "$CLOCK0" ] && [ ! -e "$ROOT/$USER_DIR" ]; then
    say "limpieza OK: characters=0 accounts=0 audit_log=0 de ${PREFIX}*; world_clock=$clock_now (sin cambios); user-dir borrado"
  else
    say "LIMPIEZA FALLIDA: characters=$left_c accounts=$left_a audit_log=$left_l world_clock=$clock_now (esperado $CLOCK0) user-dir existe=$([ -e "$ROOT/$USER_DIR" ] && echo si || echo no)"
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
# ENGINE_LINUX_IMAGE=<imagen> (opcional, I4): el autotest (y sus hijos) corren en esa imagen Linux
# (stage selftest) en la red de compose (postgres:5432); el --user-dir queda DENTRO del contenedor
# (se borra con --rm); DATABASE_URL, TICKET_SECRET y PERSTEST_* solo por entorno. Ruta absoluta del
# binario: el autotest relanza su argv[0] con execv (sin búsqueda en el PATH).
ENGINE_LINUX_IMAGE="${ENGINE_LINUX_IMAGE:-}"
if [ -n "$ENGINE_LINUX_IMAGE" ]; then
  docker image inspect "$ENGINE_LINUX_IMAGE" >/dev/null 2>&1 || die "no existe la imagen $ENGINE_LINUX_IMAGE"
  # shellcheck disable=SC2016
  RUNNER=( sh -c 'DATABASE_URL=$(printf %s "$DATABASE_URL" | sed "s#@127\.0\.0\.1:[0-9]*/#@postgres:5432/#"); export DATABASE_URL; exec docker run --rm --network cdda-infra_default -e DATABASE_URL -e TICKET_SECRET -e PERSTEST_ACCOUNT_IDS -e PERSTEST_WORLD_ID -e PERSTEST_WORLD_SLUG -e PERSTEST_TOKEN "$0" /usr/local/bin/cataclysm-server "$@"' "$ENGINE_LINUX_IMAGE" )
else
  [ -x "$ROOT/$SERVER" ] || die "no existe $SERVER (compila con cmake --build build-client --target cataclysm-server -j1)"
  RUNNER=( "./$SERVER" )
fi
sweep_stale

WLD="$(psql_owner "select id from worlds where slug = :'s';" "s=$WORLD_SLUG")"
[[ "$WLD" =~ $UUID_RE ]] || die "no se encuentra el mundo $WORLD_SLUG en $DB (make -C infra migrate-test): $WLD"
CLOCK0="$(psql_owner "select current_turn from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
[[ "$CLOCK0" =~ ^[0-9]+$ ]] || die "el mundo $WORLD_SLUG no tiene fila en world_clock: $CLOCK0"

ids=()
for n in $(seq 1 "$N_ACCOUNTS"); do
  id="$(psql_owner "insert into accounts (username, password_hash) values (:'u', '!perstest-no-login') returning id;" "u=${PREFIX}${n}")"
  [[ "$id" =~ $UUID_RE ]] || die "no se pudo crear la cuenta desechable ${PREFIX}${n}: $id"
  ids+=("$id")
done
IDS="$(IFS=,; echo "${ids[*]}")"
say "cuentas desechables ${PREFIX}1..$N_ACCOUNTS, mundo $WORLD_SLUG ($WLD), world_clock=$CLOCK0, user-dir $USER_DIR"

# Secreto de PRUEBA de esta ejecucion (64 hex): solo por entorno.
PERSTEST_SECRET="$(randhex 32)"
[[ "$PERSTEST_SECRET" =~ ^[0-9a-f]{64}$ ]] || die "no se pudo generar el secreto de prueba"

LOG="$(mktemp)" || die "mktemp"
cd "$ROOT" || die "no se puede entrar en la raiz del repo"
# engine-env.sh exporta DATABASE_URL (rol del motor) y el TICKET_SECRET de infra/.env; el bash -c
# lo SUSTITUYE por el secreto de prueba de esta ejecucion (por entorno, nunca en argv) antes de exec.
PERSTEST_ACCOUNT_IDS="$IDS" PERSTEST_WORLD_ID="$WLD" PERSTEST_WORLD_SLUG="$WORLD_SLUG" \
PERSTEST_TOKEN="$TOKEN" PERSTEST_TICKET_SECRET="$PERSTEST_SECRET" \
  bash "$HERE/engine-env.sh" --db "$DB" -- \
  bash -c 'TICKET_SECRET="$PERSTEST_TICKET_SECRET"; export TICKET_SECRET; unset PERSTEST_TICKET_SECRET; exec "$0" "$@"' \
  "${RUNNER[@]}" --persistence-selftest --user-dir "$USER_DIR" | tee "$LOG"
rc=${PIPESTATUS[0]}
unset PERSTEST_SECRET
say "el servidor termino con codigo $rc"

if [ "$rc" = "0" ]; then
  # Verificacion de audit_log (el rol del motor no puede leerla): recuentos MINIMOS por event_type
  # de las filas cuyo actor es una cuenta de esta ejecucion.
  line="$(grep -a '^\[persistence-selftest\] AUDIT-EXPECT-MIN ' "$LOG" | tail -n 1)"
  want="$(printf '%s' "$line" | sed -n 's/.*AUDIT-EXPECT-MIN \(.*\)$/\1/p')"
  bad=0
  [ -n "$want" ] || { say "FAIL auditoria: falta la linea AUDIT-EXPECT-MIN"; bad=1; }
  for kv in $want; do
    ev="${kv%%=*}"; min="${kv#*=}"
    got="$(psql_owner "select count(*) from audit_log where event_type = :'e' and actor in (select id::text from accounts where starts_with(username, :'p'));" "e=$ev" "p=$PREFIX")"
    if [[ "$got" =~ ^[0-9]+$ ]] && [ "$got" -ge "$min" ]; then
      say "OK auditoria $ev=$got (>= $min)"
    else
      say "FAIL auditoria $ev=$got (se esperaban >= $min)"
      bad=1
    fi
  done
  bad_keys="$(psql_owner "select count(*) from audit_log l, jsonb_object_keys(l.payload) k
 where l.actor in (select id::text from accounts where starts_with(username, :'p'))
 and k not in ('character','created','client','margin_s','chr_mismatch','reason','ticket_chr','source','cause','turn','version');" "p=$PREFIX")"
  wrong_world="$(psql_owner "select count(*) from audit_log where actor in (select id::text from accounts where starts_with(username, :'p')) and world_id is distinct from :'w'::uuid;" "p=$PREFIX" "w=$WLD")"
  if [ "$bad" = "0" ] && [ "$bad_keys" = "0" ] && [ "$wrong_world" = "0" ]; then
    say "OK auditoria: recuentos minimos cumplidos, payload solo con claves permitidas, mundo correcto"
    say "RESULT: PASS (autotest + verificacion de audit_log)"
  else
    say "FAIL auditoria: claves_no_permitidas=$bad_keys mundo_erroneo=$wrong_world"
    say "RESULT: FAIL"
    rc=1
  fi
fi
exit "$rc"
