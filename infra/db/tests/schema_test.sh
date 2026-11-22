#!/usr/bin/env bash
# Prueba del esquema inicial (I1). Requiere la pila arriba (make -C infra up) y migrada
# (make -C infra migrate). Ejecuta psql DENTRO del contenedor postgres.
# Uso:  bash infra/db/tests/schema_test.sh      (o: make -C infra test-schema)
# Cada comprobacion imprime "OK <nombre>" o "FAIL <nombre>"; sale con 1 si hay algun FAIL.
# Es repetible: usa un sufijo unico por ejecucion y borra sus filas al salir (tambien con trap si
# termina a mitad o con INT/TERM). No depende de la engine_address configurada de 'valle-muerto':
# la guarda al empezar y la restaura EXACTAMENTE al salir (FAIL si no puede).
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/../.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
if docker compose version >/dev/null 2>&1; then
  COMPOSE=(docker compose)
else
  COMPOSE=(docker-compose)
fi

SFX="$$_$RANDOM"
FAILS=0

# sql "<sentencias>": devuelve el codigo de salida de psql (0 = todo bien). Descarta stdout y
# deja el stderr (con VERBOSITY=verbose: SQLSTATE y nombre de restriccion) en $ERR.
sql() {
  ERR="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -v VERBOSITY=verbose -q -U "$POSTGRES_USER" -d "$POSTGRES_DB" -c "$1"' _ "$1" 2>&1 >/dev/null)"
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
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$POSTGRES_DB" -c "$1"' _ "$1" 2>/dev/null | tr -d '\r\n'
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
# falla aqui sin tocar nada (make -C infra migrate lo crea).
if [ "$(val "select count(*) from worlds where slug='valle-muerto'")" != "1" ]; then
  echo "FAIL preflight_default_world: no existe el mundo 'valle-muerto' (o no se pudo consultar la base). No se ha tocado nada. Ejecute make -C infra migrate."
  echo "RESULTADO: 1 comprobaciones FAIL"; exit 1
fi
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
    | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$POSTGRES_DB" -v addr="$1"' _ "$SAVED_ADDR" >/dev/null 2>&1
}

# cleanup: borra SOLO las filas de esta ejecucion (prefijo literal con starts_with: en LIKE el '_'
# seria comodin) y restaura la direccion guardada. Devuelve 1 (y lo informa) si algo falla.
CLEANED=0
cleanup() {
  local p="st_${SFX}" ok=1 left got
  CLEANED=1
  if ! sql "delete from characters where starts_with(name, '$p'); delete from sessions where user_agent = '$p'; delete from accounts where starts_with(lower(username), '$p'); delete from worlds where starts_with(slug, '$p');"; then
    echo "FAIL cleanup_rows: $(short_err)"; ok=0
  fi
  left="$(val "select (select count(*) from characters where starts_with(name, '$p')) + (select count(*) from sessions where user_agent = '$p') + (select count(*) from accounts where starts_with(lower(username), '$p')) + (select count(*) from worlds where starts_with(slug, '$p'))")"
  if [ "$left" != "0" ]; then echo "FAIL cleanup_rows_left (quedan '$left' filas de esta ejecucion)"; ok=0; fi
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

# --- fixtures ---
sql "insert into accounts(username,password_hash) values ('st_${SFX}_A','x'),('st_${SFX}_B','x'),('st_${SFX}_C','x');
     insert into worlds(slug,name,engine_address) values ('st_${SFX}_w','w','e:1');" \
  || { echo "FAIL fixtures (existe el esquema? make -C infra migrate)"; exit 1; }
A="(select id from accounts where username='st_${SFX}_A')"
B="(select id from accounts where username='st_${SFX}_B')"
C="(select id from accounts where username='st_${SFX}_C')"
W="(select id from worlds where slug='st_${SFX}_w')"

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
expect_ok   world_clock_insert "insert into worlds(slug,name,engine_address) values ('st_${SFX}_w2','w2','e:2'); insert into world_clock(world_id) select id from worlds where slug='st_${SFX}_w2'"
expect_ok   world_delete_cascades_clock "delete from worlds where slug='st_${SFX}_w2'"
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
run_seed_sql() { "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$POSTGRES_DB"' < "$HERE/../migrations/000002_default_world.up.sql" >/dev/null 2>&1; }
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
  ENGINE_ADDRESS="$2" bash "$SEEDSH" >/dev/null 2>&1; rc=$?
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
# "Valor sin cambios" = la direccion GUARDADA al empezar (no un valor por defecto fijo).
if ENGINE_ADDRESS="$TEST_ADDR" bash "$SEEDSH" >/dev/null 2>&1; then
  expect_val seed_changes_address "select engine_address from worlds where slug='valle-muerto'" "$TEST_ADDR"
else echo "FAIL seed_changes_address (seed.sh fallo)"; FAILS=$((FAILS+1)); fi
if ENGINE_ADDRESS="$SAVED_ADDR" bash "$SEEDSH" >/dev/null 2>&1; then
  expect_val seed_restores_saved "select engine_address from worlds where slug='valle-muerto'" "$SAVED_ADDR"
else echo "FAIL seed_restores_saved (seed.sh fallo con la direccion guardada '$SAVED_ADDR')"; FAILS=$((FAILS+1)); fi
# mismo recorrido a traves de "make seed" (si hay make en el PATH; en MSYS2: export PATH=$PATH:/c/msys64/usr/bin)
if command -v make >/dev/null 2>&1; then
  MKDIR="$HERE/../.."
  make -C "$MKDIR" seed ENGINE_ADDRESS="$TEST_ADDR" >/dev/null 2>&1
  expect_val make_seed_changes_address "select engine_address from worlds where slug='valle-muerto'" "$TEST_ADDR"
  make -C "$MKDIR" seed ENGINE_ADDRESS="x'; drop table worlds; --:1" >/dev/null 2>&1; rc=$?
  if [ "$rc" -ne 0 ]; then echo "OK make_seed_rejects_injection"; else echo "FAIL make_seed_rejects_injection (rc=0)"; FAILS=$((FAILS+1)); fi
  expect_val make_seed_injection_untouched "select engine_address from worlds where slug='valle-muerto'" "$TEST_ADDR"
  make -C "$MKDIR" seed ENGINE_ADDRESS="$SAVED_ADDR" >/dev/null 2>&1
  expect_val make_seed_restores_saved "select engine_address from worlds where slug='valle-muerto'" "$SAVED_ADDR"
else
  echo "FAIL make_seed (make no esta en el PATH)"; FAILS=$((FAILS+1))
fi
# el camino psql (-v addr + :'addr' por stdin) NO ejecuta una cadena maliciosa: se guarda como texto literal
EVIL="x'; drop table worlds; --:1"
printf '%s\n' "update worlds set engine_address = :'addr' where slug = 'st_${SFX}_w';" \
  | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$POSTGRES_DB" -v addr="$1"' _ "$EVIL" >/dev/null 2>&1
expect_val  psql_variable_keeps_injection_literal "select count(*) from worlds where slug='st_${SFX}_w' and engine_address = \$\$x'; drop table worlds; --:1\$\$" 1
expect_val  psql_variable_worlds_still_exist "select to_regclass('public.worlds') is not null" t

# limpieza explicita (cuenta como comprobacion: borra las filas st_ y restaura la direccion guardada)
cleanup || FAILS=$((FAILS+1))

if [ "$FAILS" -ne 0 ]; then echo "RESULTADO: $FAILS comprobaciones FAIL"; exit 1; fi
echo "RESULTADO: todo OK"
