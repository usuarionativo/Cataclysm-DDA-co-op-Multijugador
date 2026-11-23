#!/usr/bin/env bash
# Envoltorio de la prueba de viabilidad de jsonb (I3, Task 7, Ruling 11): ejecuta
#   build-client/src/cataclysm-server.exe --character-jsonb-spike
# contra la base de PRUEBAS cdda_test con el rol del motor (cdda_engine, a traves de
# infra/engine-env.sh) sobre la tabla REAL characters.
#
#   make -C infra engine-spike                          (MSYS2: make al final del PATH)
#   make -C infra engine-spike SPIKE_SABOTAGE=truncate  (sabotaje: la ejecucion debe dar FAIL)
#   bash infra/engine-spike.sh [--sabotage truncate|drop-skills]
#   bash infra/engine-spike.sh --sweep-only             (solo el barrido de obsoletas; sin motor)
#
# Al empezar BARRE las cuentas spike_* (y sus personajes) que dejara una ejecucion matada sin
# pasar por el trap (SIGKILL); solo en cdda_test, con '_' escapado en el LIKE.
#
# El rol del motor no puede insertar cuentas: este script, como PROPIETARIO (psql dentro del
# contenedor cdda-infra-postgres-1 por su socket local; ninguna credencial sale del contenedor),
#   1. crea una cuenta desechable spike_<16 hex> (no puede iniciar sesion: hash invalido),
#   2. lee el id del mundo valle-muerto de cdda_test,
#   3. ejecuta el servidor con SPIKE_ACCOUNT_ID / SPIKE_WORLD_ID SOLO en el entorno del hijo,
#      un --user-dir nuevo (.spike-user-<hex>/ en la raiz del repo, ignorado por git) y el
#      directorio actual en la raiz del repo (el motor necesita data/),
#   4. al salir (trap EXIT, INT, TERM) borra los personajes de esa cuenta y la cuenta, borra el
#      --user-dir y COMPRUEBA que no queda nada (si queda algo: mensaje y codigo 1).
# No imprime ninguna contrasena ni cadena de conexion.
set -u
export MSYS_NO_PATHCONV=1

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
CONTAINER=cdda-infra-postgres-1
DB=cdda_test
WORLD_SLUG=valle-muerto
SERVER="build-client/src/cataclysm-server.exe"
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'

say() { echo "[engine-spike] $*"; }
die() { echo "[engine-spike] ERROR: $*" >&2; exit 2; }

sabotage=""
sweep_only=0
while [ $# -gt 0 ]; do
  case "$1" in
    --sabotage) [ $# -ge 2 ] || die "falta el valor de --sabotage"; sabotage="$2"; shift 2 ;;
    --sweep-only) sweep_only=1; shift ;;
    *) die "argumento desconocido: $1 (uso: bash infra/engine-spike.sh [--sabotage truncate|drop-skills] [--sweep-only])" ;;
  esac
done
# El barrido y la cuenta desechable solo se permiten en la base de PRUEBAS.
[ "$DB" = "cdda_test" ] || die "este script solo trabaja sobre cdda_test (DB=$DB)"
case "$sabotage" in
  ""|truncate|drop-skills) ;;
  *) die "sabotaje desconocido: $sabotage (truncate o drop-skills)" ;;
esac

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

# Barrido de cuentas obsoletas: una ejecucion matada con SIGKILL (o un corte de luz) no pasa por
# el trap y deja su cuenta spike_<hex> y sus personajes. Al empezar se borran TODAS las cuentas
# cuyo nombre empieza literalmente por "spike_" ('_' escapado: no es comodin de LIKE) y sus
# personajes, solo en cdda_test (comprobado tambien con current_database()). Informa del recuento.
sweep_stale() {
  local out db_now
  db_now="$(psql_owner "select current_database();")"
  [ "$db_now" = "cdda_test" ] || die "barrido: la base conectada es '$db_now', no cdda_test; no se toca nada"
  # Dos sentencias en una transaccion (characters.account_id es ON DELETE RESTRICT: primero los
  # personajes); cada una imprime su recuento en una linea.
  out="$(psql_owner "begin;
with c as (delete from characters where account_id in (select id from accounts where username like 'spike\_%' escape '\') returning 1) select count(*) from c;
with a as (delete from accounts where username like 'spike\_%' escape '\' returning 1) select count(*) from a;
commit;")"
  out="${out//$'\n'/ }"
  [[ "$out" =~ ^[0-9]+\ [0-9]+$ ]] || die "barrido fallido: $out"
  say "INFO barrido de cuentas obsoletas spike_*: personajes=${out% *} cuentas=${out#* }"
}

SPIKE_USER="spike_$(randhex 8)"       # 22 caracteres: cumple ^[a-z0-9_]{3,32}$
[[ "$SPIKE_USER" =~ ^spike_[0-9a-f]{16}$ ]] || die "no se pudo generar el nombre aleatorio (od /dev/urandom)"
USER_DIR=".spike-user-$(randhex 6)/"
ACC_ID=""
CLEANED=0

cleanup() {
  local rc=$? left_c left_a
  [ "$CLEANED" = "1" ] && return
  CLEANED=1
  trap - EXIT INT TERM
  say "limpieza: personajes y cuenta $SPIKE_USER en $DB, user-dir $USER_DIR"
  # Por nombre de usuario (unico de esta ejecucion): tambien si el id no llego a leerse.
  psql_owner "delete from characters where account_id in (select id from accounts where username = :'u');
delete from accounts where username = :'u';" "u=$SPIKE_USER" >/dev/null
  left_c="$(psql_owner "select count(*) from characters c join accounts a on a.id = c.account_id where a.username = :'u';" "u=$SPIKE_USER")"
  left_a="$(psql_owner "select count(*) from accounts where username = :'u';" "u=$SPIKE_USER")"
  if [ -n "$ACC_ID" ]; then
    left_c="$left_c/$(psql_owner "select count(*) from characters where account_id = :'a'::uuid;" "a=$ACC_ID")"
  fi
  [ -d "$ROOT/$USER_DIR" ] && rm -rf -- "${ROOT:?}/$USER_DIR"
  if [ "$left_a" = "0" ] && { [ "$left_c" = "0" ] || [ "$left_c" = "0/0" ]; } && [ ! -e "$ROOT/$USER_DIR" ]; then
    say "limpieza OK: characters=$left_c accounts=$left_a de $SPIKE_USER; user-dir borrado"
  else
    say "LIMPIEZA FALLIDA: characters=$left_c accounts=$left_a user-dir existe=$([ -e "$ROOT/$USER_DIR" ] && echo si || echo no)"
    rc=1
  fi
  exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

docker exec "$CONTAINER" true >/dev/null 2>&1 || die "el contenedor $CONTAINER no responde (make -C infra up)"
if [ "$sweep_only" = "1" ]; then
  CLEANED=1          # nada propio que limpiar: no se crea cuenta ni user-dir
  trap - EXIT INT TERM
  sweep_stale
  exit 0
fi
[ -x "$ROOT/$SERVER" ] || die "no existe $SERVER (compila con cmake --build build-client --target cataclysm-server -j1)"
sweep_stale

wld="$(psql_owner "select id from worlds where slug = :'s';" "s=$WORLD_SLUG")"
[[ "$wld" =~ $UUID_RE ]] || die "no se encuentra el mundo $WORLD_SLUG en $DB (make -C infra migrate-test): $wld"

ACC_ID="$(psql_owner "insert into accounts (username, password_hash) values (:'u', '!spike-no-login') returning id;" "u=$SPIKE_USER")"
[[ "$ACC_ID" =~ $UUID_RE ]] || die "no se pudo crear la cuenta desechable: $ACC_ID"
say "cuenta desechable $SPIKE_USER ($ACC_ID), mundo $WORLD_SLUG ($wld), user-dir $USER_DIR"

args=(--character-jsonb-spike --user-dir "$USER_DIR")
[ -n "$sabotage" ] && args+=(--spike-sabotage "$sabotage")
cd "$ROOT" || die "no se puede entrar en la raiz del repo"
SPIKE_ACCOUNT_ID="$ACC_ID" SPIKE_WORLD_ID="$wld" \
  bash "$HERE/engine-env.sh" --db "$DB" -- "./$SERVER" "${args[@]}"
rc=$?
say "el servidor termino con codigo $rc"
exit "$rc"
