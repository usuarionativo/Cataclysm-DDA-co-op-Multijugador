#!/usr/bin/env bash
# Envoltorio del autotest de admision por ticket (I3, Task 9): ejecuta
#   build-client/src/cataclysm-server.exe --admission-selftest
# contra la base de PRUEBAS cdda_test con el rol del motor (cdda_engine, a traves de
# infra/engine-env.sh) sobre las tablas REALES accounts (solo lectura), characters y audit_log.
#
#   make -C infra engine-admission                    (MSYS2: make al final del PATH)
#   bash infra/engine-admission.sh
#   bash infra/engine-admission.sh --sweep-only       (solo el barrido de obsoletas; sin servidor)
#
# Al empezar BARRE lo que dejara una ejecucion matada sin pasar por el trap (SIGKILL): las cuentas
# admtest_* ('_' escapado en el LIKE), sus personajes, las filas de audit_log cuyo actor es una de
# esas cuentas y las de la cuenta inexistente de prueba (actor ad000000-0000-4000-8000-*); solo en
# cdda_test.
#
# Como PROPIETARIO (psql dentro del contenedor cdda-infra-postgres-1 por su socket local; ninguna
# credencial sale del contenedor):
#   1. crea 10 cuentas desechables admtest_<hex>_<n> y una baneada admtest_<hex>_b (hash invalido:
#      no pueden iniciar sesion) y elige un uuid de cuenta INEXISTENTE ad000000-0000-4000-8000-<hex>,
#   2. lee el id de valle-muerto en cdda_test y su world_clock.current_turn,
#   3. ejecuta el servidor con ADMTEST_* SOLO en el entorno del hijo y TICKET_SECRET = el secreto
#      PUBLICO de prueba del archivo de vectores (sustituye al de infra/.env que exporta
#      engine-env.sh; nunca va en la linea de comandos),
#   4. si el autotest dio RESULT: PASS, VERIFICA las filas de audit_log de esas cuentas contra la
#      linea AUDIT-EXPECT (recuento por event_type) y que sus payload solo tienen claves permitidas,
#   5. al salir (trap EXIT, INT, TERM) borra personajes, auditoria y cuentas, restaura world_clock si
#      cambio y COMPRUEBA que no queda nada (si queda algo: mensaje y codigo 1).
# No imprime ninguna contrasena, cadena de conexion ni ticket.
set -u
export MSYS_NO_PATHCONV=1

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
CONTAINER=cdda-infra-postgres-1
DB=cdda_test
WORLD_SLUG=valle-muerto
SERVER="build-client/src/cataclysm-server.exe"
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'
# Secreto PUBLICO de prueba (infra/gateway/testdata/ticket_vectors.json, "secret"): nunca de produccion.
TEST_TICKET_SECRET='TEST-ONLY-ticket-secret-NEVER-use-in-production-0123456789'
MISSING_PREFIX='ad000000-0000-4000-8000-'
N_ACCOUNTS=10

say() { echo "[engine-admission] $*"; }
die() { echo "[engine-admission] ERROR: $*" >&2; exit 2; }

sweep_only=0
while [ $# -gt 0 ]; do
  case "$1" in
    --sweep-only) sweep_only=1; shift ;;
    *) die "argumento desconocido: $1 (uso: bash infra/engine-admission.sh [--sweep-only])" ;;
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
with c as (delete from characters where account_id in (select id from accounts where username like 'admtest\_%' escape '\') returning 1) select count(*) from c;
with l as (delete from audit_log where actor in (select id::text from accounts where username like 'admtest\_%' escape '\') or actor like :'m' returning 1) select count(*) from l;
with a as (delete from accounts where username like 'admtest\_%' escape '\' returning 1) select count(*) from a;
commit;" "m=${MISSING_PREFIX}%")"
  out="${out//$'\n'/ }"
  [[ "$out" =~ ^[0-9]+\ [0-9]+\ [0-9]+$ ]] || die "barrido fallido: $out"
  read -r sc sl sa <<<"$out"
  say "INFO barrido de obsoletas admtest_*: personajes=$sc auditoria=$sl cuentas=$sa"
}

TOKEN="$(randhex 8)"
[[ "$TOKEN" =~ ^[0-9a-f]{16}$ ]] || die "no se pudo generar el token aleatorio (od /dev/urandom)"
PREFIX="admtest_${TOKEN}_"
MISSING="${MISSING_PREFIX}${TOKEN:0:12}"
WLD=""
CLOCK0=""
LOG=""
CLEANED=0

cleanup() {
  local rc=$? left_c left_a left_l left_e clock_now
  [ "$CLEANED" = "1" ] && return
  CLEANED=1
  trap - EXIT INT TERM
  say "limpieza: personajes, auditoria y cuentas ${PREFIX}* (y la cuenta inexistente) en $DB; world_clock"
  psql_owner "begin;
delete from characters where account_id in (select id from accounts where starts_with(username, :'p'));
delete from audit_log where actor in (select id::text from accounts where starts_with(username, :'p')) or starts_with(actor, :'m');
delete from accounts where starts_with(username, :'p');
commit;" "p=$PREFIX" "m=$MISSING" >/dev/null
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
  left_l="$(psql_owner "select count(*) from audit_log where starts_with(actor, :'m') or actor in (select id::text from accounts where starts_with(username, :'p'));" "m=$MISSING" "p=$PREFIX")"
  # Filas de auditoria con actor vacio (solo podria dejarlas un llamador que se salte la guarda de
  # uuid canonico): se informan, no se borran en bloque (seria demasiado ancho).
  left_e="$(psql_owner "select count(*) from audit_log where actor = '';")"
  [ -n "$LOG" ] && rm -f -- "$LOG"
  if [ "$left_c" = "0" ] && [ "$left_a" = "0" ] && [ "$left_l" = "0" ] && [ "$left_e" = "0" ] && [ "$clock_now" = "$CLOCK0" ]; then
    say "limpieza OK: characters=0 accounts=0 audit_log=0 de ${PREFIX}*/$MISSING*, actor vacio=0; world_clock=$clock_now (sin cambios)"
  else
    say "LIMPIEZA FALLIDA: characters=$left_c accounts=$left_a audit_log=$left_l actor_vacio=$left_e world_clock=$clock_now (esperado $CLOCK0)"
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
# ENGINE_LINUX_IMAGE=<imagen> (opcional, I4): el autotest corre en esa imagen Linux (stage selftest)
# en la red de compose (postgres:5432); DATABASE_URL, TICKET_SECRET y ADMTEST_* solo por entorno.
ENGINE_LINUX_IMAGE="${ENGINE_LINUX_IMAGE:-}"
if [ -n "$ENGINE_LINUX_IMAGE" ]; then
  docker image inspect "$ENGINE_LINUX_IMAGE" >/dev/null 2>&1 || die "no existe la imagen $ENGINE_LINUX_IMAGE"
  # shellcheck disable=SC2016
  RUNNER=( sh -c 'DATABASE_URL=$(printf %s "$DATABASE_URL" | sed "s#@127\.0\.0\.1:[0-9]*/#@postgres:5432/#"); export DATABASE_URL; exec docker run --rm --network cdda-infra_default -e DATABASE_URL -e TICKET_SECRET -e ADMTEST_ACCOUNT_IDS -e ADMTEST_BANNED_ACCOUNT_ID -e ADMTEST_MISSING_ACCOUNT_ID -e ADMTEST_WORLD_ID -e ADMTEST_TOKEN "$0" cataclysm-server "$@"' "$ENGINE_LINUX_IMAGE" )
else
  [ -x "$ROOT/$SERVER" ] || die "no existe $SERVER (compila con cmake --build build-client --target cataclysm-server -j1)"
  RUNNER=( "./$SERVER" )
fi
sweep_stale

WLD="$(psql_owner "select id from worlds where slug = :'s';" "s=$WORLD_SLUG")"
[[ "$WLD" =~ $UUID_RE ]] || die "no se encuentra el mundo $WORLD_SLUG en $DB (make -C infra migrate-test): $WLD"
CLOCK0="$(psql_owner "select current_turn from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
[[ "$CLOCK0" =~ ^[0-9]+$ ]] || die "el mundo $WORLD_SLUG no tiene fila en world_clock: $CLOCK0"
[ "$(psql_owner "select count(*) from accounts where id = :'m'::uuid;" "m=$MISSING")" = "0" ] || \
  die "el uuid de cuenta inexistente $MISSING existe (improbable): repetir"

ids=()
for n in $(seq 1 "$N_ACCOUNTS"); do
  id="$(psql_owner "insert into accounts (username, password_hash) values (:'u', '!admtest-no-login') returning id;" "u=${PREFIX}${n}")"
  [[ "$id" =~ $UUID_RE ]] || die "no se pudo crear la cuenta desechable ${PREFIX}${n}: $id"
  ids+=("$id")
done
BANNED="$(psql_owner "insert into accounts (username, password_hash, banned) values (:'u', '!admtest-no-login', true) returning id;" "u=${PREFIX}b")"
[[ "$BANNED" =~ $UUID_RE ]] || die "no se pudo crear la cuenta baneada: $BANNED"
IDS="$(IFS=,; echo "${ids[*]}")"
say "cuentas desechables ${PREFIX}1..$N_ACCOUNTS + ${PREFIX}b (baneada), inexistente $MISSING, mundo $WORLD_SLUG ($WLD), world_clock=$CLOCK0"

LOG="$(mktemp)" || die "mktemp"
cd "$ROOT" || die "no se puede entrar en la raiz del repo"
# engine-env.sh exporta DATABASE_URL (rol del motor) y el TICKET_SECRET de infra/.env; el bash -c
# lo SUSTITUYE por el secreto publico de prueba (por entorno, nunca en argv) antes de exec.
ADMTEST_ACCOUNT_IDS="$IDS" ADMTEST_BANNED_ACCOUNT_ID="$BANNED" ADMTEST_MISSING_ACCOUNT_ID="$MISSING" \
ADMTEST_WORLD_ID="$WLD" ADMTEST_TOKEN="$TOKEN" ADMTEST_TICKET_SECRET="$TEST_TICKET_SECRET" \
  bash "$HERE/engine-env.sh" --db "$DB" -- \
  bash -c 'TICKET_SECRET="$ADMTEST_TICKET_SECRET"; export TICKET_SECRET; unset ADMTEST_TICKET_SECRET; exec "$0" "$@"' \
  "${RUNNER[@]}" --admission-selftest | tee "$LOG"
rc=${PIPESTATUS[0]}
say "el servidor termino con codigo $rc"

if [ "$rc" = "0" ]; then
  # Verificacion de audit_log (el rol del motor no puede leerla): recuentos por event_type de las
  # filas cuyo actor es una cuenta de esta ejecucion o la inexistente.
  line="$(grep -a '^\[admission-selftest\] AUDIT-EXPECT ' "$LOG" | tail -n 1)"
  want="$(printf '%s' "$line" | sed -n 's/.*AUDIT-EXPECT \(.*\)$/\1/p')"
  got="$(psql_owner "select 'admission_chr_mismatch=' || count(*) filter (where event_type = 'admission_chr_mismatch')
 || ' admission_ok=' || count(*) filter (where event_type = 'admission_ok')
 || ' admission_rejected=' || count(*) filter (where event_type = 'admission_rejected')
 || ' other=' || count(*) filter (where event_type not in ('admission_ok','admission_rejected','admission_chr_mismatch'))
 from audit_log where starts_with(actor, :'m') or actor in (select id::text from accounts where starts_with(username, :'p'));" "m=$MISSING" "p=$PREFIX")"
  bad_keys="$(psql_owner "select count(*) from audit_log l, jsonb_object_keys(l.payload) k
 where (starts_with(l.actor, :'m') or l.actor in (select id::text from accounts where starts_with(username, :'p')))
 and k not in ('character','created','client','margin_s','chr_mismatch','reason','ticket_chr');" "m=$MISSING" "p=$PREFIX")"
  wrong_world="$(psql_owner "select count(*) from audit_log where (starts_with(actor, :'m') or actor in (select id::text from accounts where starts_with(username, :'p'))) and world_id is distinct from :'w'::uuid;" "m=$MISSING" "p=$PREFIX" "w=$WLD")"
  if [ -n "$want" ] && [ "$got" = "$want" ] && [ "$bad_keys" = "0" ] && [ "$wrong_world" = "0" ]; then
    say "OK auditoria: $got (igual que AUDIT-EXPECT), payload solo con claves permitidas, mundo correcto"
    say "RESULT: PASS (autotest + verificacion de audit_log)"
  else
    say "FAIL auditoria: claves_no_permitidas=$bad_keys mundo_erroneo=$wrong_world"
    say "  esperado: $want"
    say "  obtenido: $got"
    say "RESULT: FAIL"
    rc=1
  fi
fi
exit "$rc"
