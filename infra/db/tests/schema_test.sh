#!/usr/bin/env bash
# Prueba del esquema inicial (I1). Requiere la pila arriba (make -C infra up) y la base migrada
# (make -C infra test-schema hace antes migrate-test). Ejecuta psql DENTRO del contenedor postgres
# como el PROPIETARIO (POSTGRES_USER): necesita DML libre y crear/borrar bases de usar y tirar
# (Ruling 4 de I3); los permisos de los roles los prueba roles_test.sh.
# Uso:  bash infra/db/tests/schema_test.sh [--selfcheck] [--db base]
#       (o: make -C infra test-schema [SCHEMA_TEST_SELFCHECK=1] [TEST_DB=base])
# --db: base sobre la que corre (por defecto la de PRUEBAS cdda_test; ^[a-z][a-z0-9_]{0,62}$).
# Cada comprobacion imprime "OK <nombre>" o "FAIL <nombre>"; sale con 1 si hay algun FAIL.
# Es repetible: usa un sufijo unico por ejecucion y borra sus filas al salir (tambien con trap si
# termina a mitad o con INT/TERM). No depende de la engine_address configurada de 'valle-muerto':
# la guarda al empezar y la restaura EXACTAMENTE al salir (FAIL si no puede).
export MSYS_NO_PATHCONV=1
# --selfcheck equivale a SCHEMA_TEST_SELFCHECK=1 (el Makefile lo pasa como argumento: bajo el make
# de MSYS2 las variables de entorno no llegan a este bash).
DB="cdda_test"
while [ $# -gt 0 ]; do
  case "$1" in
    --selfcheck) SCHEMA_TEST_SELFCHECK=1 ;;
    --db) shift; DB="${1-}" ;;
    *) echo "uso: schema_test.sh [--selfcheck] [--db base]" >&2; exit 2 ;;
  esac
  shift
done
if ! [[ "$DB" =~ ^[a-z][a-z0-9_]{0,62}$ ]]; then
  echo "FAIL preflight_db_name: nombre de base no valido (a-z, 0-9 y '_', empezando por letra, hasta 63). No se ha tocado nada."
  echo "RESULTADO: 1 comprobaciones FAIL"; exit 1
fi
echo "INFO base de la prueba: $DB"
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/../.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
if docker compose version >/dev/null 2>&1; then
  COMPOSE=(docker compose)
else
  COMPOSE=(docker-compose)
fi

# Sufijo en hexadecimal: sirve tanto en nombres de cuenta (st_<sfx>_A) como en slugs de mundo, que
# desde la migracion 000003 deben cumplir ^[a-z0-9-]{1,64}$ (st-<sfx>-w).
SFX="$(printf '%x%04x' "$$" "$RANDOM")"
FAILS=0

# sql "<sentencias>": devuelve el codigo de salida de psql (0 = todo bien). Descarta stdout y
# deja el stderr (con VERBOSITY=verbose: SQLSTATE y nombre de restriccion) en $ERR.
sql() {
  ERR="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -v VERBOSITY=verbose -q -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$DB" "$1" 2>&1 >/dev/null)"
}
short_err() { printf '%s' "$ERR" | head -2 | tr '\r\n' '  '; }
# check_fail <sqlstate> <restriccion> <sql>: 0 solo si la sentencia falla CON ESE SQLSTATE y ESA
# restriccion (entre comillas dobles en el mensaje). Cualquier otro error (typo, conexion...) = 1.
check_fail() {
  if sql "$3"; then ERR="la sentencia NO fallo"; return 1; fi
  case "$ERR" in *"$1"*"\"$2\""*) return 0;; esac
  return 1
}
# Modo de autoverificacion: SCHEMA_TEST_SELFCHECK=1 bash schema_test.sh. Para cada comprobacion
# negativa prueba ademas 3 variantes erroneas (SQLSTATE falso, restriccion falsa, SQL con typo)
# y exige que check_fail las rechace: imprime "OK selfcheck_<nombre>_<variante>" si la rechaza.
selfcheck_fail() {  # <nombre> <sqlstate> <restriccion> <sql>
  local n="$1"
  if check_fail 99999 "$3" "$4"; then echo "FAIL selfcheck_${n}_sqlstate_falso"; FAILS=$((FAILS+1)); else echo "OK selfcheck_${n}_sqlstate_falso"; fi
  if check_fail "$2" zz_restriccion_falsa "$4"; then echo "FAIL selfcheck_${n}_restriccion_falsa"; FAILS=$((FAILS+1)); else echo "OK selfcheck_${n}_restriccion_falsa"; fi
  if check_fail "$2" "$3" "selec 1; $4"; then echo "FAIL selfcheck_${n}_sql_con_typo"; FAILS=$((FAILS+1)); else echo "OK selfcheck_${n}_sql_con_typo"; fi
}
# val "<consulta>": imprime el valor escalar.
val() {
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$DB" "$1" 2>/dev/null | tr -d '\r\n'
}
# Igual que sql/val pero contra OTRA base (las de usar y tirar de la seccion 12, o "postgres").
psql_in() {  # <base> "<sentencias>"
  ERR="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -v VERBOSITY=verbose -q -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>&1 >/dev/null)"
}
val_in() {   # <base> "<consulta>"
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>/dev/null | tr -d '\r\n'
}
expect_ok()   { if sql "$2"; then echo "OK $1"; else echo "FAIL $1: $(short_err)"; FAILS=$((FAILS+1)); fi; }
# expect_fail <nombre> <sqlstate> <restriccion> <sql>
expect_fail() {
  if check_fail "$2" "$3" "$4"; then echo "OK $1"; else echo "FAIL $1 (esperado $2 $3): $(short_err)"; FAILS=$((FAILS+1)); fi
  if [ -n "$SCHEMA_TEST_SELFCHECK" ]; then selfcheck_fail "$@"; fi
}
expect_val()  { local got; got="$(val "$2")"; if [ "$got" = "$3" ]; then echo "OK $1"; else echo "FAIL $1 (esperado '$3', obtenido '$got')"; FAILS=$((FAILS+1)); fi; }

ADDR_RE='^[A-Za-z0-9._-]+:[0-9]{1,5}$'   # misma gramatica que db/seed.sh

# --- mundo real 'valle-muerto': debe existir; se GUARDA su engine_address y se restaura tal cual -
# La prueba cambia temporalmente esa direccion (pasos de make seed). Nunca crea el mundo: si falta,
# falla aqui sin tocar nada (make -C infra migrate-test / migrate lo crea).
if [ "$(val "select count(*) from worlds where slug='valle-muerto'")" != "1" ]; then
  echo "FAIL preflight_default_world: no existe el mundo 'valle-muerto' en $DB (o no existe la base o no se pudo consultar). No se ha tocado nada. Ejecute make -C infra migrate-test (o migrate para la de desarrollo)."
  echo "RESULTADO: 1 comprobaciones FAIL"; exit 1
fi
# engine_address de 'valle-muerto' en la base de DESARROLLO (POSTGRES_DB del contenedor): si la
# prueba corre en otra base, al final se comprueba que la de desarrollo no se toco.
val_dev() { "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$POSTGRES_DB" -c "$1"' _ "$1" 2>/dev/null | tr -d '\r\n'; }
DEV_ADDR_BEFORE="$(val_dev "select engine_address from worlds where slug='valle-muerto'")"
SAVED_ADDR="$(val "select engine_address from worlds where slug='valle-muerto'")"
if [ -z "$SAVED_ADDR" ]; then
  echo "FAIL preflight_saved_address: no se pudo leer engine_address de 'valle-muerto'. No se ha tocado nada."
  echo "RESULTADO: 1 comprobaciones FAIL"; exit 1
fi
echo "INFO engine_address de 'valle-muerto' guardada al empezar: $SAVED_ADDR (se restaurara al salir)"
# Direccion de prueba distinta de la guardada.
TEST_ADDR="10.1.2.3:9999"; [ "$TEST_ADDR" = "$SAVED_ADDR" ] && TEST_ADDR="10.1.2.4:9998"

# restore_addr: vuelve a poner EXACTAMENTE la direccion guardada (variable psql, nunca concatenada).
restore_addr() {
  printf '%s\n' "update worlds set engine_address = :'addr' where slug = 'valle-muerto' and engine_address is distinct from :'addr';" \
    | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$2" -v addr="$1"' _ "$SAVED_ADDR" "$DB" >/dev/null 2>&1
}

# Bases de datos de usar y tirar para la guarda de migrate-down (seccion 12): nunca se ejecuta un
# migrate-down real sobre la base de desarrollo; todo "down" de esta prueba va a $SCR.
SCR="cdda_scratch_${SFX}"
REF="cdda_scratch_${SFX}_ref"     # referencia 000001..000003 (para el down de 000004)
REF2="cdda_scratch_${SFX}_ref2"   # referencia 000001..000002 (para el down de 000003)
# Volcados falsos: SOLO en un directorio propio bajo infra/ (ignorado por git, .test-backups-*),
# que la guarda recibe por BACKUP_DIR (relativo a infra/). La prueba NUNCA escribe en el
# infra/backups/ real: un SIGKILL no se puede atrapar y un volcado falso alli abriria la guarda.
TB=".test-backups-${SFX}"                # ruta relativa a infra/ (la que ve la guarda)
TMPB=""                                  # ruta absoluta de $TB una vez creado
REAL_BK="$HERE/../../backups"            # infra/backups real: solo se limpian restos de versiones antiguas

# cleanup: borra SOLO las filas de esta ejecucion (prefijo literal con delimitador y starts_with:
# en LIKE el '_' seria comodin) y restaura la direccion guardada. Devuelve 1 si algo falla.
# Cuentas y personajes usan el prefijo st_<sfx>_; las sesiones, user_agent st_<sfx> exacto; los
# mundos, st-<sfx>- (CHECK de 000003).
CLEANED=0
cleanup() {
  local p="st_${SFX}_" pw="st-${SFX}-" pa="st_${SFX}" ok=1 left got
  CLEANED=1
  if ! sql "delete from characters where starts_with(name, '$p'); delete from sessions where user_agent = '$pa'; delete from accounts where starts_with(lower(username), '$p'); delete from worlds where starts_with(slug, '$pw');"; then
    echo "FAIL cleanup_rows: $(short_err)"; ok=0
  fi
  left="$(val "select (select count(*) from characters where starts_with(name, '$p')) + (select count(*) from sessions where user_agent = '$pa') + (select count(*) from accounts where starts_with(lower(username), '$p')) + (select count(*) from worlds where starts_with(slug, '$pw'))")"
  if [ "$left" != "0" ]; then echo "FAIL cleanup_rows_left (quedan '$left' filas de esta ejecucion)"; ok=0; fi
  # bases de usar y tirar y el directorio propio de volcados falsos
  for d in "$SCR" "$REF" "$REF2"; do
    if ! psql_in postgres "drop database if exists $d with (force)"; then echo "FAIL cleanup_drop_$d: $(short_err)"; ok=0; fi
  done
  left="$(val_in postgres "select count(*) from pg_database where datname in ('$SCR','$REF','$REF2')")"
  if [ "$left" != "0" ]; then echo "FAIL cleanup_scratch_dbs_left ('$left')"; ok=0; fi
  if [ -n "$TMPB" ]; then
    rm -rf "$TMPB"
    if [ -e "$TMPB" ]; then echo "FAIL cleanup_test_backups_left ($TB)"; ok=0; fi
  fi
  restore_addr || { echo "FAIL cleanup_restore_address (fallo el update)"; ok=0; }
  got="$(val "select engine_address from worlds where slug='valle-muerto'")"
  if [ "$got" = "$SAVED_ADDR" ]; then
    echo "OK engine_address_restored_after_run ($got, igual a la guardada al empezar)"
  else
    echo "FAIL engine_address_restored_after_run (guardada '$SAVED_ADDR', ahora '$got')"; ok=0
  fi
  [ "$ok" = "1" ]
}
# Salida anomala (exit a mitad, INT/TERM): limpiar igualmente y no dar por buena la ejecucion.
on_exit() {
  local rc=$?
  trap - EXIT
  if [ "$CLEANED" != "1" ]; then cleanup || rc=1; fi
  exit "$rc"
}
trap on_exit EXIT
trap 'exit 130' INT TERM

# Restos de ejecuciones MATADAS (SIGKILL/OOM no pasan por el trap):
# - volcados falsos que una version anterior de esta prueba escribia en el infra/backups/ real:
#   se borran (abririan la guarda durante 1 h);
# - bases cdda_scratch_% y directorios .test-backups-* de otras ejecuciones: solo se INFORMAN
#   (podrian ser de una ejecucion en curso; se borran a mano).
for f in "$REAL_BK"/cdda-st-*.dump; do
  [ -e "$f" ] || continue
  if rm -f "$f"; then echo "INFO borrado volcado falso de una ejecucion anterior: infra/backups/${f##*/}"
  else echo "FAIL stale_dummy_backup_remove ($f)"; FAILS=$((FAILS+1)); fi
done
stale_dbs="$(val_in postgres "select coalesce(string_agg(datname, ' ' order by datname), '') from pg_database where starts_with(datname, 'cdda_scratch_')")"
[ -n "$stale_dbs" ] && echo "INFO bases de usar y tirar de ejecuciones anteriores (borrar a mano si ya no corre ninguna prueba): $stale_dbs"
for d in "$HERE"/../../.test-backups-*; do
  [ -e "$d" ] && echo "INFO directorio de volcados de prueba de una ejecucion anterior: infra/${d##*/}"
done

# --- fixtures ---
sql "insert into accounts(username,password_hash) values ('st_${SFX}_A','x'),('st_${SFX}_B','x'),('st_${SFX}_C','x');
     insert into worlds(slug,name,engine_address) values ('st-${SFX}-w','w','e:1');" \
  || { echo "FAIL fixtures (existe el esquema? make -C infra migrate)"; exit 1; }
A="(select id from accounts where username='st_${SFX}_A')"
B="(select id from accounts where username='st_${SFX}_B')"
C="(select id from accounts where username='st_${SFX}_C')"
W="(select id from worlds where slug='st-${SFX}-w')"

# 1. username unico sin distinguir mayusculas
expect_ok   username_first_insert  "insert into accounts(username,password_hash) values ('St_${SFX}_Ana','x')"
expect_fail username_case_insensitive_unique 23505 accounts_username_lower_uidx "insert into accounts(username,password_hash) values (lower('St_${SFX}_Ana'),'x')"

# 2. un solo personaje vivo por cuenta y mundo
expect_ok   character_first_alive  "insert into characters(account_id,world_id,name) values ($A,$W,'st_${SFX}_c1')"
expect_fail character_second_alive_rejected 23505 characters_one_alive_uidx "insert into characters(account_id,world_id,name) values ($A,$W,'st_${SFX}_c2')"

# 3. vivo + muerto se aceptan
expect_ok   character_dead_alongside_alive "insert into characters(account_id,world_id,name,status) values ($A,$W,'st_${SFX}_c3','dead')"
expect_ok   character_second_dead "insert into characters(account_id,world_id,name,status) values ($A,$W,'st_${SFX}_c4','dead')"

# 4. restrict: borrar cuenta o mundo con personajes falla
expect_fail account_delete_restricted_by_characters 23503 characters_account_id_fkey "delete from accounts where id = $A"
expect_fail world_delete_restricted_by_characters 23503 characters_world_id_fkey "delete from worlds where id = $W"
expect_val  account_still_present "select count(*) from accounts where id = $A" 1

# 5. check de status
expect_fail character_status_check 23514 characters_status_check "insert into characters(account_id,world_id,name,status) values ($B,$W,'st_${SFX}_c5','zombi')"

# 6. sessions: token_hash unico; cascada al borrar una cuenta sin personajes
expect_ok   session_insert "insert into sessions(account_id,token_hash,expires_at,user_agent) values ($C,'\\x0102',now()+interval '1 day','st_${SFX}')"
expect_fail session_token_hash_unique 23505 sessions_token_hash_key "insert into sessions(account_id,token_hash,expires_at,user_agent) values ($C,'\\x0102',now()+interval '1 day','st_${SFX}')"
expect_ok   account_delete_without_characters "delete from accounts where id = $C"
expect_val  session_cascade_deleted "select count(*) from sessions where user_agent='st_${SFX}'" 0

# 7. world_clock: cascada con el mundo (mundo sin personajes)
expect_ok   world_clock_insert "insert into worlds(slug,name,engine_address) values ('st-${SFX}-w2','w2','e:2'); insert into world_clock(world_id) select id from worlds where slug='st-${SFX}-w2'"
expect_ok   world_delete_cascades_clock "delete from worlds where slug='st-${SFX}-w2'"
expect_val  world_clock_cascade_deleted "select count(*) from world_clock wc where not exists (select 1 from worlds w where w.id=wc.world_id)" 0

# 8. mundo por defecto (migracion 000002)
expect_val  default_world_single "select count(*) from worlds where slug='valle-muerto'" 1
# engine_address es configuracion del operador (make seed): no se exige un valor concreto, solo
# la gramatica host:puerto.
expect_val  default_world_fields "select name||'|'||pvp||'|'||max_players||'|'||status from worlds where slug='valle-muerto'" 'Valle Muerto|false|8|active'
expect_val  default_world_address_grammar "select (engine_address ~ '$ADDR_RE')::text from worlds where slug='valle-muerto'" true
expect_val  default_world_clock  "select current_turn from world_clock where world_id=(select id from worlds where slug='valle-muerto')" 0

# 9. idempotencia: ejecutar DIRECTAMENTE el up dos veces (sin migrate) no cambia el numero de filas
cnt() { val "select (select count(*) from worlds)||'/'||(select count(*) from world_clock)"; }
run_seed_sql() { "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$1"' _ "$DB" < "$HERE/../migrations/000002_default_world.up.sql" >/dev/null 2>&1; }
BEFORE="$(cnt)"
if run_seed_sql && run_seed_sql; then AFTER="$(cnt)"; else AFTER="la ejecucion directa fallo"; fi
if [ "$BEFORE" = "$AFTER" ] && [ -n "$BEFORE" ]; then echo "OK seed_up_idempotent_direct ($BEFORE)"; else echo "FAIL seed_up_idempotent_direct (antes '$BEFORE', despues '$AFTER')"; FAILS=$((FAILS+1)); fi
# sin "on conflict" el segundo insert fallaria con 23505 en worlds_slug_key. El preflight ya exige
# que 'valle-muerto' exista; ademas va en una transaccion con rollback: aunque el insert llegara a
# funcionar (FAIL), no deja ninguna fila.
expect_fail seed_duplicate_without_on_conflict 23505 worlds_slug_key "begin; insert into worlds(slug,name,engine_address) values ('valle-muerto','x','x:1'); rollback;"

# 10. make seed / db/seed.sh: validacion ANTES de tocar nada
SEEDSH="$HERE/../seed.sh"
addr_now() { val "select engine_address from worlds where slug='valle-muerto'"; }
seed_rejects() {  # <nombre> <valor>: debe salir con codigo != 0 y dejar la direccion intacta
  local before after rc
  before="$(addr_now)"
  bash "$SEEDSH" "$2" "$DB" >/dev/null 2>&1; rc=$?
  after="$(addr_now)"
  if [ "$rc" -ne 0 ] && [ "$before" = "$after" ] && [ -n "$before" ]; then echo "OK $1"; else echo "FAIL $1 (rc=$rc, antes '$before', despues '$after')"; FAILS=$((FAILS+1)); fi
}
seed_rejects seed_rejects_empty        ""
seed_rejects seed_rejects_no_colon     "bad"
seed_rejects seed_rejects_bad_chars    "ho st:77"
seed_rejects seed_rejects_empty_host   ":7777"
seed_rejects seed_rejects_port_70000   "127.0.0.1:70000"
seed_rejects seed_rejects_port_0       "127.0.0.1:0"
seed_rejects seed_rejects_injection    "x'; drop table worlds; --:1"
expect_val  worlds_table_survives_injection "select count(*) from worlds where slug='valle-muerto'" 1
# el nombre de base (parametro opcional de seed.sh / SEED_DB de make seed) tambien se valida antes
seed_rejects_db() {  # <nombre> <base>
  local before after rc
  before="$(addr_now)"
  bash "$SEEDSH" "$TEST_ADDR" "$2" >/dev/null 2>&1; rc=$?
  after="$(addr_now)"
  if [ "$rc" -ne 0 ] && [ "$before" = "$after" ] && [ -n "$before" ]; then echo "OK $1"; else echo "FAIL $1 (rc=$rc, antes '$before', despues '$after')"; FAILS=$((FAILS+1)); fi
}
seed_rejects_db seed_rejects_db_injection   "x;drop"
seed_rejects_db seed_rejects_db_digit_first "1cdda"
seed_rejects_db seed_rejects_db_unknown     "${DB}_no_existe"
# "Valor sin cambios" = la direccion GUARDADA al empezar (no un valor por defecto fijo).
if bash "$SEEDSH" "$TEST_ADDR" "$DB" >/dev/null 2>&1; then
  expect_val seed_changes_address "select engine_address from worlds where slug='valle-muerto'" "$TEST_ADDR"
else echo "FAIL seed_changes_address (seed.sh fallo)"; FAILS=$((FAILS+1)); fi
if bash "$SEEDSH" "$SAVED_ADDR" "$DB" >/dev/null 2>&1; then
  expect_val seed_restores_saved "select engine_address from worlds where slug='valle-muerto'" "$SAVED_ADDR"
else echo "FAIL seed_restores_saved (seed.sh fallo con la direccion guardada '$SAVED_ADDR')"; FAILS=$((FAILS+1)); fi
# mismo recorrido a traves de "make seed" (si hay make en el PATH; en MSYS2: export PATH=$PATH:/c/msys64/usr/bin)
if command -v make >/dev/null 2>&1; then
  MKDIR="$HERE/../.."
  make -C "$MKDIR" seed SEED_DB="$DB" ENGINE_ADDRESS="$TEST_ADDR" >/dev/null 2>&1
  expect_val make_seed_changes_address "select engine_address from worlds where slug='valle-muerto'" "$TEST_ADDR"
  make -C "$MKDIR" seed SEED_DB="$DB" ENGINE_ADDRESS="x'; drop table worlds; --:1" >/dev/null 2>&1; rc=$?
  if [ "$rc" -ne 0 ]; then echo "OK make_seed_rejects_injection"; else echo "FAIL make_seed_rejects_injection (rc=0)"; FAILS=$((FAILS+1)); fi
  expect_val make_seed_injection_untouched "select engine_address from worlds where slug='valle-muerto'" "$TEST_ADDR"
  make -C "$MKDIR" seed SEED_DB="$DB" ENGINE_ADDRESS="$SAVED_ADDR" >/dev/null 2>&1
  expect_val make_seed_restores_saved "select engine_address from worlds where slug='valle-muerto'" "$SAVED_ADDR"
else
  echo "FAIL make_seed (make no esta en el PATH)"; FAILS=$((FAILS+1))
fi
# el camino psql (-v addr + :'addr' por stdin) NO ejecuta una cadena maliciosa: se guarda como texto literal
EVIL="x'; drop table worlds; --:1"
printf '%s\n' "update worlds set engine_address = :'addr' where slug = 'st-${SFX}-w';" \
  | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$2" -v addr="$1"' _ "$EVIL" "$DB" >/dev/null 2>&1
expect_val  psql_variable_keeps_injection_literal "select count(*) from worlds where slug='st-${SFX}-w' and engine_address = \$\$x'; drop table worlds; --:1\$\$" 1
expect_val  psql_variable_worlds_still_exist "select to_regclass('public.worlds') is not null" t

# 11. migracion 000003_hardening: CHECK con nombre explicito (SQLSTATE 23514), indices y saved_at
# 11a. worlds.slug ~ '^[a-z0-9-]{1,64}$' (worlds_slug_format_chk)
expect_ok   worlds_slug_valid_accepted       "insert into worlds(slug,name,engine_address) values ('st-${SFX}-ok','x','e:1')"
expect_fail worlds_slug_underscore_rejected  23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values ('st_${SFX}_bad','x','e:1'); rollback;"
expect_fail worlds_slug_uppercase_rejected   23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values ('St-${SFX}-bad','x','e:1'); rollback;"
expect_fail worlds_slug_empty_rejected       23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values ('','x','e:1'); rollback;"
expect_fail worlds_slug_space_rejected       23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values ('st-${SFX} x','x','e:1'); rollback;"
expect_fail worlds_slug_newline_rejected     23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values (E'st-${SFX}-nl\\n','x','e:1'); rollback;"
expect_fail worlds_slug_kelvin_rejected      23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values (U&'st-${SFX}-\\212A','x','e:1'); rollback;"
expect_fail worlds_slug_accent_rejected      23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values (U&'st-${SFX}-\\00e9','x','e:1'); rollback;"
# 'st-' + sfx + '-' + relleno: 64 caracteres se aceptan, 65 no.
expect_ok   worlds_slug_64_accepted          "insert into worlds(slug,name,engine_address) values ('st-${SFX}-'||repeat('a',60-length('${SFX}')),'x','e:1')"
expect_val  worlds_slug_64_length            "select length(slug) from worlds where starts_with(slug,'st-${SFX}-a')" 64
expect_fail worlds_slug_65_rejected          23514 worlds_slug_format_chk "begin; insert into worlds(slug,name,engine_address) values ('st-${SFX}-b'||repeat('a',60-length('${SFX}')),'x','e:1'); rollback;"
expect_fail worlds_slug_update_rejected      23514 worlds_slug_format_chk "begin; update worlds set slug='st_${SFX}_w' where slug='st-${SFX}-w'; rollback;"
# 11b. worlds.status in ('active','inactive') (worlds_status_chk)
expect_ok   worlds_status_inactive_accepted  "insert into worlds(slug,name,engine_address,status) values ('st-${SFX}-inact','x','e:1','inactive')"
expect_fail worlds_status_rejected           23514 worlds_status_chk "begin; insert into worlds(slug,name,engine_address,status) values ('st-${SFX}-st','x','e:1','deleted'); rollback;"
expect_fail worlds_status_case_rejected      23514 worlds_status_chk "begin; update worlds set status='Active' where slug='st-${SFX}-w'; rollback;"
# 11c. worlds.time_scale > 0 (worlds_time_scale_chk)
expect_ok   worlds_time_scale_2_accepted     "insert into worlds(slug,name,engine_address,time_scale) values ('st-${SFX}-ts','x','e:1',2)"
expect_fail worlds_time_scale_zero_rejected  23514 worlds_time_scale_chk "begin; insert into worlds(slug,name,engine_address,time_scale) values ('st-${SFX}-t0','x','e:1',0); rollback;"
expect_fail worlds_time_scale_neg_rejected   23514 worlds_time_scale_chk "begin; update worlds set time_scale=-1 where slug='st-${SFX}-w'; rollback;"
# 11d. accounts.role in ('player','admin') (accounts_role_chk)
expect_ok   accounts_role_admin_accepted     "insert into accounts(username,password_hash,role) values ('st_${SFX}_adm','x','admin')"
expect_fail accounts_role_rejected           23514 accounts_role_chk "begin; insert into accounts(username,password_hash,role) values ('st_${SFX}_root','x','root'); rollback;"
expect_fail accounts_role_case_rejected      23514 accounts_role_chk "begin; update accounts set role='Admin' where username='st_${SFX}_A'; rollback;"
# 11e. nombres y definiciones reales de las restricciones; VALIDADAS (no "not valid": las filas
# existentes, incluida la semilla, se comprobaron al aplicar la migracion)
expect_val  check_def_worlds_slug   "select pg_get_constraintdef(oid) from pg_constraint where conname='worlds_slug_format_chk' and conrelid='public.worlds'::regclass" "CHECK ((slug ~ '^[a-z0-9-]{1,64}\$'::text))"
expect_val  check_def_worlds_status "select pg_get_constraintdef(oid) from pg_constraint where conname='worlds_status_chk' and conrelid='public.worlds'::regclass" "CHECK ((status = ANY (ARRAY['active'::text, 'inactive'::text])))"
expect_val  check_def_time_scale    "select pg_get_constraintdef(oid) from pg_constraint where conname='worlds_time_scale_chk' and conrelid='public.worlds'::regclass" "CHECK ((time_scale > 0))"
expect_val  check_def_accounts_role "select pg_get_constraintdef(oid) from pg_constraint where conname='accounts_role_chk' and conrelid='public.accounts'::regclass" "CHECK ((role = ANY (ARRAY['player'::text, 'admin'::text])))"
expect_val  checks_validated        "select count(*) from pg_constraint where contype='c' and convalidated and conname in ('worlds_slug_format_chk','worlds_status_chk','worlds_time_scale_chk','accounts_role_chk')" 4
# 11f. la semilla (000002) cumple los CHECK, y ninguna fila los incumple
expect_val  seed_world_satisfies_checks "select count(*) from worlds where slug='valle-muerto' and slug ~ '^[a-z0-9-]{1,64}\$' and status in ('active','inactive') and time_scale > 0" 1
expect_val  no_row_violates_checks      "select (select count(*) from worlds where not (slug ~ '^[a-z0-9-]{1,64}\$' and status in ('active','inactive') and time_scale > 0)) + (select count(*) from accounts where role not in ('player','admin'))" 0
# 11g. indices (definicion exacta)
expect_val  index_sessions_expires_at  "select indexdef from pg_indexes where schemaname='public' and indexname='sessions_expires_at_idx'"  'CREATE INDEX sessions_expires_at_idx ON public.sessions USING btree (expires_at)'
expect_val  index_audit_log_created_at "select indexdef from pg_indexes where schemaname='public' and indexname='audit_log_created_at_idx'" 'CREATE INDEX audit_log_created_at_idx ON public.audit_log USING btree (created_at)'
expect_val  index_characters_world_id  "select indexdef from pg_indexes where schemaname='public' and indexname='characters_world_id_idx'"  'CREATE INDEX characters_world_id_idx ON public.characters USING btree (world_id)'
expect_val  index_characters_account_id "select indexdef from pg_indexes where schemaname='public' and indexname='characters_account_id_idx'" 'CREATE INDEX characters_account_id_idx ON public.characters USING btree (account_id)'
# 11h. characters.saved_at timestamptz, admite NULL y sin valor por defecto
expect_val  saved_at_column "select data_type||'|'||is_nullable||'|'||coalesce(column_default,'-') from information_schema.columns where table_schema='public' and table_name='characters' and column_name='saved_at'" 'timestamp with time zone|YES|-'
expect_ok   saved_at_accepts_null  "insert into characters(account_id,world_id,name,status,saved_at) values ($B,$W,'st_${SFX}_s1','dead',null)"
expect_val  saved_at_is_null       "select count(*) from characters where name='st_${SFX}_s1' and saved_at is null" 1
expect_ok   saved_at_accepts_value "update characters set saved_at = now() where name='st_${SFX}_s1'"
expect_val  saved_at_is_set        "select count(*) from characters where name='st_${SFX}_s1' and saved_at is not null" 1

# 11i. migracion 000004_character_engine_version: characters.savegame_version integer, admite NULL
# (filas escritas por el motor antes de la columna / personaje aun no creado), sin valor por
# defecto, CHECK con nombre explicito characters_savegame_version_chk: NULL o > 0.
expect_val  savegame_version_column "select data_type||'|'||is_nullable||'|'||coalesce(column_default,'-') from information_schema.columns where table_schema='public' and table_name='characters' and column_name='savegame_version'" 'integer|YES|-'
expect_val  check_def_savegame_version "select pg_get_constraintdef(oid) from pg_constraint where conname='characters_savegame_version_chk' and conrelid='public.characters'::regclass" "CHECK (((savegame_version IS NULL) OR (savegame_version > 0)))"
expect_val  savegame_version_check_validated "select count(*) from pg_constraint where contype='c' and convalidated and conname='characters_savegame_version_chk' and conrelid='public.characters'::regclass" 1
# positivos (controles): NULL (por defecto y explicito), 1 y un valor grande; filas st_ (las borra cleanup)
expect_ok   savegame_version_default_null  "insert into characters(account_id,world_id,name,status) values ($B,$W,'st_${SFX}_v0','dead')"
expect_val  savegame_version_is_null       "select count(*) from characters where name='st_${SFX}_v0' and savegame_version is null" 1
expect_ok   savegame_version_explicit_null "insert into characters(account_id,world_id,name,status,savegame_version) values ($B,$W,'st_${SFX}_vn','dead',null)"
expect_ok   savegame_version_1_accepted    "insert into characters(account_id,world_id,name,status,savegame_version) values ($B,$W,'st_${SFX}_v1','dead',1)"
expect_ok   savegame_version_max_accepted  "insert into characters(account_id,world_id,name,status,savegame_version) values ($B,$W,'st_${SFX}_vm','dead',2147483647)"
expect_ok   savegame_version_update_to_39  "update characters set savegame_version = 39 where name='st_${SFX}_v0'"
expect_val  savegame_version_is_39         "select savegame_version from characters where name='st_${SFX}_v0'" 39
# negativos: 0 y negativos (insert y update), SQLSTATE 23514 + nombre de la restriccion
expect_fail savegame_version_zero_rejected       23514 characters_savegame_version_chk "begin; insert into characters(account_id,world_id,name,status,savegame_version) values ($B,$W,'st_${SFX}_vz','dead',0); rollback;"
expect_fail savegame_version_negative_rejected   23514 characters_savegame_version_chk "begin; insert into characters(account_id,world_id,name,status,savegame_version) values ($B,$W,'st_${SFX}_vneg','dead',-1); rollback;"
expect_fail savegame_version_min_int_rejected    23514 characters_savegame_version_chk "begin; insert into characters(account_id,world_id,name,status,savegame_version) values ($B,$W,'st_${SFX}_vmin','dead',-2147483648); rollback;"
expect_fail savegame_version_update_zero_rejected 23514 characters_savegame_version_chk "begin; update characters set savegame_version = 0 where name='st_${SFX}_v1'; rollback;"

# 12. migrate-down: guarda (db/guard_migrate_down.sh) y down/up de 000004 y 000003, SIEMPRE sobre
# una base de usar y tirar ($SCR, migrada con "make migrate MIGRATE_DB=..."). La base de la prueba
# nunca recibe un migrate-down: se comprueba al final que sigue en la version 4 y sin cambios.
GUARD="$HERE/../guard_migrate_down.sh"
MK="$HERE/../.."
DEV_VER_BEFORE="$(val "select version||'/'||dirty from schema_migrations")"
ver_in() { val_in "$1" "select version||'/'||dirty from schema_migrations"; }
chars_in() { val_in "$1" "select count(*) from characters"; }
# guard_case <nombre> <0=sigue|1=negada> <args de la guarda...>: una negativa solo cuenta si el
# mensaje dice "No se ha tocado nada" (un fallo cualquiera del script no pasa por negativa).
guard_case() {
  local n="$1" want="$2" out rc; shift 2
  out="$(bash "$GUARD" "$@" 2>&1)"; rc=$?
  if [ "$want" = 0 ] && [ "$rc" -eq 0 ]; then echo "OK $n"; return; fi
  if [ "$want" = 1 ] && [ "$rc" -ne 0 ]; then
    case "$out" in *"No se ha tocado nada"*) echo "OK $n"; return;; esac
  fi
  echo "FAIL $n (esperado $want, rc=$rc): $(printf '%s' "$out" | head -3 | tr '\r\n' '  ')"; FAILS=$((FAILS+1))
}
# make_case <nombre> <0|1> <args de make...>
make_case() {
  local n="$1" want="$2" out rc; shift 2
  out="$(make -C "$MK" "$@" 2>&1)"; rc=$?
  if { [ "$want" = 0 ] && [ "$rc" -eq 0 ]; } || { [ "$want" = 1 ] && [ "$rc" -ne 0 ]; }; then echo "OK $n"
  else echo "FAIL $n (esperado $want, rc=$rc): $(printf '%s' "$out" | tail -3 | tr '\r\n' '  ')"; FAILS=$((FAILS+1)); fi
}
# esquema sin comentarios ni lineas \restrict (pg_dump 16.10+ pone una clave aleatoria) y sin la
# tabla de control de golang-migrate
schema_of() {
  "${COMPOSE[@]}" exec -T postgres sh -c 'pg_dump -s --no-owner -T public.schema_migrations -U "$POSTGRES_USER" -d "$1"' _ "$1" 2>/dev/null \
    | tr -d '\r' | grep -v -e '^\\restrict' -e '^\\unrestrict' -e '^--' -e '^$'
}

# Seguridad: antes de lanzar NINGUN "make migrate-down" real, la receta (make -n, y tambien con
# -i, que ignoraria el fallo de una linea aparte) debe tener la guarda y el "down 1" en la MISMA
# linea unidos por "&&", con MIGRATE_DB=$SCR en ambos; si no (Makefile antiguo o roto), la seccion
# entera se salta con FAIL: esta prueba jamas puede revertir la base de desarrollo.
recipe_shape() {  # <args extra de make...>: "ok" o el motivo
  make -n "$@" -C "$MK" migrate-down CONFIRM=yes MIGRATE_DB="$SCR" BACKUP_DIR="$TB" 2>&1 | awk -v db="$SCR" -v tb="$TB" '
    /guard_migrate_down\.sh/ && !seen { seen=1; g=index($0, "guard_migrate_down.sh"); a=index($0, "&&"); d=index($0, "down 1")
      ok = (a > g && d > a && index(substr($0, 1, a), db) > 0 && index(substr($0, a), db) > 0 && index(substr($0, 1, a), tb) > 0) }
    END { print (seen && ok) ? "ok" : "mal (seen=" seen+0 " ok=" ok+0 ")" }'
}
shape="$(command -v make >/dev/null 2>&1 && recipe_shape)"
shape_i="$(command -v make >/dev/null 2>&1 && recipe_shape -i)"
if ! command -v make >/dev/null 2>&1; then
  echo "FAIL migrate_down_guard (make no esta en el PATH)"; FAILS=$((FAILS+1))
elif [ "$shape" != "ok" ] || [ "$shape_i" != "ok" ]; then
  echo "FAIL migrate_down_recipe_guard_and_down_one_line ($shape / -i: $shape_i): se saltan las pruebas de migrate-down"; FAILS=$((FAILS+1))
elif ! psql_in postgres "create database $SCR" || ! psql_in postgres "create database $REF" || ! psql_in postgres "create database $REF2"; then
  echo "FAIL scratch_create: $(short_err)"; FAILS=$((FAILS+1))
elif ! mkdir "$HERE/../../$TB"; then
  echo "FAIL test_backups_dir_create ($TB)"; FAILS=$((FAILS+1))
else
  TMPB="$(cd "$HERE/../../$TB" && pwd)"
  echo "OK migrate_down_recipe_guard_and_down_one_line (con y sin make -i)"
  # BACKUP_DIR y FORCE_WITH_BACKUP exportados en el entorno no llegan a la guarda (make -n)
  envline="$(BACKUP_DIR="$TB" FORCE_WITH_BACKUP=yes make -n -C "$MK" migrate-down CONFIRM=yes MIGRATE_DB="$SCR" 2>&1 | grep guard_migrate_down.sh)"
  case "$envline" in
    *"guard_migrate_down.sh \"$SCR\" \"\" \"\""*) echo "OK make_env_backup_dir_and_force_ignored";;
    *) echo "FAIL make_env_backup_dir_and_force_ignored: $envline"; FAILS=$((FAILS+1));;
  esac
  # base sin esquema (sin tabla characters): nada que proteger, la guarda deja seguir
  guard_case guard_no_characters_table_proceeds 0 "$REF" "" "$TB"
  make_case  scratch_migrate_up 0 migrate MIGRATE_DB="$SCR"
  expect_val_in() { local got; got="$(val_in "$2" "$3")"; if [ "$got" = "$4" ]; then echo "OK $1"; else echo "FAIL $1 (esperado '$4', obtenido '$got')"; FAILS=$((FAILS+1)); fi; }
  expect_val_in scratch_at_version_4 "$SCR" "select version||'/'||dirty from schema_migrations" '4/false'
  guard_case guard_empty_characters_proceeds 0 "$SCR" "" "$TB"
  # personaje desechable (cuenta y mundo desechables) en la base de usar y tirar
  if psql_in "$SCR" "insert into accounts(username,password_hash) values ('st_${SFX}_g','x');
       insert into worlds(slug,name,engine_address) values ('st-${SFX}-g','g','e:1');
       insert into characters(account_id,world_id,name) select a.id, w.id, 'st_${SFX}_gc' from accounts a, worlds w where a.username='st_${SFX}_g' and w.slug='st-${SFX}-g'"; then
    echo "OK scratch_character_fixture"
  else echo "FAIL scratch_character_fixture: $(short_err)"; FAILS=$((FAILS+1)); fi
  guard_case guard_refuses_with_character        1 "$SCR" ""    "$TB"
  out="$(bash "$GUARD" "$SCR" "" "$TB" 2>&1)"
  case "$out" in *"1 personaje"*) echo "OK guard_message_counts_characters";; *) echo "FAIL guard_message_counts_characters: $(printf '%s' "$out" | head -2 | tr '\r\n' '  ')"; FAILS=$((FAILS+1));; esac
  # Volcados falsos (solo en $TB). Un volcado valido = cabecera "PGDMP" (pg_dump -Fc), no vacio,
  # nombre cdda-*.dump, < 1 h, manifiesto y .verified que coinciden (Task 4b). Cada caso negativo
  # se anade ANTES del valido.
  pgdmp() { printf 'PGDMP\001\016\000\004\010' > "$1"; }   # cabecera de pg_dump -Fc + unos bytes
  # vmanifest/vsign <x.dump>: manifiesto VALIDO para la base de la guarda ($SCR, creado ahora) y
  # .verified con el sha256 del volcado y del manifiesto (lo que escribe restore-test con RESTORE OK).
  # Cada fixture negativa lleva un conjunto valido: solo la regla que nombra (cabecera, vacio, fecha,
  # nombre) puede rechazarla.
  vmanifest() { printf '%s\n' '# cdda-backup-manifest v1' "dump ${1##*/}" "database $SCR" "created $(date -u +%Y-%m-%dT%H:%M:%SZ)" end > "${1%.dump}.manifest"; }
  vsign() {
    local b="${1##*/}" m="${1%.dump}.manifest"
    printf '%s  %s\n%s  %s\n' "$(sha256sum < "$1" | cut -c1-64)" "$b" "$(sha256sum < "$m" | cut -c1-64)" "${m##*/}" > "$1.verified"
  }
  vset() { vmanifest "$1"; vsign "$1"; }
  guard_case guard_refuses_force_no_backups      1 "$SCR" yes   "$TB"
  guard_case guard_refuses_force_missing_dir     1 "$SCR" yes   "$TB/no-existe"
  printf 'x' > "$TMPB/cdda-onebyte.dump"; vset "$TMPB/cdda-onebyte.dump"
  guard_case guard_refuses_force_one_byte_file   1 "$SCR" yes   "$TB"
  printf 'hola, esto no es un volcado de pg_dump\n' > "$TMPB/cdda-junk.dump"; vset "$TMPB/cdda-junk.dump"
  guard_case guard_refuses_force_arbitrary_bytes 1 "$SCR" yes   "$TB"
  printf 'PGDM' > "$TMPB/cdda-short.dump"; vset "$TMPB/cdda-short.dump"
  guard_case guard_refuses_force_truncated_header 1 "$SCR" yes  "$TB"
  : > "$TMPB/cdda-empty.dump"; vset "$TMPB/cdda-empty.dump"
  guard_case guard_refuses_force_empty_backup    1 "$SCR" yes   "$TB"
  pgdmp "$TMPB/cdda-old.dump"; vset "$TMPB/cdda-old.dump"; touch -d '2 hours ago' "$TMPB/cdda-old.dump"
  guard_case guard_refuses_force_old_pgdmp       1 "$SCR" yes   "$TB"
  pgdmp "$TMPB/cdda-future.dump"; vset "$TMPB/cdda-future.dump"; touch -d '2 hours' "$TMPB/cdda-future.dump"
  guard_case guard_refuses_force_future_pgdmp    1 "$SCR" yes   "$TB"
  pgdmp "$TMPB/cdda-x.sql"; pgdmp "$TMPB/x-cdda.dump"; vset "$TMPB/x-cdda.dump"
  guard_case guard_refuses_force_wrong_name      1 "$SCR" yes   "$TB"
  # manifiesto FIRMADO (su .verified coincide) pero con la forma mal: cabecera, linea final "end" o
  # linea "dump <nombre>"; solo la regla de forma del manifiesto puede rechazar cada uno
  pgdmp "$TMPB/cdda-mhdr.dump"; vmanifest "$TMPB/cdda-mhdr.dump"
  sed -i '1s/.*/# cdda-backup-manifest v2/' "$TMPB/cdda-mhdr.manifest"; vsign "$TMPB/cdda-mhdr.dump"
  guard_case guard_refuses_force_signed_manifest_bad_header 1 "$SCR" yes "$TB"
  pgdmp "$TMPB/cdda-mend.dump"; vmanifest "$TMPB/cdda-mend.dump"
  sed -i '$d' "$TMPB/cdda-mend.manifest"; vsign "$TMPB/cdda-mend.dump"
  guard_case guard_refuses_force_signed_manifest_no_end 1 "$SCR" yes "$TB"
  pgdmp "$TMPB/cdda-mdump.dump"; vmanifest "$TMPB/cdda-mdump.dump"
  sed -i 's/^dump .*/dump cdda-otro.dump/' "$TMPB/cdda-mdump.manifest"; vsign "$TMPB/cdda-mdump.dump"
  guard_case guard_refuses_force_signed_manifest_other_dump 1 "$SCR" yes "$TB"
  # Task 4b: ademas de la cabecera y la fecha, la guarda exige el manifiesto y un .verified con el
  # sha256 del volcado y del manifiesto (lo escribe restore-test con RESTORE OK; aqui, a mano)
  pgdmp "$TMPB/cdda-x.dump"
  guard_case guard_refuses_force_pgdmp_without_manifest 1 "$SCR" yes "$TB"
  vmanifest "$TMPB/cdda-x.dump"
  guard_case guard_refuses_force_pgdmp_without_verified 1 "$SCR" yes "$TB"
  vsign "$TMPB/cdda-x.dump"
  guard_case guard_force_fresh_pgdmp_proceeds    0 "$SCR" yes   "$TB"
  # directorio de volcados: solo rutas relativas dentro de infra/. Van DESPUES del conjunto valido:
  # las tres primeras apuntan al MISMO directorio (que ahora tiene una copia valida), asi que solo
  # la regla de la ruta puede rechazarlas (antes las enmascaraba "no hay copia valida")
  guard_case guard_refuses_backup_dir_absolute   1 "$SCR" yes   "$TMPB"
  guard_case guard_refuses_backup_dir_dotdot     1 "$SCR" yes   "../infra/$TB"
  guard_case guard_refuses_backup_dir_dotdot_mid 1 "$SCR" yes   "$TB/../$TB"
  guard_case guard_refuses_backup_dir_bad_chars  1 "$SCR" yes   "$TB x"
  guard_case guard_refuses_backup_without_force  1 "$SCR" ""    "$TB"
  guard_case guard_refuses_force_YES             1 "$SCR" YES   "$TB"
  guard_case guard_refuses_force_yes_space       1 "$SCR" "yes " "$TB"
  guard_case guard_refuses_unknown_db            1 "${SCR}_nope" "" "$TB"
  guard_case guard_refuses_invalid_db_name       1 "x;drop" ""  "$TB"
  guard_case guard_refuses_db_name_digit_first   1 "1cdda" ""   "$TB"
  # a traves de make (sobre $SCR): CONFIRM=yes no basta con un personaje presente
  make_case  make_migrate_down_refused_with_character 1 migrate-down CONFIRM=yes MIGRATE_DB="$SCR"
  expect_val_in make_refused_version_unchanged "$SCR" "select version||'/'||dirty from schema_migrations" '4/false'
  expect_val_in make_refused_character_kept    "$SCR" "select count(*) from characters where name='st_${SFX}_gc'" 1
  make_case  make_migrate_down_no_confirm_refused 1 migrate-down MIGRATE_DB="$SCR"
  # con un volcado valido en $TB (BACKUP_DIR en la linea de comandos): FORCE_WITH_BACKUP exportado
  # en el entorno NO vale (solo en la linea de comandos de make, como CONFIRM)
  out="$(FORCE_WITH_BACKUP=yes make -C "$MK" migrate-down CONFIRM=yes MIGRATE_DB="$SCR" BACKUP_DIR="$TB" 2>&1)"; rc=$?
  if [ "$rc" -ne 0 ]; then echo "OK make_env_force_ignored"; else echo "FAIL make_env_force_ignored (rc=0)"; FAILS=$((FAILS+1)); fi
  expect_val_in make_env_force_version_unchanged "$SCR" "select version||'/'||dirty from schema_migrations" '4/false'
  # con personaje + FORCE_WITH_BACKUP=yes + volcado PGDMP reciente: baja UNA (000004 -> 3)
  make_case  make_force_with_fresh_backup_proceeds 0 migrate-down CONFIRM=yes FORCE_WITH_BACKUP=yes MIGRATE_DB="$SCR" BACKUP_DIR="$TB"
  expect_val_in make_force_down_to_version_3   "$SCR" "select version||'/'||dirty from schema_migrations" '3/false'
  expect_val_in make_force_down_character_kept "$SCR" "select count(*) from characters where name='st_${SFX}_gc'" 1
  rm -f "$TMPB"/*
  # sin volcado y de nuevo en 3 con el personaje: la guarda sigue negando (tambien a 000003)
  make_case  make_migrate_down_v3_refused_with_character 1 migrate-down CONFIRM=yes MIGRATE_DB="$SCR"
  expect_val_in make_refused_v3_version_unchanged "$SCR" "select version||'/'||dirty from schema_migrations" '3/false'
  make_case  scratch_migrate_up_again_1 0 migrate MIGRATE_DB="$SCR"
  expect_val_in scratch_back_to_version_4 "$SCR" "select version||'/'||dirty from schema_migrations" '4/false'
  # referencias aplicadas directamente con psql en bases vacias: REF = 000001..000003, REF2 = 000001..000002
  for f in 000001_init 000002_default_world 000003_hardening; do
    "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$1"' _ "$REF" < "$HERE/../migrations/$f.up.sql" >/dev/null 2>&1 \
      || { echo "FAIL reference_apply_$f"; FAILS=$((FAILS+1)); }
  done
  for f in 000001_init 000002_default_world; do
    "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$1"' _ "$REF2" < "$HERE/../migrations/$f.up.sql" >/dev/null 2>&1 \
      || { echo "FAIL reference2_apply_$f"; FAILS=$((FAILS+1)); }
  done
  # compare_schema <nombre> <base> <referencia>: pg_dump -s identico (y la referencia no vacia)
  compare_schema() {
    local s_db s_ref; s_db="$(schema_of "$2")"; s_ref="$(schema_of "$3")"
    case "$s_ref" in
      *"CREATE TABLE public.characters"*)
        if [ "$s_db" = "$s_ref" ]; then echo "OK $1 ($(printf '%s\n' "$s_ref" | wc -l | tr -d ' ') lineas de pg_dump -s)"
        else echo "FAIL $1: $(diff <(printf '%s\n' "$s_ref") <(printf '%s\n' "$s_db") | head -6 | tr '\r\n' '  ')"; FAILS=$((FAILS+1)); fi;;
      *) echo "FAIL $1 (volcado de referencia vacio o sin characters)"; FAILS=$((FAILS+1));;
    esac
  }
  # control: el esquema en 4 NO es igual a la referencia de 3 (la comparacion distingue la columna)
  s4="$(schema_of "$SCR")"; s3="$(schema_of "$REF")"
  if [ -n "$s4" ] && [ -n "$s3" ] && [ "$s4" != "$s3" ]; then echo "OK schema_v4_differs_from_v3_reference"
  else echo "FAIL schema_v4_differs_from_v3_reference (iguales o vacios)"; FAILS=$((FAILS+1)); fi
  # sin personajes: la guarda deja seguir; el down de 000004 deja EXACTAMENTE el esquema de 000003
  psql_in "$SCR" "delete from characters" || { echo "FAIL scratch_delete_characters: $(short_err)"; FAILS=$((FAILS+1)); }
  make_case  make_migrate_down_allowed_without_characters 0 migrate-down CONFIRM=yes MIGRATE_DB="$SCR"
  expect_val_in down_000004_version_3 "$SCR" "select version||'/'||dirty from schema_migrations" '3/false'
  expect_val_in down_000004_no_column "$SCR" "select count(*) from information_schema.columns where table_name='characters' and column_name='savegame_version'" 0
  expect_val_in down_000004_no_check  "$SCR" "select count(*) from pg_constraint where conname='characters_savegame_version_chk'" 0
  compare_schema down_000004_schema_equals_000003 "$SCR" "$REF"
  # y el down de 000003 deja EXACTAMENTE el esquema de 000002
  make_case  make_migrate_down_000003_without_characters 0 migrate-down CONFIRM=yes MIGRATE_DB="$SCR"
  expect_val_in down_000003_version_2 "$SCR" "select version||'/'||dirty from schema_migrations" '2/false'
  expect_val_in down_000003_no_checks  "$SCR" "select count(*) from pg_constraint where conname in ('worlds_slug_format_chk','worlds_status_chk','worlds_time_scale_chk','accounts_role_chk')" 0
  expect_val_in down_000003_no_indexes "$SCR" "select count(*) from pg_indexes where indexname in ('sessions_expires_at_idx','audit_log_created_at_idx','characters_world_id_idx','characters_account_id_idx')" 0
  expect_val_in down_000003_no_saved_at "$SCR" "select count(*) from information_schema.columns where table_name='characters' and column_name='saved_at'" 0
  compare_schema down_000003_schema_equals_000002 "$SCR" "$REF2"
  # y el up vuelve a funcionar (2 -> 4)
  make_case  scratch_migrate_up_again_2 0 migrate MIGRATE_DB="$SCR"
  expect_val_in up_again_version_4 "$SCR" "select version||'/'||dirty from schema_migrations" '4/false'
  expect_val_in up_again_checks    "$SCR" "select count(*) from pg_constraint where contype='c' and convalidated and conname in ('worlds_slug_format_chk','worlds_status_chk','worlds_time_scale_chk','accounts_role_chk','characters_savegame_version_chk')" 5
  expect_val_in up_again_savegame_version_column "$SCR" "select data_type||'|'||is_nullable from information_schema.columns where table_schema='public' and table_name='characters' and column_name='savegame_version'" 'integer|YES'
fi
# la base de la prueba ($DB; "dev_db" por historia: hasta I3 era la de desarrollo) no recibio
# ningun migrate-down
expect_val  dev_db_version_untouched "select version||'/'||dirty from schema_migrations" "$DEV_VER_BEFORE"
expect_val  dev_db_version_is_4      "select version||'/'||dirty from schema_migrations" '4/false'

# limpieza explicita (cuenta como comprobacion: borra las filas st_ y restaura la direccion guardada)
cleanup || FAILS=$((FAILS+1))
# y la engine_address de la base de DESARROLLO sigue igual (la prueba solo siembra en $DB)
got="$(val_dev "select engine_address from worlds where slug='valle-muerto'")"
if [ -n "$DEV_ADDR_BEFORE" ] && [ "$got" = "$DEV_ADDR_BEFORE" ]; then echo "OK dev_db_engine_address_untouched ($got)"
else echo "FAIL dev_db_engine_address_untouched (antes '$DEV_ADDR_BEFORE', ahora '$got')"; FAILS=$((FAILS+1)); fi

if [ "$FAILS" -ne 0 ]; then echo "RESULTADO: $FAILS comprobaciones FAIL"; exit 1; fi
echo "RESULTADO: todo OK"
