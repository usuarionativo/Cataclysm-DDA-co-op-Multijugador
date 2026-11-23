#!/usr/bin/env bash
# Prueba de las copias de seguridad (I3, Task 4): infra/db/backup.sh (backup, rotate, restore-test)
# y su relacion con la guarda de migrate-down. Requiere la pila arriba y cdda_test migrada
# (make -C infra test-backup hace antes migrate-test).
# Uso: bash infra/db/tests/backup_test.sh [--selfcheck]   (o: make -C infra test-backup [BACKUP_TEST_SELFCHECK=1])
# Cada comprobacion imprime "OK <nombre>" o "FAIL <nombre>"; sale con 1 si hay algun FAIL.
#
# Seguridad de la prueba:
#   - corre contra cdda_test (fixtures bt_<sfx>_ / bt-<sfx>- creadas y borradas por el propietario);
#     nunca toca la base de desarrollo;
#   - los volcados van SOLO a un directorio propio infra/.test-backups-<sfx>/ (git-ignorado, borrado
#     en el trap tambien con INT/TERM); NUNCA escribe en el infra/backups/ real (se comprueba al final
#     que su contenido no cambio): un volcado olvidado alli abriria la guarda de migrate-down 1 h;
#   - la guarda se prueba SOLO contra una base de usar y tirar cdda_scratch_<sfx> (nunca un
#     migrate-down real);
#   - las bases temporales cdda_restore_check_<hex> que crea restore-test deben desaparecer siempre:
#     se comprueba tras cada ejecucion (exito y fallo).
# Cada negativa exige el codigo de salida y el mensaje concretos, con un control positivo.
# --selfcheck: para cada negativa exige ademas que el comprobador RECHACE un mensaje falso y el codigo
# de salida invertido, y que los comprobadores de archivo (cabecera, nombre, restos) rechacen
# entradas malas.
export MSYS_NO_PATHCONV=1
SELFCHECK=""
for a in "$@"; do
  case "$a" in
    --selfcheck) SELFCHECK=1 ;;
    *) echo "uso: backup_test.sh [--selfcheck]" >&2; exit 2 ;;
  esac
done
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/../.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
INFRA="$(pwd)"
if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi

DB="cdda_test"
BK="$INFRA/db/backup.sh"
GUARD="$INFRA/db/guard_migrate_down.sh"
SFX="$(printf '%x%04x' "$$" "$RANDOM")"
TB=".test-backups-${SFX}"     # relativo a infra/ (lo que reciben backup.sh y la guarda)
TMPB=""                       # ruta absoluta una vez creado
SCR="cdda_scratch_${SFX}"
P="bt_${SFX}_"; PW="bt-${SFX}-"
NAME_RE='^cdda-[0-9]{8}T[0-9]{6}Z\.dump$'
FAILS=0
ok()   { echo "OK $1"; }
fail() { echo "FAIL $1"; FAILS=$((FAILS+1)); }

# --- psql como propietario ------------------------------------------------------------------------
osql() {  # osql <base> "<sql>": codigo de psql; stderr en $ERR
  ERR="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>&1 >/dev/null)"
}
oval() {  # oval <base> "<consulta>": valor escalar
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>/dev/null | tr -d '\r'
}
short_err() { printf '%s' "$ERR" | head -2 | tr '\r\n' '  '; }
dbs_with_prefix() {  # <prefijo>: bases cuyo nombre empieza por el prefijo (literal), separadas por espacio
  oval postgres "select coalesce(string_agg(datname, ' ' order by datname), '') from pg_database where starts_with(datname, '$1')" | tr -d '\n'
}
# --- secreto del propietario (solo para comprobar que no aparece en ninguna salida; nunca se imprime)
env_get() {
  local line v=""
  [ -f .env ] || { printf ''; return; }
  while IFS= read -r line || [ -n "$line" ]; do
    line="${line%$'\r'}"
    case "$line" in "$1="*) v="${line#*=}" ;; esac
  done < .env
  printf '%s' "$v"
}
PG_PW="$(env_get POSTGRES_PASSWORD)"
no_secret_in() {  # <nombre> <texto>
  if [ -n "$PG_PW" ] && [[ "$2" == *"$PG_PW"* ]]; then fail "$1 (la contrasena del propietario aparece en la salida)"; else ok "$1"; fi
}

# --- ejecutar y comprobar codigo + mensaje ---------------------------------------------------------
RDBS=""   # bases temporales que anuncio restore-test (para comprobar que no quedan y limpiar)
run() {   # run <cmd...>: deja la salida combinada en $OUT y el codigo en $RC
  OUT="$("$@" 2>&1)"; RC=$?
  local d
  for d in $(printf '%s\n' "$OUT" | grep -o 'cdda_restore_check_[0-9a-f]*' | sort -u); do
    case " $RDBS " in *" $d "*) ;; *) RDBS="$RDBS $d" ;; esac
  done
}
matches() {  # matches <0|nz> <patron>: 0 si $RC y $OUT cumplen
  if [ "$1" = 0 ]; then [ "$RC" -eq 0 ] || return 1; else [ "$RC" -ne 0 ] || return 1; fi
  case "$OUT" in *"$2"*) return 0 ;; esac
  return 1
}
short_out() { printf '%s' "$OUT" | grep -v '^INFO' | tail -3 | tr '\r\n' '  '; }
# check_last <nombre> <0|nz> <patron>: comprueba la ultima ejecucion (con selfcheck)
check_last() {
  local n="$1" w="$2" p="$3" inv
  if matches "$w" "$p"; then ok "$n"; else fail "$n (esperado rc $w y '$p'; rc=$RC): $(short_out)"; fi
  if [ -n "$SELFCHECK" ]; then
    if matches "$w" "zz mensaje falso"; then fail "selfcheck_${n}_mensaje_falso"; else ok "selfcheck_${n}_mensaje_falso"; fi
    if [ "$w" = 0 ]; then inv=nz; else inv=0; fi
    if matches "$inv" "$p"; then fail "selfcheck_${n}_rc_invertido"; else ok "selfcheck_${n}_rc_invertido"; fi
  fi
}
# expect_run <nombre> <0|nz> <patron> <cmd...>
expect_run() { local n="$1" w="$2" p="$3"; shift 3; run "$@"; check_last "$n" "$w" "$p"; }

# --- comprobadores de archivo y de restos ----------------------------------------------------------
has_pgdmp() { [ -f "$1" ] && [ -s "$1" ] && [ "$(head -c 5 "$1" 2>/dev/null)" = "PGDMP" ]; }
name_ok()   { [[ "$1" =~ $NAME_RE ]]; }
pattern_files() {  # <dir absoluto>: archivos con el nombre exacto, ordenados
  local f
  for f in "$1"/cdda-*.dump; do [ -f "$f" ] && name_ok "${f##*/}" && printf '%s\n' "${f##*/}"; done | LC_ALL=C sort
}
listing() { ( cd "$1" 2>/dev/null && find . -mindepth 1 | LC_ALL=C sort ); }
# leftover_restore_dbs <lista inicial>: bases cdda_restore_check_% que no estaban al empezar
leftover_restore_dbs() {
  local now d out=""
  now="$(dbs_with_prefix cdda_restore_check_)"
  for d in $now; do case " $1 " in *" $d "*) ;; *) out="$out $d" ;; esac; done
  printf '%s' "${out# }"
}

# --- limpieza --------------------------------------------------------------------------------------
CLEANED=0
cleanup() {
  CLEANED=1
  local okc=1 left d
  if ! osql "$DB" "delete from characters where starts_with(name, '$P'); delete from audit_log where starts_with(actor, '$P'); delete from accounts where starts_with(username, '$P'); delete from worlds where starts_with(slug, '$PW');"; then
    echo "FAIL cleanup_rows: $(short_err)"; okc=0
  fi
  left="$(oval "$DB" "select (select count(*) from characters where starts_with(name, '$P')) + (select count(*) from accounts where starts_with(username, '$P')) + (select count(*) from worlds where starts_with(slug, '$PW')) + (select count(*) from audit_log where starts_with(actor, '$P'))" | tr -d '\n')"
  [ "$left" = "0" ] || { echo "FAIL cleanup_rows_left ('$left')"; okc=0; }
  # base de usar y tirar de la guarda y, por si acaso, las temporales que anuncio restore-test
  for d in "$SCR" $RDBS; do
    osql postgres "drop database if exists $d with (force)" || { echo "FAIL cleanup_drop_$d: $(short_err)"; okc=0; }
  done
  left="$(oval postgres "select count(*) from pg_database where datname in ('$SCR'$(for d in $RDBS; do printf ",'%s'" "$d"; done))" | tr -d '\n')"
  [ "$left" = "0" ] || { echo "FAIL cleanup_dbs_left ('$left')"; okc=0; }
  if [ -n "$TMPB" ]; then
    rm -rf "$TMPB"
    [ -e "$TMPB" ] && { echo "FAIL cleanup_test_backups_left ($TB)"; okc=0; }
  fi
  [ "$okc" = 1 ] && echo "OK cleanup"
  [ "$okc" = 1 ]
}
on_exit() { local rc=$?; trap - EXIT; if [ "$CLEANED" != "1" ]; then cleanup || rc=1; fi; exit "$rc"; }
trap on_exit EXIT
trap 'exit 130' INT TERM

# --- restos de ejecuciones matadas: solo se INFORMAN ------------------------------------------------
INIT_RESTORE_DBS="$(dbs_with_prefix cdda_restore_check_)"
[ -n "$INIT_RESTORE_DBS" ] && echo "INFO bases temporales de restore-test de ejecuciones anteriores (borrar a mano si no corre ninguna prueba): $INIT_RESTORE_DBS"
stale="$(dbs_with_prefix cdda_scratch_)"
[ -n "$stale" ] && echo "INFO bases de usar y tirar de ejecuciones anteriores (borrar a mano si no corre ninguna prueba): $stale"
for d in "$INFRA"/.test-backups-*; do [ -e "$d" ] && echo "INFO directorio de volcados de prueba de una ejecucion anterior: infra/${d##*/}"; done
REAL_BEFORE="$(listing "$INFRA/backups")"

# --- preflight y fixtures --------------------------------------------------------------------------
if [ ! -f "$BK" ]; then fail "preflight_backup_script (no existe infra/db/backup.sh)"; fi
if [ "$(oval "$DB" "select (to_regclass('public.characters') is not null)::text" | tr -d '\n')" != "true" ]; then
  echo "FAIL preflight_test_db: no existe la base $DB migrada (make -C infra migrate-test). No se ha tocado nada."
  exit 1
fi
if ! osql "$DB" "insert into accounts(username,password_hash) values ('${P}a','x');
  insert into worlds(slug,name,engine_address) values ('${PW}w','w','h:1');
  insert into world_clock(world_id) select id from worlds where slug='${PW}w';
  insert into characters(account_id,world_id,name,data) select a.id, w.id, '${P}c', '{\"hp\":7}' from accounts a, worlds w where a.username='${P}a' and w.slug='${PW}w';
  insert into audit_log(actor,event_type,payload) values ('${P}a','bt','{}');"; then
  echo "FAIL fixtures: $(short_err)"; exit 1
fi
ok "fixtures"
mkdir "$INFRA/$TB" || { fail "test_backups_dir_create ($TB)"; exit 1; }
TMPB="$(cd "$INFRA/$TB" && pwd)"

# ==================================================================================================
# 1. backup: archivo con nombre exacto, no vacio, cabecera PGDMP, permisos 600 (si el FS los aplica)
# ==================================================================================================
expect_run backup_ok 0 "OK volcado" bash "$BK" backup "$DB" "$TB" ""
no_secret_in backup_output_has_no_password "$OUT"
DUMPS="$(pattern_files "$TMPB")"
NDUMPS="$(printf '%s' "$DUMPS" | grep -c . )"
if [ "$NDUMPS" = 1 ]; then ok "backup_one_file_with_exact_name ($DUMPS)"; else fail "backup_one_file_with_exact_name (encontrados $NDUMPS: $(ls -A "$TMPB" | tr '\n' ' '))"; fi
DUMP="$TMPB/$(printf '%s\n' "$DUMPS" | head -1)"
if has_pgdmp "$DUMP"; then ok "backup_nonempty_pgdmp_header ($(wc -c < "$DUMP" | tr -d ' ') bytes)"; else fail "backup_nonempty_pgdmp_header"; fi
extra="$(ls -A "$TMPB" | grep -v -E "$NAME_RE")"
if [ -z "$extra" ]; then ok "backup_no_temp_files_left"; else fail "backup_no_temp_files_left ($extra)"; fi
# permisos: en un FS que aplica modos POSIX se exige 600; en Git Bash (montaje noacl) chmod no
# tiene efecto: se detecta con una sonda y se informa (la proteccion es la ACL heredada del directorio)
probe="$TMPB/.mode-probe"; : > "$probe"; chmod 600 "$probe" 2>/dev/null; pmode="$(stat -c %a "$probe" 2>/dev/null)"; rm -f "$probe"
dmode="$(stat -c %a "$DUMP" 2>/dev/null)"
if [ "$pmode" = 600 ]; then
  if [ "$dmode" = 600 ]; then ok "backup_mode_600"; else fail "backup_mode_600 (modo $dmode)"; fi
else
  echo "INFO backup_mode_600_not_enforceable: este sistema de archivos no aplica chmod (sonda chmod 600 -> $pmode; volcado $dmode); se comprueba que el script lo pide"
fi
if grep -q '^ *umask 077' "$BK" && grep -q 'chmod 600' "$BK"; then ok "backup_script_requests_mode_600 (umask 077 + chmod 600; estatico)"; else fail "backup_script_requests_mode_600"; fi
if [ -n "$SELFCHECK" ]; then
  printf 'PGDMQ1234' > "$TMPB/sc-bad-header"; : > "$TMPB/sc-empty"
  if has_pgdmp "$TMPB/sc-bad-header"; then fail selfcheck_header_checker_bad_header; else ok selfcheck_header_checker_bad_header; fi
  if has_pgdmp "$TMPB/sc-empty"; then fail selfcheck_header_checker_empty; else ok selfcheck_header_checker_empty; fi
  rm -f "$TMPB/sc-bad-header" "$TMPB/sc-empty"
  for bad in cdda-2026.dump cdda-20261122T101010Z.dump.tmp xcdda-20261122T101010Z.dump cdda-20261122T101010.dump; do
    if name_ok "$bad"; then fail "selfcheck_name_checker_$bad"; else ok "selfcheck_name_checker_$bad"; fi
  done
fi

# ==================================================================================================
# 2. restore-test sobre ese volcado: RESTORE OK, filas y hashes iguales (fixtures incluidas)
# ==================================================================================================
expect_run restore_ok 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" ""
no_secret_in restore_output_has_no_password "$OUT"
for t in accounts sessions worlds world_clock characters audit_log schema_migrations; do
  case "$OUT" in *"OK tabla $t "*) ok "restore_compared_table_$t" ;; *) fail "restore_compared_table_$t (no aparece en la comparacion)" ;; esac
done
src_chars="$(oval "$DB" "select count(*) from characters" | tr -d '\n')"
got_chars="$(printf '%s\n' "$OUT" | sed -n 's/^OK tabla characters filas=\([0-9]*\) .*/\1/p' | head -1)"
if [ -n "$got_chars" ] && [ "$got_chars" = "$src_chars" ] && [ "$got_chars" -ge 1 ]; then ok "restore_characters_rows_include_fixture ($got_chars)"; else fail "restore_characters_rows_include_fixture (origen $src_chars, restaurada '$got_chars')"; fi
# la version de la base de origen (4 desde 000004), no un numero fijo: la siguiente migracion no
# rompe esta comprobacion; se exige ademas que no este dirty
src_ver="$(oval "$DB" "select version||'/'||dirty from schema_migrations" | tr -d '\n')"
case "$src_ver" in *"/false") ;; *) src_ver="(origen no valido: '$src_ver')" ;; esac
case "$OUT" in *"OK migraciones "*"$src_ver"*) ok "restore_schema_migrations_version ($src_ver)" ;; *) fail "restore_schema_migrations_version (origen $src_ver)" ;; esac
case "$OUT" in *"OK restricciones e indices"*) ok "restore_constraints_indexes" ;; *) fail "restore_constraints_indexes" ;; esac
case "$OUT" in *"OK permisos de los roles"*) ok "restore_role_grants" ;; *) fail "restore_role_grants" ;; esac
r1="$(printf '%s\n' "$OUT" | grep -o 'cdda_restore_check_[0-9a-f]*' | head -1)"
left="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
if [ -n "$r1" ] && [ -z "$left" ]; then ok "restore_ok_temp_db_dropped ($r1)"; else fail "restore_ok_temp_db_dropped (anunciada '$r1', quedan '$left')"; fi
# con BACKUP_FILE explicito (ruta relativa a infra/)
expect_run restore_ok_explicit_file 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" "$TB/${DUMP##*/}"

# ==================================================================================================
# 3. volcado truncado (copia) y archivo sin cabecera: falla, y no queda la base temporal
# ==================================================================================================
size="$(wc -c < "$DUMP" | tr -d ' ')"
head -c $((size / 2)) "$DUMP" > "$TMPB/truncated-copy.dump"
expect_run restore_truncated_fails nz "pg_restore fallo" bash "$BK" restore-test "$DB" "$TB" "$TB/truncated-copy.dump"
case "$OUT" in *"RESTORE OK"*) fail "restore_truncated_no_restore_ok" ;; *) ok "restore_truncated_no_restore_ok" ;; esac
rt="$(printf '%s\n' "$OUT" | grep -o 'cdda_restore_check_[0-9a-f]*' | head -1)"
left="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
if [ -n "$rt" ] && [ -z "$left" ]; then ok "restore_failed_temp_db_dropped ($rt creada y borrada)"; else fail "restore_failed_temp_db_dropped (anunciada '$rt', quedan '$left')"; fi
if [ -n "$SELFCHECK" ]; then
  if [ -z "$(leftover_restore_dbs "")" ] && [ -z "$INIT_RESTORE_DBS" ]; then
    # el comprobador de restos debe detectar una base que no estaba en la lista inicial
    if osql postgres "create database cdda_restore_check_sc${SFX}"; then
      if [ "$(leftover_restore_dbs "$INIT_RESTORE_DBS")" = "cdda_restore_check_sc${SFX}" ]; then ok selfcheck_leftover_checker_detects; else fail selfcheck_leftover_checker_detects; fi
      osql postgres "drop database if exists cdda_restore_check_sc${SFX}"
    else fail "selfcheck_leftover_checker_create: $(short_err)"; fi
  else ok "selfcheck_leftover_checker_detects (omitido: hay bases de otras ejecuciones)"; fi
fi
printf 'esto no es un volcado\n' > "$TMPB/junk.dump"
expect_run restore_junk_refused nz "no empieza por la cabecera PGDMP" bash "$BK" restore-test "$DB" "$TB" "$TB/junk.dump"
case "$OUT" in *cdda_restore_check_*) fail "restore_junk_no_temp_db (se llego a crear la base)" ;; *) ok "restore_junk_no_temp_db" ;; esac

# ==================================================================================================
# 4. fila alterada en el origen DESPUES del volcado: mismas filas, hash distinto -> se detecta
# ==================================================================================================
if osql "$DB" "update characters set data = '{\"hp\":8}' where name = '${P}c'"; then
  expect_run restore_detects_tampered_row nz "DIFERENCIA tabla characters" bash "$BK" restore-test "$DB" "$TB" ""
  case "$OUT" in *"RESTORE OK"*) fail "restore_tampered_no_restore_ok" ;; *) ok "restore_tampered_no_restore_ok" ;; esac
  case "$OUT" in *"DIFERENCIA tabla characters filas="*" (filas iguales, contenido distinto)"*) ok "restore_tampered_same_rows_hash_differs" ;; *) fail "restore_tampered_same_rows_hash_differs: $(short_out)" ;; esac
  left="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
  [ -z "$left" ] && ok "restore_tampered_temp_db_dropped" || fail "restore_tampered_temp_db_dropped ($left)"
  # control: deshecho el cambio, vuelve a coincidir
  osql "$DB" "update characters set data = '{\"hp\":7}' where name = '${P}c'" || fail "tamper_revert: $(short_err)"
  expect_run restore_ok_after_revert 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" ""
else fail "tamper_update: $(short_err)"; fi

# ==================================================================================================
# 5. rotacion: conserva los N mas nuevos con el nombre EXACTO y no toca nada mas
# ==================================================================================================
ROT="$TB/rot"; mkdir "$INFRA/$ROT"
for d in 01 02 03 04 05 06 07 08 09; do printf 'PGDMPx' > "$INFRA/$ROT/cdda-202611${d}T000000Z.dump"; done
UNREL="notes.txt cdda-keep.dump.bak cdda-old.dump cdda-20250101T000000Z-x.dump aaa.dump cdda-20250101T000000Z.dump.tmp"
for u in $UNREL; do printf 'x' > "$INFRA/$ROT/$u"; done
expect_run rotate_ok 0 "borrado" bash "$BK" rotate "$ROT" 7
want="$(printf 'cdda-202611%sT000000Z.dump\n' 03 04 05 06 07 08 09)"
got="$(pattern_files "$INFRA/$ROT")"
if [ "$got" = "$want" ]; then ok "rotate_keeps_7_newest"; else fail "rotate_keeps_7_newest (quedan: $(printf '%s' "$got" | tr '\n' ' '))"; fi
miss=""; for u in $UNREL; do [ -f "$INFRA/$ROT/$u" ] || miss="$miss $u"; done
if [ -z "$miss" ]; then ok "rotate_unrelated_files_untouched"; else fail "rotate_unrelated_files_untouched (borrados:$miss)"; fi
if [ -n "$SELFCHECK" ]; then
  wrong="$(printf 'cdda-202611%sT000000Z.dump\n' 01 02 03 04 05 06 07)"
  if [ "$got" = "$wrong" ]; then fail selfcheck_rotate_checker_wrong_set; else ok selfcheck_rotate_checker_wrong_set; fi
fi
# backup tambien rota: el nuevo (fecha de hoy) entra y sale el mas viejo
expect_run backup_rotates 0 "OK volcado" bash "$BK" backup "$DB" "$ROT" 7
got="$(pattern_files "$INFRA/$ROT")"
n="$(printf '%s\n' "$got" | grep -c .)"
if [ "$n" = 7 ] && ! printf '%s\n' "$got" | grep -q 'cdda-20261103T000000Z.dump' && printf '%s\n' "$got" | grep -q 'cdda-20261109T000000Z.dump'; then ok "backup_rotates_keep_7"; else fail "backup_rotates_keep_7 ($n: $(printf '%s' "$got" | tr '\n' ' '))"; fi
miss=""; for u in $UNREL; do [ -f "$INFRA/$ROT/$u" ] || miss="$miss $u"; done
[ -z "$miss" ] && ok "backup_rotate_unrelated_untouched" || fail "backup_rotate_unrelated_untouched (borrados:$miss)"

# ==================================================================================================
# 6. argumentos no validos: se rechazan (codigo 2, mensaje) y no se escribe nada
# ==================================================================================================
L0="$(listing "$TMPB")"; R0="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
expect_run args_db_injection_refused      nz "nombre de base no valido" bash "$BK" backup "x;drop" "$TB" ""
[ "$RC" = 2 ] || fail "args_db_injection_rc2 (rc=$RC)"
expect_run args_db_uppercase_refused      nz "nombre de base no valido" bash "$BK" backup "Cdda" "$TB" ""
expect_run args_dir_dotdot_refused        nz "BACKUP_DIR no valido" bash "$BK" backup "$DB" "../bt-${SFX}" ""
[ -e "$INFRA/../bt-${SFX}" ] && fail "args_dir_dotdot_not_created" || ok "args_dir_dotdot_not_created"
expect_run args_dir_dotdot_mid_refused    nz "BACKUP_DIR no valido" bash "$BK" backup "$DB" "$TB/../$TB" ""
expect_run args_dir_absolute_refused      nz "BACKUP_DIR no valido" bash "$BK" backup "$DB" "$TMPB" ""
expect_run args_dir_spaces_refused        nz "BACKUP_DIR no valido" bash "$BK" backup "$DB" "$TB x" ""
expect_run args_keep_zero_refused         nz "BACKUP_KEEP no valido" bash "$BK" backup "$DB" "$TB" 0
[ "$RC" = 2 ] || fail "args_keep_zero_rc2 (rc=$RC)"
expect_run args_keep_text_refused         nz "BACKUP_KEEP no valido" bash "$BK" backup "$DB" "$TB" abc
expect_run args_keep_366_refused          nz "BACKUP_KEEP no valido" bash "$BK" backup "$DB" "$TB" 366
expect_run args_rotate_keep_zero_refused  nz "BACKUP_KEEP no valido" bash "$BK" rotate "$TB" 0
expect_run args_restore_file_dotdot_refused  nz "BACKUP_FILE no valido" bash "$BK" restore-test "$DB" "$TB" "../x.dump"
expect_run args_restore_file_absolute_refused nz "BACKUP_FILE no valido" bash "$BK" restore-test "$DB" "$TB" "$DUMP"
expect_run args_restore_db_refused        nz "nombre de base no valido" bash "$BK" restore-test "x;drop" "$TB" ""
expect_run args_unknown_mode_refused      nz "uso:" bash "$BK" borrar-todo
L1="$(listing "$TMPB")"; R1="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
if [ "$L0" = "$L1" ] && [ "$R0" = "$R1" ]; then ok "args_refused_nothing_written"; else fail "args_refused_nothing_written"; fi

# ==================================================================================================
# 7. pg_dump falla (base inexistente): sin archivo final, sin temporal, codigo != 0
# ==================================================================================================
L0="$(listing "$TMPB")"
expect_run backup_pg_dump_failure nz "pg_dump fallo" bash "$BK" backup "cdda_nope_${SFX}" "$TB" ""
L1="$(listing "$TMPB")"
if [ "$L0" = "$L1" ]; then ok "backup_failure_no_final_no_temp_file"; else fail "backup_failure_no_final_no_temp_file (nuevos: $(comm -13 <(printf '%s\n' "$L0") <(printf '%s\n' "$L1") | tr '\n' ' '))"; fi

# ==================================================================================================
# 8. la guarda de migrate-down acepta un volcado REAL reciente y lo rechaza si es viejo (> 1 h)
#    (solo contra la base de usar y tirar $SCR: nunca un migrate-down real)
# ==================================================================================================
if ! has_pgdmp "$DUMP"; then
  fail "guard_section (no hay volcado real de la seccion 1: no se prueba la guarda)"
elif osql postgres "create database $SCR" && osql postgres "revoke all on database $SCR from public" \
   && osql "$SCR" "create table characters (id int); insert into characters values (1);"; then
  ok "scratch_db_with_character"
  # en $TB solo el volcado real lleva el nombre cdda-*.dump (la copia truncada y junk.dump no)
  expect_run guard_accepts_real_fresh_dump 0 "${DUMP##*/}" bash "$GUARD" "$SCR" yes "$TB"
  touch -d '2 hours ago' "$DUMP"
  expect_run guard_refuses_real_old_dump nz "No se ha tocado nada" bash "$GUARD" "$SCR" yes "$TB"
  case "$OUT" in *"no hay ningun archivo"*) ok "guard_old_dump_reason" ;; *) fail "guard_old_dump_reason: $(short_out)" ;; esac
else fail "scratch_db_with_character: $(short_err)"; fi

# ==================================================================================================
# final: el infra/backups/ real no cambio
# ==================================================================================================
if [ "$(listing "$INFRA/backups")" = "$REAL_BEFORE" ]; then ok "real_backups_dir_untouched"; else fail "real_backups_dir_untouched"; fi
cleanup || FAILS=$((FAILS+1))
if [ "$FAILS" -ne 0 ]; then echo "RESULTADO: $FAILS comprobaciones FAIL"; exit 1; fi
echo "RESULTADO: todo OK"
