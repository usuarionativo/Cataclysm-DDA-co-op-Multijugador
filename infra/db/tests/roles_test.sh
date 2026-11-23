#!/usr/bin/env bash
# Prueba de los roles con permisos minimos (I3, Task 2): cdda_gateway y cdda_engine.
# Requiere la pila arriba y la base de pruebas migrada (make -C infra test-roles hace migrate-test,
# que crea cdda_test, la migra y aplica make roles). Ejecuta psql DENTRO del contenedor postgres:
#   - como PROPIETARIO (POSTGRES_USER, superusuario) por el socket local: fixtures, controles y
#     consultas de catalogo;
#   - como cada ROL por TCP al host "postgres" (pg_hba: scram-sha-256, NO trust): la contrasena de
#     infra/.env llega a psql por stdin (PGPASSWORD dentro del contenedor), nunca por argv ni en la
#     salida.
# Uso: bash infra/db/tests/roles_test.sh [--selfcheck]   (o: make -C infra test-roles [ROLES_TEST_SELFCHECK=1])
# Cada comprobacion imprime "OK <nombre>" o "FAIL <nombre>"; sale con 1 si hay algun FAIL.
#
# Comprobaciones negativas (expect_denied): la sentencia, como el rol, debe fallar con el SQLSTATE
# EXACTO (42501) Y el mensaje esperado; y la MISMA sentencia como propietario debe funcionar (control:
# la sentencia es valida y lo unico que cambia es el privilegio; un typo no pasa por denegacion).
# Todo va dentro de begin ... rollback: nada de lo que prueba queda en la base. Las de conexion
# (FATAL antes de existir la sesion) no traen SQLSTATE en psql: se comprueba el mensaje exacto de
# PostgreSQL para 42501 ("permission denied for database" + "User does not have CONNECT privilege").
# --selfcheck: para cada negativa exige ademas que el comprobador RECHACE un SQLSTATE falso y un
# mensaje falso (el comprobador no da por buena cualquier salida).
export MSYS_NO_PATHCONV=1
SELFCHECK=""
for a in "$@"; do
  case "$a" in
    --selfcheck) SELFCHECK=1 ;;
    *) echo "uso: roles_test.sh [--selfcheck]" >&2; exit 2 ;;
  esac
done
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/../.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
MK="$(pwd)"
if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi

DB="cdda_test"     # base de pruebas (Ruling 4)
GW="cdda_gateway"
EN="cdda_engine"
SFX="$(printf '%x%04x' "$$" "$RANDOM")"
FAILS=0
ok()   { echo "OK $1"; }
fail() { echo "FAIL $1"; FAILS=$((FAILS+1)); }

# --- contrasenas de infra/.env (en variables de shell NO exportadas; nunca se imprimen) ---------
env_get() {  # <VAR>: valor en infra/.env (ultima aparicion), sin \r
  local line v=""
  [ -f .env ] || { printf ''; return; }
  while IFS= read -r line || [ -n "$line" ]; do
    line="${line%$'\r'}"
    case "$line" in "$1="*) v="${line#*=}" ;; esac
  done < .env
  printf '%s' "$v"
}
load_passwords() { GW_PW="$(env_get GATEWAY_DB_PASSWORD)"; EN_PW="$(env_get ENGINE_DB_PASSWORD)"; }
pw_of() { case "$1" in "$GW") printf '%s' "$GW_PW" ;; "$EN") printf '%s' "$EN_PW" ;; *) printf '%s' "${2-}" ;; esac; }

# --- psql como propietario (socket local) -----------------------------------------------------
osql() {  # osql <base> "<sql>": codigo de psql; stderr (VERBOSITY=verbose) en $ERR
  ERR="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -v VERBOSITY=verbose -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>&1 >/dev/null)"
}
oval() {  # oval <base> "<consulta>": valor escalar
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>/dev/null | tr -d '\r'
}
# --- psql como rol (TCP, scram; contrasena por stdin) -----------------------------------------
# $1 rol, $2 base, $3 sql, $4 contrasena alternativa (solo para el control de contrasena erronea)
rsql() {
  local pw; pw="$(pw_of "$1")"; [ -n "${4-}" ] && pw="$4"
  ERR="$(printf '%s\n' "$pw" | "${COMPOSE[@]}" exec -T postgres sh -c 'IFS= read -r PGPASSWORD; export PGPASSWORD; PGCONNECT_TIMEOUT=5 psql -X -q -v ON_ERROR_STOP=1 -v VERBOSITY=verbose -h postgres -U "$1" -d "$2" -c "$3"' _ "$1" "$2" "$3" 2>&1 >/dev/null)"
}
rval() {  # rval <rol> <base> "<consulta>"
  local pw; pw="$(pw_of "$1")"
  printf '%s\n' "$pw" | "${COMPOSE[@]}" exec -T postgres sh -c 'IFS= read -r PGPASSWORD; export PGPASSWORD; PGCONNECT_TIMEOUT=5 psql -X -q -v ON_ERROR_STOP=1 -tA -h postgres -U "$1" -d "$2" -c "$3"' _ "$1" "$2" "$3" 2>/dev/null | tr -d '\r'
}
short_err() { printf '%s' "$ERR" | head -2 | tr '\r\n' '  '; }

# denied_as <rol> <sqlstate> <mensaje> <sql>: 0 solo si falla con ESE SQLSTATE y ESE mensaje
denied_as() {
  if rsql "$1" "$DB" "begin; $4; rollback;"; then ERR="la sentencia NO fallo como $1"; return 1; fi
  case "$ERR" in *"ERROR:  $2: "*"$3"*) return 0 ;; esac
  return 1
}
# expect_denied <nombre> <rol> <sqlstate> <mensaje> <sql>
expect_denied() {
  local n="$1" r="$2" st="$3" msg="$4" q="$5"
  if denied_as "$r" "$st" "$msg" "$q"; then
    if osql "$DB" "begin; $q; rollback;"; then ok "$n"
    else fail "$n (control: la sentencia falla TAMBIEN como propietario, no prueba el privilegio): $(short_err)"; fi
  else
    fail "$n (esperado $st '$msg' como $r): $(short_err)"
  fi
  if [ -n "$SELFCHECK" ]; then
    if denied_as "$r" 99999 "$msg" "$q"; then fail "selfcheck_${n}_sqlstate_falso"; else ok "selfcheck_${n}_sqlstate_falso"; fi
    if denied_as "$r" "$st" "zz mensaje falso" "$q"; then fail "selfcheck_${n}_mensaje_falso"; else ok "selfcheck_${n}_mensaje_falso"; fi
  fi
}
# expect_ok_as <nombre> <rol> <sql>: la sentencia funciona como el rol (dentro de begin/rollback)
expect_ok_as() {
  if rsql "$2" "$DB" "begin; $3; rollback;"; then ok "$1"; else fail "$1 (como $2): $(short_err)"; fi
}
# expect_rval <nombre> <rol> <base> <consulta> <esperado>: valor devuelto como el rol
expect_rval() {
  local got; got="$(rval "$2" "$3" "$4" | tr -d '\n')"
  if [ "$got" = "$5" ]; then ok "$1"; else fail "$1 (como $2 en $3: esperado '$5', obtenido '$got')"; fi
}
# expect_oval <nombre> <base> <consulta> <esperado>: valor de catalogo como propietario
expect_oval() {
  local got; got="$(oval "$2" "$3" | tr -d '\n')"
  if [ "$got" = "$4" ]; then ok "$1"; else fail "$1 (en $2: esperado '$4', obtenido '$got')"; fi
}
# connect_denied_as <rol> <base> <base del mensaje>: 0 solo si la conexion se rechaza por falta de
# CONNECT (42501) con el mensaje exacto que nombra <base del mensaje>
connect_denied_as() {
  if rsql "$1" "$2" "select 1"; then ERR="$1 pudo conectar a $2"; return 1; fi
  case "$ERR" in
    *"FATAL:  permission denied for database \"$3\""*"User does not have CONNECT privilege"*) return 0 ;;
  esac
  return 1
}
# expect_connect_denied <nombre> <rol> <base>
# --selfcheck: el comprobador debe rechazar un mensaje con otra base y una base a la que el rol SI
# conecta (no da por buena cualquier salida).
expect_connect_denied() {
  if connect_denied_as "$2" "$3" "$3"; then ok "$1"
  else fail "$1 (se esperaba 'permission denied for database \"$3\"' / CONNECT): $(short_err)"; fi
  if [ -n "$SELFCHECK" ]; then
    if connect_denied_as "$2" "$3" "zz_base_falsa"; then fail "selfcheck_${1}_mensaje_falso"; else ok "selfcheck_${1}_mensaje_falso"; fi
    if connect_denied_as "$2" "$DB" "$DB"; then fail "selfcheck_${1}_base_permitida"; else ok "selfcheck_${1}_base_permitida"; fi
  fi
}

# --- preflight ----------------------------------------------------------------------------------
load_passwords
if ! [[ "$GW_PW" =~ ^[A-Za-z0-9]{32,}$ ]] || ! [[ "$EN_PW" =~ ^[A-Za-z0-9]{32,}$ ]]; then
  echo "FAIL preflight_passwords: GATEWAY_DB_PASSWORD y ENGINE_DB_PASSWORD deben existir en infra/.env (alfanumericas, >= 32; las genera make roles)."
  echo "RESULTADO: 1 comprobaciones FAIL"; exit 1
fi
ok "passwords_in_env_alphanumeric_32"
if [ "$(oval "$DB" "select current_database()")" != "$DB" ] || [ "$(oval "$DB" "select (to_regclass('public.characters') is not null)::text")" != "true" ]; then
  echo "FAIL preflight_test_db: no existe la base $DB migrada (make -C infra migrate-test). No se ha tocado nada."
  echo "RESULTADO: 1 comprobaciones FAIL"; exit 1
fi

# --- 1. make roles: idempotente y sin contrasenas en la salida ----------------------------------
# Instantanea de TODO lo que make roles controla: atributos de los roles, verificador de contrasena
# (md5 del verificador SCRAM: solo se compara, nunca se imprime), ACL de bases, del esquema public,
# de tablas/secuencias y de columnas (lo que muestran \du y \dp), en cdda_test y en la base de
# desarrollo.
SNAP_SQL="select string_agg(x, E'\n' order by x) from (
  select 'role '||rolname||' '||rolsuper||rolinherit||rolcreaterole||rolcreatedb||rolcanlogin||rolreplication||rolbypassrls||' '||rolconnlimit||' '||coalesce(rolvaliduntil::text,'-')||' '||coalesce(rolconfig::text,'-') from pg_roles where rolname in ('$GW','$EN')
  union all select 'pw '||rolname||' '||md5(coalesce(rolpassword,'')) from pg_authid where rolname in ('$GW','$EN')
  union all select 'member '||r.rolname||' '||g.rolname from pg_auth_members m join pg_roles r on r.oid=m.member join pg_roles g on g.oid=m.roleid where r.rolname in ('$GW','$EN')
  union all select 'db '||datname||' '||coalesce(datacl::text,'-') from pg_database
  union all select 'nsp '||nspname||' '||coalesce(nspacl::text,'-') from pg_namespace where nspname='public'
  union all select 'rel '||c.relname||' '||coalesce(c.relacl::text,'-') from pg_class c join pg_namespace n on n.oid=c.relnamespace where n.nspname='public' and c.relkind in ('r','S','v')
  union all select 'col '||c.relname||'.'||a.attname||' '||a.attacl::text from pg_attribute a join pg_class c on c.oid=a.attrelid join pg_namespace n on n.oid=c.relnamespace where n.nspname='public' and a.attacl is not null
) s(x)"
DEVDB="$("${COMPOSE[@]}" exec -T postgres sh -c 'printf %s "$POSTGRES_DB"' 2>/dev/null | tr -d '\r\n')"
[[ "$DEVDB" =~ ^[a-z][a-z0-9_]{0,62}$ ]] || DEVDB=""
snap() { printf '%s\n--\n%s' "$(oval "$DB" "$SNAP_SQL")" "$( [ -n "$DEVDB" ] && oval "$DEVDB" "$SNAP_SQL")"; }
envsum() { md5sum .env 2>/dev/null | cut -d' ' -f1; }
# no_secret_in <nombre> <texto>: ninguna de las dos contrasenas aparece en el texto
no_secret_in() {
  if [[ "$2" == *"$GW_PW"* ]] || [[ "$2" == *"$EN_PW"* ]]; then fail "$1 (una contrasena aparece en la salida)"; else ok "$1"; fi
}
if ! command -v make >/dev/null 2>&1; then
  fail "make_roles_idempotent (make no esta en el PATH; en MSYS2: export PATH=\$PATH:/c/msys64/usr/bin)"
else
  out1="$(make -C "$MK" roles 2>&1)"; rc1=$?
  if [ "$rc1" -eq 0 ]; then ok "make_roles_first_run"; else fail "make_roles_first_run (rc=$rc1): $(printf '%s' "$out1" | tail -3 | tr '\r\n' '  ')"; fi
  load_passwords   # por si la primera ejecucion las genero
  no_secret_in make_roles_output_has_no_password_1 "$out1"
  S1="$(snap)"; E1="$(envsum)"
  out2="$(make -C "$MK" roles 2>&1)"; rc2=$?
  if [ "$rc2" -eq 0 ]; then ok "make_roles_second_run"; else fail "make_roles_second_run (rc=$rc2): $(printf '%s' "$out2" | tail -3 | tr '\r\n' '  ')"; fi
  no_secret_in make_roles_output_has_no_password_2 "$out2"
  S2="$(snap)"; E2="$(envsum)"
  case "$S1" in *"role $GW "*"role $EN "*|*"role $EN "*"role $GW "*) ok "snapshot_has_both_roles" ;; *) fail "snapshot_has_both_roles (instantanea vacia o sin roles)" ;; esac
  if [ -n "$S1" ] && [ "$S1" = "$S2" ]; then ok "make_roles_idempotent_catalog ($(printf '%s\n' "$S1" | wc -l | tr -d ' ') lineas: roles, verificador, ACL de bases/esquema/tablas/columnas)"
  else
    fail "make_roles_idempotent_catalog: $(diff <(printf '%s\n' "$S1" | grep -v '^pw ') <(printf '%s\n' "$S2" | grep -v '^pw ') | head -6 | tr '\r\n' '  ') $( [ "$(printf '%s\n' "$S1" | grep '^pw ')" != "$(printf '%s\n' "$S2" | grep '^pw ')" ] && echo '(cambio el verificador de contrasena)')"
  fi
  if [ -n "$E1" ] && [ "$E1" = "$E2" ]; then ok "make_roles_keeps_env_passwords"; else fail "make_roles_keeps_env_passwords (infra/.env cambio en la segunda ejecucion)"; fi
fi

# --- fixtures (propietario, se borran al salir) ---------------------------------------------------
P="rt_${SFX}_"; PW="rt-${SFX}-"
CLEANED=0
cleanup() {
  CLEANED=1
  local left
  if ! osql "$DB" "delete from characters where starts_with(name, '$P'); delete from sessions where account_id in (select id from accounts where starts_with(username, '$P')); delete from audit_log where starts_with(actor, '$P'); delete from accounts where starts_with(username, '$P'); delete from worlds where starts_with(slug, '$PW');"; then
    fail "cleanup_rows: $(short_err)"; return 1
  fi
  left="$(oval "$DB" "select (select count(*) from characters where starts_with(name, '$P')) + (select count(*) from accounts where starts_with(username, '$P')) + (select count(*) from worlds where starts_with(slug, '$PW')) + (select count(*) from audit_log where starts_with(actor, '$P'))")"
  if [ "$left" = "0" ]; then ok "cleanup_rows"; else fail "cleanup_rows_left ('$left')"; return 1; fi
}
on_exit() { local rc=$?; trap - EXIT; if [ "$CLEANED" != "1" ]; then cleanup || rc=1; fi; exit "$rc"; }
trap on_exit EXIT
trap 'exit 130' INT TERM

if ! osql "$DB" "insert into accounts(username,password_hash) values ('${P}a','x'),('${P}b','x');
  insert into worlds(slug,name,engine_address) values ('${PW}w','w','h:1'),('${PW}w2','w2','h:2');
  insert into world_clock(world_id) select id from worlds where slug='${PW}w';
  insert into characters(account_id,world_id,name) select a.id, w.id, '${P}c' from accounts a, worlds w where a.username='${P}a' and w.slug='${PW}w';
  insert into sessions(account_id,token_hash,expires_at) select id, sha256(convert_to('${SFX}00','UTF8')), now()+interval '1 day' from accounts where username='${P}a';"; then
  echo "FAIL fixtures: $(short_err)"; exit 1
fi
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'
ACC="$(oval "$DB" "select id from accounts where username='${P}a'")"     # con personaje y sesion
ACC2="$(oval "$DB" "select id from accounts where username='${P}b'")"    # sin personajes
W="$(oval "$DB" "select id from worlds where slug='${PW}w'")"            # con reloj y personaje
W2="$(oval "$DB" "select id from worlds where slug='${PW}w2'")"          # sin reloj ni personajes
CH="$(oval "$DB" "select id from characters where name='${P}c'")"
for v in "$ACC" "$ACC2" "$W" "$W2" "$CH"; do
  [[ "$v" =~ $UUID_RE ]] || { echo "FAIL fixtures_ids (id no valido: '$v')"; exit 1; }
done
ok "fixtures"

# --- 2. atributos de los roles --------------------------------------------------------------------
ATTR="select rolsuper||','||rolcreatedb||','||rolcreaterole||','||rolreplication||','||rolbypassrls||','||rolcanlogin from pg_roles where rolname="
expect_oval gw_role_attributes "$DB" "$ATTR'$GW'" "false,false,false,false,false,true"
expect_oval en_role_attributes "$DB" "$ATTR'$EN'" "false,false,false,false,false,true"
expect_oval roles_member_of_nothing "$DB" "select count(*) from pg_auth_members m join pg_roles r on r.oid=m.member where r.rolname in ('$GW','$EN')" 0
expect_oval roles_without_rolconfig "$DB" "select count(*) from pg_roles where rolname in ('$GW','$EN') and rolconfig is not null" 0
# la sesion del rol es de verdad ese rol y no es superusuario (positivo de conexion a cdda_test)
expect_rval gw_session_is_role "$GW" "$DB" "select current_user||','||current_database()||','||(select rolsuper from pg_roles where rolname=current_user)" "$GW,$DB,false"
expect_rval en_session_is_role "$EN" "$DB" "select current_user||','||current_database()||','||(select rolsuper from pg_roles where rolname=current_user)" "$EN,$DB,false"
# control: el camino TCP exige la contrasena (scram); con una erronea no entra
if rsql "$GW" "$DB" "select 1" "contrasenaErronea0000000000000000"; then fail "gw_wrong_password_rejected (entro con una contrasena erronea: trust?)"
else case "$ERR" in *"password authentication failed for user \"$GW\""*) ok "gw_wrong_password_rejected" ;; *) fail "gw_wrong_password_rejected: $(short_err)" ;; esac; fi

# --- 3. conexion: solo a cdda y cdda_test ---------------------------------------------------------
if [ -n "$DEVDB" ]; then
  expect_rval gw_connect_dev_db "$GW" "$DEVDB" "select current_database()" "$DEVDB"
  expect_rval en_connect_dev_db "$EN" "$DEVDB" "select current_database()" "$DEVDB"
else fail "dev_db_name (no se pudo leer POSTGRES_DB del contenedor)"; fi
expect_connect_denied gw_connect_postgres_db_denied "$GW" postgres
expect_connect_denied en_connect_postgres_db_denied "$EN" postgres
# template1 (Task 8a): PUBLIC ya no tiene CONNECT; los roles no conectan (createdb y el superusuario
# no lo necesitan)
expect_connect_denied gw_connect_template1_denied "$GW" template1
expect_connect_denied en_connect_template1_denied "$EN" template1
# PUBLIC sin CONNECT ni TEMP en cdda, cdda_test, postgres y template1 (datacl nulo = por defecto PUBLIC=Tc)
expect_oval public_no_connect_no_temp "$DB" "select count(*) from pg_database d cross join lateral aclexplode(coalesce(d.datacl, acldefault('d', d.datdba))) a where d.datname in ('$DB','${DEVDB:-cdda}','postgres','template1') and a.grantee = 0" 0
expect_oval roles_connect_privilege "$DB" "select string_agg(r||':'||d||'='||has_database_privilege(r, d, 'CONNECT')||'/'||has_database_privilege(r, d, 'TEMP')||'/'||has_database_privilege(r, d, 'CREATE'), ' ' order by r collate \"C\", d collate \"C\") from (values ('$GW'),('$EN')) a(r), (values ('$DB'),('${DEVDB:-cdda}'),('postgres'),('template1')) b(d)" \
  "$EN:${DEVDB:-cdda}=true/false/false $EN:$DB=true/false/false $EN:postgres=false/false/false $EN:template1=false/false/false $GW:${DEVDB:-cdda}=true/false/false $GW:$DB=true/false/false $GW:postgres=false/false/false $GW:template1=false/false/false"
# las unicas bases (salvo template0, que no admite conexiones) a las que conectan los roles: cdda y
# cdda_test. Se excluyen las efimeras de las pruebas (cdda_scratch_* de schema_test.sh y
# cdda_restore_check_* de backup.sh: PUBLIC=Tc por defecto de PostgreSQL, sin permisos de tabla;
# limitacion documentada) para que una ejecucion concurrente o matada no haga fallar esta.
expect_oval roles_connectable_dbs "$DB" "select string_agg(r||':'||datname, ' ' order by r collate \"C\", datname collate \"C\") from (values ('$GW'),('$EN')) a(r), pg_database where datallowconn and has_database_privilege(r, datname, 'CONNECT') and not starts_with(datname, 'cdda_scratch_') and not starts_with(datname, 'cdda_restore_check_')" \
  "$EN:${DEVDB:-cdda} $EN:$DB $GW:${DEVDB:-cdda} $GW:$DB"
expect_oval public_schema_acl "$DB" "select string_agg(case when a.grantee = 0 then 'PUBLIC' else a.grantee::regrole::text end||':'||a.privilege_type, ' ' order by a.grantee::regrole::text collate \"C\") from pg_namespace n cross join lateral aclexplode(n.nspacl) a where n.nspname='public' and a.grantee <> n.nspowner" \
  "$EN:USAGE $GW:USAGE"

# --- 4. matriz exacta de privilegios (tabla y columna) en cdda_test y en la base de desarrollo ----
MATRIX_SQL="select string_agg(x, ' ' order by x) from (
  select r||':'||c.relname||':'||a.privilege_type x from pg_class c join pg_namespace n on n.oid=c.relnamespace cross join lateral aclexplode(c.relacl) a cross join lateral (select a.grantee::regrole::text r) g where n.nspname='public' and r in ('$GW','$EN')
  union all select r||':'||c.relname||'('||t.attname||'):'||a.privilege_type from pg_attribute t join pg_class c on c.oid=t.attrelid join pg_namespace n on n.oid=c.relnamespace cross join lateral aclexplode(t.attacl) a cross join lateral (select a.grantee::regrole::text r) g where n.nspname='public' and r in ('$GW','$EN')
) s"
# Task 8a: INSERT/UPDATE del motor en characters y UPDATE en world_clock POR COLUMNAS (sin id,
# account_id, world_id, name ni created_at en el UPDATE); INSERT del gateway en accounts solo en
# (username, password_hash).
EN_CH_INS="account_id world_id name data pos_x pos_y pos_z saved_at savegame_version"
EN_CH_UPD="data pos_x pos_y pos_z status died_at death_cause version saved_at savegame_version"
EN_WC_UPD="current_turn updated_at"
GW_AC_INS="username password_hash"
WANT_MATRIX="$( {
  printf '%s\n' \
  "$EN:accounts(banned):SELECT" "$EN:accounts(id):SELECT" "$EN:audit_log:INSERT" "$EN:audit_log_id_seq:SELECT" "$EN:audit_log_id_seq:USAGE" \
  "$EN:characters:SELECT" "$EN:world_clock:SELECT" "$EN:worlds:SELECT" \
  "$GW:accounts(last_login):UPDATE" "$GW:accounts:SELECT" "$GW:audit_log:INSERT" "$GW:audit_log_id_seq:SELECT" "$GW:audit_log_id_seq:USAGE" \
  "$GW:characters:SELECT" "$GW:sessions(revoked):UPDATE" "$GW:sessions:DELETE" "$GW:sessions:INSERT" "$GW:sessions:SELECT" "$GW:world_clock:SELECT" "$GW:worlds:SELECT"
  for c in $EN_CH_INS; do printf '%s\n' "$EN:characters($c):INSERT"; done
  for c in $EN_CH_UPD; do printf '%s\n' "$EN:characters($c):UPDATE"; done
  for c in $EN_WC_UPD; do printf '%s\n' "$EN:world_clock($c):UPDATE"; done
  for c in $GW_AC_INS; do printf '%s\n' "$GW:accounts($c):INSERT"; done
} | LC_ALL=C sort | tr '\n' ' ' | sed 's/ $//')"
# el orden de string_agg es el de la intercalacion de la base: se reordena en bytes aqui
matrix_of() { oval "$1" "$MATRIX_SQL" | tr ' ' '\n' | LC_ALL=C sort | tr '\n' ' ' | sed 's/ $//'; }
got="$(matrix_of "$DB")"
if [ "$got" = "$WANT_MATRIX" ]; then ok "privilege_matrix_exact_test_db"; else fail "privilege_matrix_exact_test_db: sobran [$(comm -13 <(printf '%s\n' $WANT_MATRIX) <(printf '%s\n' $got) | tr '\n' ' ')] faltan [$(comm -23 <(printf '%s\n' $WANT_MATRIX) <(printf '%s\n' $got) | tr '\n' ' ')]"; fi
if [ -n "$DEVDB" ]; then
  got="$(matrix_of "$DEVDB")"
  if [ "$got" = "$WANT_MATRIX" ]; then ok "privilege_matrix_exact_dev_db"; else fail "privilege_matrix_exact_dev_db: sobran [$(comm -13 <(printf '%s\n' $WANT_MATRIX) <(printf '%s\n' $got) | tr '\n' ' ')] faltan [$(comm -23 <(printf '%s\n' $WANT_MATRIX) <(printf '%s\n' $got) | tr '\n' ' ')]"; fi
fi
# privilegio EFECTIVO por columna (has_column_privilege: suma tabla + columna; detecta tambien un
# privilegio de tabla que cubra todas las columnas): exactamente las columnas listadas
sorted_words() { printf '%s\n' $1 | LC_ALL=C sort | tr '\n' ' ' | sed 's/ $//'; }
COLS_SQL() {  # <rol> <tabla> <privilegio>: columnas con ese privilegio efectivo, ordenadas en bytes
  printf "select coalesce(string_agg(attname, ' ' order by attname collate \"C\"), '-') from pg_attribute where attrelid = 'public.%s'::regclass and attnum > 0 and not attisdropped and has_column_privilege('%s', attrelid, attnum, '%s')" "$2" "$1" "$3"
}
for d in "$DB" ${DEVDB:+"$DEVDB"}; do
  sfx="test_db"; [ "$d" = "$DB" ] || sfx="dev_db"
  expect_oval "en_characters_update_columns_$sfx"  "$d" "$(COLS_SQL "$EN" characters UPDATE)"  "$(sorted_words "$EN_CH_UPD")"
  expect_oval "en_characters_insert_columns_$sfx"  "$d" "$(COLS_SQL "$EN" characters INSERT)"  "$(sorted_words "$EN_CH_INS")"
  expect_oval "en_world_clock_update_columns_$sfx" "$d" "$(COLS_SQL "$EN" world_clock UPDATE)" "$(sorted_words "$EN_WC_UPD")"
  expect_oval "gw_accounts_insert_columns_$sfx"    "$d" "$(COLS_SQL "$GW" accounts INSERT)"    "$(sorted_words "$GW_AC_INS")"
  expect_oval "gw_characters_update_columns_$sfx"  "$d" "$(COLS_SQL "$GW" characters UPDATE)"  "-"
  # y a nivel de tabla ya no hay INSERT/UPDATE (solo de columna)
  expect_oval "table_level_insert_update_gone_$sfx" "$d" "select has_table_privilege('$EN','public.characters','UPDATE')||','||has_table_privilege('$EN','public.characters','INSERT')||','||has_table_privilege('$EN','public.world_clock','UPDATE')||','||has_table_privilege('$GW','public.accounts','INSERT')" "false,false,false,false"
done

# --- 5. cdda_gateway: lo que SI puede (positivos reales, con begin/rollback) ----------------------
expect_rval gw_insert_accounts "$GW" "$DB" "begin; with i as (insert into accounts(username,password_hash) values ('${P}g','x') returning id) select count(*) from i; rollback;" 1
# con solo (username, password_hash) el resto toma los valores por defecto (sin admin ni baneo)
expect_rval gw_insert_accounts_defaults "$GW" "$DB" "begin; with i as (insert into accounts(username,password_hash) values ('${P}gd','x') returning role, banned, email is null as e) select role||','||banned||','||e from i; rollback;" "player,false,true"
expect_rval gw_insert_sessions "$GW" "$DB" "begin; with a as (insert into accounts(username,password_hash) values ('${P}gs','x') returning id), s as (insert into sessions(account_id,token_hash,expires_at,ip,user_agent) select id, sha256(convert_to('${SFX}01','UTF8')), now()+interval '1 day', '10.0.0.1', 'rt' from a returning id) select count(*) from s; rollback;" 1
# INSERT real en audit_log: el default nextval(audit_log_id_seq) exige USAGE en la secuencia (Ruling 8)
expect_rval gw_insert_audit_log_uses_sequence "$GW" "$DB" "begin; with i as (insert into audit_log(actor,event_type,payload) values ('${P}gw','rt','{}') returning 1) select count(*) from i; rollback;" 1
expect_rval gw_update_accounts_last_login "$GW" "$DB" "begin; with u as (update accounts set last_login = now() where id = '$ACC' returning 1) select count(*) from u; rollback;" 1
expect_rval gw_select_account_password_hash "$GW" "$DB" "select count(*) from accounts where id = '$ACC' and password_hash = 'x' and not banned" 1
expect_rval gw_select_sessions "$GW" "$DB" "select count(*) from sessions s join accounts a on a.id = s.account_id where s.account_id = '$ACC' and not s.revoked" 1
expect_rval gw_update_sessions_revoked "$GW" "$DB" "begin; with u as (update sessions set revoked = true where account_id = '$ACC' and not revoked returning 1) select count(*) from u; rollback;" 1
expect_rval gw_delete_sessions "$GW" "$DB" "begin; with d as (delete from sessions where account_id = '$ACC' returning 1) select count(*) from d; rollback;" 1
expect_rval gw_select_worlds "$GW" "$DB" "select count(*) from worlds where id = '$W'" 1
expect_rval gw_select_world_clock "$GW" "$DB" "select count(*) from world_clock where world_id = '$W'" 1
expect_rval gw_select_characters "$GW" "$DB" "select count(*) from characters where id = '$CH' and status = 'alive'" 1

# --- 6. cdda_gateway: lo que NO puede (42501, con control como propietario) -----------------------
D=42501
expect_denied gw_insert_characters_denied  "$GW" $D "permission denied for table characters" "insert into characters(account_id,world_id,name,status) values ('$ACC','$W','${P}x','dead')"
expect_denied gw_update_characters_denied  "$GW" $D "permission denied for table characters" "update characters set name = name where id = '$CH'"
expect_denied gw_delete_characters_denied  "$GW" $D "permission denied for table characters" "delete from characters where id = '$CH'"
expect_denied gw_insert_worlds_denied      "$GW" $D "permission denied for table worlds" "insert into worlds(slug,name,engine_address) values ('${PW}x','x','h:1')"
expect_denied gw_update_worlds_denied      "$GW" $D "permission denied for table worlds" "update worlds set name = name where id = '$W'"
expect_denied gw_delete_worlds_denied      "$GW" $D "permission denied for table worlds" "delete from worlds where id = '$W2'"
expect_denied gw_insert_world_clock_denied "$GW" $D "permission denied for table world_clock" "insert into world_clock(world_id) values ('$W2')"
expect_denied gw_update_world_clock_denied "$GW" $D "permission denied for table world_clock" "update world_clock set current_turn = current_turn + 1 where world_id = '$W'"
expect_denied gw_delete_world_clock_denied "$GW" $D "permission denied for table world_clock" "delete from world_clock where world_id = '$W'"
expect_denied gw_delete_accounts_denied    "$GW" $D "permission denied for table accounts" "delete from accounts where id = '$ACC2'"
expect_denied gw_update_accounts_banned_denied "$GW" $D "permission denied for table accounts" "update accounts set banned = true where id = '$ACC2'"
expect_denied gw_update_accounts_password_hash_denied "$GW" $D "permission denied for table accounts" "update accounts set password_hash = 'y' where id = '$ACC2'"
expect_denied gw_update_sessions_expires_denied "$GW" $D "permission denied for table sessions" "update sessions set expires_at = now() where account_id = '$ACC'"
expect_denied gw_truncate_sessions_denied  "$GW" $D "permission denied for table sessions" "truncate sessions"
expect_denied gw_select_audit_log_denied   "$GW" $D "permission denied for table audit_log" "select count(*) from audit_log"
expect_denied gw_update_audit_log_denied   "$GW" $D "permission denied for table audit_log" "update audit_log set actor = actor where id = -1"
expect_denied gw_delete_audit_log_denied   "$GW" $D "permission denied for table audit_log" "delete from audit_log where id = -1"
expect_denied gw_create_table_denied       "$GW" $D "permission denied for schema public" "create table public.${P}t (i int)"
expect_denied gw_create_temp_table_denied  "$GW" $D "permission denied to create temporary tables in database \"$DB\"" "create temp table ${P}tt (i int)"
expect_denied gw_create_schema_denied      "$GW" $D "permission denied for database $DB" "create schema ${P}s"
expect_denied gw_drop_table_denied         "$GW" $D "must be owner of table audit_log" "drop table audit_log"
expect_denied gw_alter_table_denied        "$GW" $D "must be owner of table accounts" "alter table accounts add column ${P}z int"
# Task 8a: INSERT en accounts solo en (username, password_hash): fijar role, banned, id, email o
# created_at al registrar se niega (control: el propietario si puede)
expect_denied gw_insert_accounts_role_denied       "$GW" $D "permission denied for table accounts" "insert into accounts(username,password_hash,role) values ('${P}r','x','admin')"
expect_denied gw_insert_accounts_banned_denied     "$GW" $D "permission denied for table accounts" "insert into accounts(username,password_hash,banned) values ('${P}bn','x',false)"
expect_denied gw_insert_accounts_id_denied         "$GW" $D "permission denied for table accounts" "insert into accounts(id,username,password_hash) values (gen_random_uuid(),'${P}id','x')"
expect_denied gw_insert_accounts_email_denied      "$GW" $D "permission denied for table accounts" "insert into accounts(username,password_hash,email) values ('${P}em','x','a@b.c')"
expect_denied gw_insert_accounts_created_at_denied "$GW" $D "permission denied for table accounts" "insert into accounts(username,password_hash,created_at) values ('${P}ca','x',now())"

# --- 7. cdda_engine: lo que SI puede --------------------------------------------------------------
expect_rval en_select_accounts_id_banned "$EN" "$DB" "select id||','||banned from accounts where id = '$ACC'" "$ACC,false"
expect_rval en_select_worlds "$EN" "$DB" "select count(*) from worlds where id = '$W'" 1
# INSERT por columnas: TODAS las que puede fijar el motor al crear (Task 8b create_character); el
# resto (id, status, version, created_at, died_at, death_cause) toma su valor por defecto
expect_rval en_insert_characters "$EN" "$DB" "begin; with i as (insert into characters(account_id,world_id,name,data,pos_x,pos_y,pos_z,saved_at,savegame_version) values ('$ACC2','$W','${P}n','{\"k\":1}',1,2,0,now(),39) returning status, version, savegame_version) select status||','||version||','||savegame_version from i; rollback;" "alive,0,39"
# UPDATE por columnas: TODAS las del guardado/muerte en una sola sentencia sobre el fixture del
# propietario (version = 0 como en save_character)
expect_rval en_update_characters "$EN" "$DB" "begin; with u as (update characters set data = '{\"k\":2}', version = version + 1, saved_at = now(), savegame_version = 1, pos_x = 1, pos_y = 2, pos_z = -1, status = 'dead', died_at = now(), death_cause = 'rt' where id = '$CH' and version = 0 returning version, savegame_version) select version||','||savegame_version from u; rollback;" "1,1"
expect_rval en_select_characters "$EN" "$DB" "select count(*) from characters where id = '$CH' and account_id = '$ACC'" 1
expect_rval en_update_world_clock "$EN" "$DB" "begin; with u as (update world_clock set current_turn = current_turn + 1, updated_at = now() where world_id = '$W' returning 1) select count(*) from u; rollback;" 1
# FOR UPDATE exige UPDATE en al menos una columna: sigue funcionando con los permisos por columna
expect_rval en_select_for_update_characters  "$EN" "$DB" "begin; select count(*) from (select id from characters where id = '$CH' for update) s; rollback;" 1
expect_rval en_select_for_update_world_clock "$EN" "$DB" "begin; select count(*) from (select world_id from world_clock where world_id = '$W' for update) s; rollback;" 1
expect_rval en_insert_audit_log_uses_sequence "$EN" "$DB" "begin; with i as (insert into audit_log(world_id,actor,event_type,payload) values ('$W','${P}en','rt','{}') returning 1) select count(*) from i; rollback;" 1

# --- 8. cdda_engine: lo que NO puede --------------------------------------------------------------
expect_denied en_select_password_hash_denied "$EN" $D "permission denied for table accounts" "select password_hash from accounts where id = '$ACC'"
expect_denied en_select_star_accounts_denied "$EN" $D "permission denied for table accounts" "select * from accounts where id = '$ACC'"
expect_denied en_select_username_denied      "$EN" $D "permission denied for table accounts" "select username from accounts where id = '$ACC'"
expect_denied en_insert_accounts_denied      "$EN" $D "permission denied for table accounts" "insert into accounts(username,password_hash) values ('${P}e','x')"
expect_denied en_update_accounts_banned_denied "$EN" $D "permission denied for table accounts" "update accounts set banned = true where id = '$ACC2'"
expect_denied en_select_sessions_denied      "$EN" $D "permission denied for table sessions" "select count(*) from sessions"
expect_denied en_insert_sessions_denied      "$EN" $D "permission denied for table sessions" "insert into sessions(account_id,token_hash,expires_at) values ('$ACC2', sha256(convert_to('${SFX}02','UTF8')), now())"
expect_denied en_update_sessions_denied      "$EN" $D "permission denied for table sessions" "update sessions set revoked = true where account_id = '$ACC'"
expect_denied en_insert_worlds_denied        "$EN" $D "permission denied for table worlds" "insert into worlds(slug,name,engine_address) values ('${PW}e','x','h:1')"
expect_denied en_update_worlds_denied        "$EN" $D "permission denied for table worlds" "update worlds set name = name where id = '$W'"
expect_denied en_insert_world_clock_denied   "$EN" $D "permission denied for table world_clock" "insert into world_clock(world_id) values ('$W2')"
expect_denied en_select_audit_log_denied     "$EN" $D "permission denied for table audit_log" "select count(*) from audit_log"
expect_denied en_update_audit_log_denied     "$EN" $D "permission denied for table audit_log" "update audit_log set actor = actor where id = -1"
# DELETE en NINGUNA tabla
expect_denied en_delete_accounts_denied      "$EN" $D "permission denied for table accounts" "delete from accounts where id = '$ACC2'"
expect_denied en_delete_sessions_denied      "$EN" $D "permission denied for table sessions" "delete from sessions where account_id = '$ACC'"
expect_denied en_delete_worlds_denied        "$EN" $D "permission denied for table worlds" "delete from worlds where id = '$W2'"
expect_denied en_delete_world_clock_denied   "$EN" $D "permission denied for table world_clock" "delete from world_clock where world_id = '$W'"
expect_denied en_delete_characters_denied    "$EN" $D "permission denied for table characters" "delete from characters where id = '$CH'"
expect_denied en_delete_audit_log_denied     "$EN" $D "permission denied for table audit_log" "delete from audit_log where id = -1"
expect_denied en_truncate_characters_denied  "$EN" $D "permission denied for table characters" "truncate characters"
expect_denied en_create_table_denied         "$EN" $D "permission denied for schema public" "create table public.${P}t (i int)"
expect_denied en_create_temp_table_denied    "$EN" $D "permission denied to create temporary tables in database \"$DB\"" "create temp table ${P}tt (i int)"
expect_denied en_drop_table_denied           "$EN" $D "must be owner of table characters" "drop table characters"
expect_denied en_alter_table_denied          "$EN" $D "must be owner of table characters" "alter table characters add column ${P}z int"
# Task 8a: UPDATE por columnas. Un motor con fallos no puede mover un personaje de cuenta ni de
# mundo, renombrarlo ni cambiar su id o su fecha de creacion (control: el propietario si puede, y
# en_update_characters demuestra que las columnas del guardado SI se pueden actualizar)
expect_denied en_update_characters_name_denied       "$EN" $D "permission denied for table characters" "update characters set name = 'x' where id = '$CH'"
expect_denied en_update_characters_account_id_denied "$EN" $D "permission denied for table characters" "update characters set account_id = '$ACC2' where id = '$CH'"
expect_denied en_update_characters_world_id_denied   "$EN" $D "permission denied for table characters" "update characters set world_id = '$W2' where id = '$CH'"
expect_denied en_update_characters_id_denied         "$EN" $D "permission denied for table characters" "update characters set id = gen_random_uuid() where id = '$CH'"
expect_denied en_update_characters_created_at_denied "$EN" $D "permission denied for table characters" "update characters set created_at = now() where id = '$CH'"
# mezclar una columna permitida con una prohibida tambien se niega (no hay actualizacion parcial)
expect_denied en_update_characters_mixed_denied      "$EN" $D "permission denied for table characters" "update characters set data = '{}', account_id = '$ACC2' where id = '$CH'"
# INSERT por columnas: no puede elegir el id, el estado, la version ni la fecha de creacion
expect_denied en_insert_characters_id_denied         "$EN" $D "permission denied for table characters" "insert into characters(id,account_id,world_id,name) values (gen_random_uuid(),'$ACC2','$W','${P}ci')"
expect_denied en_insert_characters_status_denied     "$EN" $D "permission denied for table characters" "insert into characters(account_id,world_id,name,status) values ('$ACC2','$W','${P}cs','dead')"
expect_denied en_insert_characters_version_denied    "$EN" $D "permission denied for table characters" "insert into characters(account_id,world_id,name,version) values ('$ACC2','$W','${P}cv',5)"
expect_denied en_insert_characters_created_at_denied "$EN" $D "permission denied for table characters" "insert into characters(account_id,world_id,name,created_at) values ('$ACC2','$W','${P}cc',now())"
# world_clock: solo (current_turn, updated_at); el reloj no se puede mover de mundo
expect_denied en_update_world_clock_world_id_denied  "$EN" $D "permission denied for table world_clock" "update world_clock set world_id = '$W2' where world_id = '$W'"

# --- limpieza --------------------------------------------------------------------------------------
cleanup || true
if [ "$FAILS" -ne 0 ]; then echo "RESULTADO: $FAILS comprobaciones FAIL"; exit 1; fi
echo "RESULTADO: todo OK"
