#!/usr/bin/env bash
# Prueba de las copias de seguridad (I3, Tasks 4 y 4b): infra/db/backup.sh (backup + manifiesto de
# instantanea, rotate, restore-test contra el manifiesto + .verified) y la guarda de migrate-down.
# Requiere la pila arriba y cdda_test migrada (make -C infra test-backup hace antes migrate-test).
# Uso: bash infra/db/tests/backup_test.sh [--selfcheck]   (o: make -C infra test-backup [BACKUP_TEST_SELFCHECK=1])
# Cada comprobacion imprime "OK <nombre>" o "FAIL <nombre>"; sale con 1 si hay algun FAIL.
#
# Seguridad de la prueba:
#   - corre contra cdda_test (fixtures bt_<sfx>_ / bt-<sfx>- creadas y borradas por el propietario;
#     el escritor concurrente inserta en audit_log con actor bt_<sfx>_w); nunca toca la base de
#     desarrollo;
#   - los volcados van SOLO a un directorio propio infra/.test-backups-<sfx>/ (git-ignorado, borrado
#     en el trap tambien con INT/TERM); NUNCA escribe en el infra/backups/ real (se comprueba al final
#     que su contenido no cambio);
#   - la guarda se prueba SOLO contra una base de usar y tirar cdda_scratch_<sfx> (nunca un
#     migrate-down real);
#   - las bases temporales cdda_restore_check_<hex> que crea restore-test deben desaparecer siempre.
# Cada negativa exige el codigo de salida y el mensaje concretos, con un control positivo.
# --selfcheck: para cada negativa exige ademas que el comprobador RECHACE un mensaje falso y el codigo
# de salida invertido, y que los comprobadores de archivo rechacen entradas malas.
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
WRITER_APP="bt_writer_${SFX}"; WRITER_PID=""
NAME_RE='^cdda-[0-9]{8}T[0-9]{6}Z\.dump$'
MAN_RE='^cdda-[0-9]{8}T[0-9]{6}Z\.manifest$'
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
short_out() { printf '%s' "$OUT" | grep -v '^INFO' | grep -v '^OK tabla' | tail -4 | tr '\r\n' '  '; }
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
out_has()     { case "$OUT" in *"$2"*) ok "$1" ;; *) fail "$1 (falta '$2'): $(short_out)" ;; esac; }
out_lacks()   { case "$OUT" in *"$2"*) fail "$1 (aparece '$2')" ;; *) ok "$1" ;; esac; }

# --- comprobadores de archivo y de restos ----------------------------------------------------------
has_pgdmp() { [ -f "$1" ] && [ -s "$1" ] && [ "$(head -c 5 "$1" 2>/dev/null)" = "PGDMP" ]; }
name_ok()   { [[ "$1" =~ $NAME_RE ]]; }
sha_of()    { sha256sum < "$1" | cut -c1-64; }
pattern_files() {  # <dir absoluto>: archivos con el nombre exacto de volcado, ordenados
  local f
  for f in "$1"/cdda-*.dump; do [ -f "$f" ] && name_ok "${f##*/}" && printf '%s\n' "${f##*/}"; done | LC_ALL=C sort
}
all_files() { ( cd "$1" 2>/dev/null && ls -A | LC_ALL=C sort ); }
listing() { ( cd "$1" 2>/dev/null && find . -mindepth 1 | LC_ALL=C sort ); }
# leftover_restore_dbs <lista inicial>: bases cdda_restore_check_% que no estaban al empezar
leftover_restore_dbs() {
  local now d out=""
  now="$(dbs_with_prefix cdda_restore_check_)"
  for d in $now; do case " $1 " in *" $d "*) ;; *) out="$out $d" ;; esac; done
  printf '%s' "${out# }"
}
man_get() { grep -E "^$2( |\$)" "$1" | head -1 | tr -d '\r'; }   # <manifiesto> <clave>: linea
# hash por filas con la MISMA formula que backup.sh (md5 de cada fila, md5 de la lista ordenada)
live_table_line() {  # <tabla> [where]: "<filas> <md5>" en la base viva
  oval "$DB" "select count(*)||' '||coalesce(md5(string_agg(x.h, ',' order by x.h collate \"C\")), '-') from (select md5((t.*)::text) as h from public.$1 t ${2-}) x" | tr -d '\n'
}

# --- escritor concurrente (audit_log en cdda_test) -------------------------------------------------
WSQL="do \$w\$ begin for i in 1..6000 loop insert into audit_log(actor, event_type, payload) values ('${P}w', 'bt_writer', '{}'); commit; perform pg_sleep(0.02); end loop; end \$w\$"
writer_rows() { oval "$DB" "select count(*) from audit_log where actor = '${P}w'" | tr -d '\n'; }
start_writer() {
  "${COMPOSE[@]}" exec -T postgres sh -c 'PGAPPNAME="$3" exec psql -X -q -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$DB" "$WSQL" "$WRITER_APP" >/dev/null 2>&1 &
  WRITER_PID=$!
}
stop_writer() {
  [ -n "$WRITER_PID" ] || return 0
  osql postgres "select pg_terminate_backend(pid) from pg_stat_activity where application_name = '$WRITER_APP'"
  wait "$WRITER_PID" 2>/dev/null
  WRITER_PID=""
}
wait_quiet() { wait_quiet_db "$DB"; }
wait_quiet_db() {  # <base>: espera (max 30 s) a que no quede ninguna sesion de backup/pg_dump en ella
  local i=0 n
  while [ "$i" -lt 100 ]; do
    n="$(oval postgres "select count(*) from pg_stat_activity where datname = '$1' and application_name in ('cdda_backup','pg_dump')" | tr -d '\n')"
    [ "$n" = "0" ] && return 0
    sleep 0.3; i=$((i + 1))
  done
  return 1
}

# --- limpieza --------------------------------------------------------------------------------------
CLEANED=0
cleanup() {
  CLEANED=1
  local okc=1 left d
  stop_writer
  if ! osql "$DB" "delete from characters where starts_with(name, '$P'); delete from audit_log where starts_with(actor, '$P'); delete from accounts where starts_with(username, '$P'); delete from worlds where starts_with(slug, '$PW');"; then
    echo "FAIL cleanup_rows: $(short_err)"; okc=0
  fi
  left="$(oval "$DB" "select (select count(*) from characters where starts_with(name, '$P')) + (select count(*) from accounts where starts_with(username, '$P')) + (select count(*) from worlds where starts_with(slug, '$PW')) + (select count(*) from audit_log where starts_with(actor, '$P'))" | tr -d '\n')"
  [ "$left" = "0" ] || { echo "FAIL cleanup_rows_left ('$left')"; okc=0; }
  osql postgres "select pg_terminate_backend(pid) from pg_stat_activity where application_name = 'bt_ddl_${SFX}'"
  for d in "$SCR" "${SCR}_l" $RDBS; do
    osql postgres "drop database if exists $d with (force)" || { echo "FAIL cleanup_drop_$d: $(short_err)"; okc=0; }
  done
  left="$(oval postgres "select count(*) from pg_database where datname in ('$SCR','${SCR}_l'$(for d in $RDBS; do printf ",'%s'" "$d"; done))" | tr -d '\n')"
  [ "$left" = "0" ] || { echo "FAIL cleanup_dbs_left ('$left')"; okc=0; }
  if [ -n "$TMPB" ]; then
    wait_quiet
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
# sonda de modos: en un FS que aplica modos POSIX se exige 600; en Git Bash (montaje noacl) chmod no
# tiene efecto y solo se comprueba que el script lo pide
probe="$TMPB/.mode-probe"; : > "$probe"; chmod 600 "$probe" 2>/dev/null; PMODE="$(stat -c %a "$probe" 2>/dev/null)"; rm -f "$probe"
mode_600() {  # <nombre> <archivo>
  local m; m="$(stat -c %a "$2" 2>/dev/null)"
  if [ "$PMODE" = 600 ]; then
    if [ "$m" = 600 ]; then ok "$1"; else fail "$1 (modo $m)"; fi
  else echo "INFO ${1}_not_enforceable: este sistema de archivos no aplica chmod (sonda -> $PMODE; archivo $m)"; fi
}

# ==================================================================================================
# 1. backup: volcado + manifiesto con nombres exactos, cabecera, modo 600, contenido del manifiesto
# ==================================================================================================
expect_run backup_ok 0 "OK volcado" bash "$BK" backup "$DB" "$TB" ""
out_has backup_announces_manifest "OK manifiesto"
no_secret_in backup_output_has_no_password "$OUT"
DUMPS="$(pattern_files "$TMPB")"
NDUMPS="$(printf '%s' "$DUMPS" | grep -c . )"
if [ "$NDUMPS" = 1 ]; then ok "backup_one_file_with_exact_name ($DUMPS)"; else fail "backup_one_file_with_exact_name (encontrados $NDUMPS: $(ls -A "$TMPB" | tr '\n' ' '))"; fi
DUMP="$TMPB/$(printf '%s\n' "$DUMPS" | head -1)"
MAN="${DUMP%.dump}.manifest"
VER="$DUMP.verified"
if [ -f "$MAN" ] && [[ "${MAN##*/}" =~ $MAN_RE ]]; then ok "backup_manifest_same_timestamp (${MAN##*/})"; else fail "backup_manifest_same_timestamp ($(ls -A "$TMPB" | tr '\n' ' '))"; fi
if has_pgdmp "$DUMP"; then ok "backup_nonempty_pgdmp_header ($(wc -c < "$DUMP" | tr -d ' ') bytes)"; else fail "backup_nonempty_pgdmp_header"; fi
extra="$(ls -A "$TMPB" | grep -v -E "$NAME_RE" | grep -v -E "$MAN_RE")"
if [ -z "$extra" ]; then ok "backup_no_temp_files_left"; else fail "backup_no_temp_files_left ($extra)"; fi
[ -e "$VER" ] && fail "backup_no_verified_before_restore_test" || ok "backup_no_verified_before_restore_test"
mode_600 backup_dump_mode_600 "$DUMP"
mode_600 backup_manifest_mode_600 "$MAN"
if grep -q '^ *umask 077' "$BK" && grep -q 'chmod 600' "$BK"; then ok "backup_script_requests_mode_600 (umask 077 + chmod 600; estatico)"; else fail "backup_script_requests_mode_600"; fi
# umask ANTES de crear el directorio (minor 3): la linea umask precede a mkdir -p en do_backup
um="$(grep -n '^ *umask 077' "$BK" | head -1 | cut -d: -f1)"; mk="$(grep -n 'mkdir -p -- "\$dir"' "$BK" | head -1 | cut -d: -f1)"
if [ -n "$um" ] && [ -n "$mk" ] && [ "$um" -lt "$mk" ]; then ok "backup_umask_before_mkdir (lineas $um < $mk)"; else fail "backup_umask_before_mkdir (umask '$um', mkdir '$mk')"; fi
if grep -q 'POSTGRES_PASSWORD' "$BK"; then fail "backup_script_never_uses_owner_password"; else ok "backup_script_never_uses_owner_password (socket local; nada en argv)"; fi
# contenido del manifiesto
[ "$(head -1 "$MAN" 2>/dev/null)" = "# cdda-backup-manifest v1" ] && ok manifest_header || fail "manifest_header ($(head -1 "$MAN" 2>/dev/null))"
[ "$(tail -n 1 "$MAN" 2>/dev/null)" = "end" ] && ok manifest_end_line || fail manifest_end_line
[ "$(man_get "$MAN" dump)" = "dump ${DUMP##*/}" ] && ok manifest_dump_line || fail "manifest_dump_line ($(man_get "$MAN" dump))"
[ "$(man_get "$MAN" database)" = "database $DB" ] && ok manifest_database_line || fail "manifest_database_line ($(man_get "$MAN" database))"
[[ "$(man_get "$MAN" snapshot)" =~ ^snapshot\ [0-9A-F]+-[0-9A-F]+-[0-9]+$ ]] && ok "manifest_snapshot_line ($(man_get "$MAN" snapshot))" || fail "manifest_snapshot_line ($(man_get "$MAN" snapshot))"
[ "$(man_get "$MAN" dump_sha256)" = "dump_sha256 $(sha_of "$DUMP")" ] && ok manifest_dump_sha256_matches_host || fail "manifest_dump_sha256_matches_host"
for t in accounts sessions worlds world_clock characters audit_log schema_migrations; do
  ml="$(man_get "$MAN" "table $t")"
  live="$(live_table_line "$t")"
  if [ -n "$ml" ] && [ "$ml" = "table $t $live" ]; then ok "manifest_table_${t}_count_and_hash_match_live (${live:0:20})"
  else fail "manifest_table_${t}_count_and_hash_match_live (manifiesto '$ml' / viva '$live')"; fi
done
live_ver="$(oval "$DB" "select string_agg(version||'/'||dirty, ',') from schema_migrations" | tr -d '\n')"
[ "$(man_get "$MAN" migrations)" = "migrations $live_ver" ] && ok "manifest_migrations ($live_ver)" || fail "manifest_migrations ($(man_get "$MAN" migrations) / $live_ver)"
for k in constraints indexes columns acl privs; do
  [ -n "$(man_get "$MAN" "$k")" ] && ok "manifest_has_$k" || fail "manifest_has_$k"
done
[ "$(man_get "$MAN" roles)" = "roles 2" ] && ok manifest_roles_2 || fail "manifest_roles_2 ($(man_get "$MAN" roles))"
[ "$(man_get "$MAN" seqs)" = "seqs audit_log_id_seq" ] && ok manifest_seqs_list || fail "manifest_seqs_list ($(man_get "$MAN" seqs))"
seq_live="$(oval "$DB" "select last_value||' '||is_called from public.audit_log_id_seq" | tr -d '\n')"
sl="$(man_get "$MAN" "seq public.audit_log_id_seq")"
if [ "$sl" = "seq public.audit_log_id_seq $seq_live $seq_live" ]; then ok "manifest_sequence_value_at_rest ($seq_live = antes = despues)"; else fail "manifest_sequence_value_at_rest (manifiesto '$sl' / viva '$seq_live')"; fi
if [ -n "$SELFCHECK" ]; then
  printf 'PGDMQ1234' > "$TMPB/sc-bad-header"; : > "$TMPB/sc-empty"
  if has_pgdmp "$TMPB/sc-bad-header"; then fail selfcheck_header_checker_bad_header; else ok selfcheck_header_checker_bad_header; fi
  if has_pgdmp "$TMPB/sc-empty"; then fail selfcheck_header_checker_empty; else ok selfcheck_header_checker_empty; fi
  rm -f "$TMPB/sc-bad-header" "$TMPB/sc-empty"
  for bad in cdda-2026.dump cdda-20261122T101010Z.dump.tmp xcdda-20261122T101010Z.dump cdda-20261122T101010.dump; do
    if name_ok "$bad"; then fail "selfcheck_name_checker_$bad"; else ok "selfcheck_name_checker_$bad"; fi
  done
  # el comprobador de "coincide con la viva" debe rechazar una linea con una fila de mas
  ml="$(man_get "$MAN" "table characters")"; live="$(live_table_line characters)"
  set -- $live; if [ "$ml" = "table characters $(( $1 + 1 )) $2" ]; then fail selfcheck_live_compare_rejects_wrong_count; else ok selfcheck_live_compare_rejects_wrong_count; fi
fi

# ==================================================================================================
# 2. restore-test sobre ese volcado: RESTORE OK contra el manifiesto y .verified escrito
# ==================================================================================================
expect_run restore_ok 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" ""
no_secret_in restore_output_has_no_password "$OUT"
out_has restore_compares_against_manifest "comparado con su manifiesto"
for t in accounts sessions worlds world_clock characters audit_log schema_migrations; do
  case "$OUT" in *"OK tabla $t "*) ok "restore_compared_table_$t" ;; *) fail "restore_compared_table_$t (no aparece en la comparacion)" ;; esac
done
src_chars="$(oval "$DB" "select count(*) from characters" | tr -d '\n')"
got_chars="$(printf '%s\n' "$OUT" | sed -n 's/^OK tabla characters filas=\([0-9]*\) .*/\1/p' | head -1)"
if [ -n "$got_chars" ] && [ "$got_chars" = "$src_chars" ] && [ "$got_chars" -ge 1 ]; then ok "restore_characters_rows_include_fixture ($got_chars)"; else fail "restore_characters_rows_include_fixture (origen $src_chars, restaurada '$got_chars')"; fi
src_ver="$(oval "$DB" "select version||'/'||dirty from schema_migrations" | tr -d '\n')"
case "$src_ver" in *"/false") ;; *) src_ver="(origen no valido: '$src_ver')" ;; esac
case "$OUT" in *"OK migraciones "*"$src_ver"*) ok "restore_schema_migrations_version ($src_ver)" ;; *) fail "restore_schema_migrations_version (origen $src_ver)" ;; esac
out_has restore_constraints_indexes "OK restricciones e indices"
out_has restore_role_grants "OK permisos de los roles"
out_has restore_sequence_compared "OK secuencia public.audit_log_id_seq"
r1="$(printf '%s\n' "$OUT" | grep -o 'cdda_restore_check_[0-9a-f]*' | head -1)"
left="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
if [ -n "$r1" ] && [ -z "$left" ]; then ok "restore_ok_temp_db_dropped ($r1)"; else fail "restore_ok_temp_db_dropped (anunciada '$r1', quedan '$left')"; fi
want_ver="$(printf '%s  %s\n%s  %s' "$(sha_of "$DUMP")" "${DUMP##*/}" "$(sha_of "$MAN")" "${MAN##*/}")"
if [ -f "$VER" ] && [ "$(cat "$VER")" = "$want_ver" ]; then ok "restore_writes_verified_with_sha256 (${VER##*/})"; else fail "restore_writes_verified_with_sha256 ('$(cat "$VER" 2>/dev/null | head -1)')"; fi
mode_600 restore_verified_mode_600 "$VER"
extra="$(ls -A "$TMPB" | grep -E '^\.cdda-')"
[ -z "$extra" ] && ok "restore_no_temp_files_left" || fail "restore_no_temp_files_left ($extra)"
expect_run restore_ok_explicit_file 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" "$TB/${DUMP##*/}"
cp "$DUMP" "$TMPB/keep-dump.bin"; cp "$MAN" "$TMPB/keep-man.bin"; cp "$VER" "$TMPB/keep-ver.bin"

# ==================================================================================================
# 3. instantanea con escrituras CONCURRENTES: un escritor inserta en audit_log durante el backup y
#    durante el restore-test; el manifiesto es un estado coherente y restore-test da RESTORE OK
# ==================================================================================================
CT="$TB/c"; mkdir "$INFRA/$CT"
start_writer
i=0; while [ "$i" -lt 50 ] && [ "$(writer_rows)" -lt 5 ] 2>/dev/null; do sleep 0.3; i=$((i + 1)); done
w0="$(writer_rows)"
if [ "${w0:-0}" -ge 5 ]; then ok "concurrent_writer_running ($w0 filas)"; else fail "concurrent_writer_running ('$w0')"; fi
expect_run concurrent_backup_ok 0 "OK manifiesto" bash "$BK" backup "$DB" "$CT" ""
w1="$(writer_rows)"
if [ "${w1:-0}" -gt "${w0:-0}" ]; then ok "concurrent_writes_during_backup ($w0 -> $w1)"; else fail "concurrent_writes_during_backup ($w0 -> $w1)"; fi
CDUMP="$INFRA/$CT/$(pattern_files "$INFRA/$CT" | head -1)"; CMAN="${CDUMP%.dump}.manifest"
expect_run restore_ok_with_concurrent_writes 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$CT" ""
w2="$(writer_rows)"
stop_writer
if [ "${w2:-0}" -gt "${w1:-0}" ]; then ok "concurrent_writes_during_restore_test ($w1 -> $w2)"; else fail "concurrent_writes_during_restore_test ($w1 -> $w2)"; fi
[ -f "$CDUMP.verified" ] && ok concurrent_verified_written || fail concurrent_verified_written
# el manifiesto es un PREFIJO coherente de audit_log (un unico escritor: ids en orden de commit):
# las c primeras filas por id dan exactamente el recuento y el hash del manifiesto
read -r _ _ mc mh <<< "$(man_get "$CMAN" "table audit_log")"
live_all="$(live_table_line audit_log)"
if [[ "$mc" =~ ^[0-9]+$ ]] && [ "$mc" -ge 1 ]; then
  K="$(oval "$DB" "select id from audit_log order by id offset $((mc - 1)) limit 1" | tr -d '\n')"
  pref="$(live_table_line audit_log "where id <= $K")"
  if [ "$pref" = "$mc $mh" ]; then ok "manifest_audit_log_is_consistent_snapshot_prefix ($mc filas, id <= $K)"; else fail "manifest_audit_log_is_consistent_snapshot_prefix (manifiesto '$mc $mh' / prefijo vivo '$pref')"; fi
  # control negativo: la base VIVA ya no coincide con el manifiesto (la comparacion antigua contra la
  # base viva habria dado DIFERENCIA tabla audit_log)
  if [ "${live_all%% *}" -gt "$mc" ] && [ "$live_all" != "$mc $mh" ]; then ok "negative_control_live_db_differs_from_manifest (viva ${live_all%% *} filas / manifiesto $mc)"
  else fail "negative_control_live_db_differs_from_manifest (viva '$live_all' / manifiesto '$mc $mh')"; fi
  read -r _ _ lo lc hi hc <<< "$(man_get "$CMAN" "seq public.audit_log_id_seq")"
  if [[ "$lo" =~ ^[0-9]+$ && "$hi" =~ ^[0-9]+$ ]] && [ "$K" -le "$lo" ] && [ "$lo" -le "$hi" ]; then ok "manifest_sequence_interval (max id instantanea $K <= antes $lo <= despues $hi)"
  else fail "manifest_sequence_interval (K=$K lo=$lo hi=$hi)"; fi
else fail "manifest_audit_log_is_consistent_snapshot_prefix (recuento '$mc')"; fi

# ==================================================================================================
# 4. volcado truncado, sin cabecera, sin manifiesto, manifiesto incompleto / de otro volcado / otra base
# ==================================================================================================
man_for() {  # <manifiesto origen> <nombre volcado> <destino>: copia con la linea dump ajustada
  sed "s/^dump .*/dump $2/" "$1" > "$3"
}
no_verified() {  # <nombre> <volcado>
  [ -e "$2.verified" ] && fail "$1 (se escribio ${2##*/}.verified)" || ok "$1"
}
size="$(wc -c < "$DUMP" | tr -d ' ')"
head -c $((size / 2)) "$DUMP" > "$TMPB/truncated-copy.dump"
man_for "$MAN" truncated-copy.dump "$TMPB/truncated-copy.manifest"
expect_run restore_truncated_refused_by_manifest_sha nz "no coincide con el de su manifiesto" bash "$BK" restore-test "$DB" "$TB" "$TB/truncated-copy.dump"
out_lacks restore_truncated_sha_no_temp_db cdda_restore_check_
no_verified restore_truncated_sha_no_verified "$TMPB/truncated-copy.dump"
# con el sha del manifiesto ajustado al truncado: pg_restore de verdad, falla, la base se borra
sed -i "s/^dump_sha256 .*/dump_sha256 $(sha_of "$TMPB/truncated-copy.dump")/" "$TMPB/truncated-copy.manifest"
expect_run restore_truncated_fails nz "pg_restore fallo" bash "$BK" restore-test "$DB" "$TB" "$TB/truncated-copy.dump"
out_lacks restore_truncated_no_restore_ok "RESTORE OK"
no_verified restore_truncated_no_verified "$TMPB/truncated-copy.dump"
rt="$(printf '%s\n' "$OUT" | grep -o 'cdda_restore_check_[0-9a-f]*' | head -1)"
left="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
if [ -n "$rt" ] && [ -z "$left" ]; then ok "restore_failed_temp_db_dropped ($rt creada y borrada)"; else fail "restore_failed_temp_db_dropped (anunciada '$rt', quedan '$left')"; fi
if [ -n "$SELFCHECK" ]; then
  if [ -z "$(leftover_restore_dbs "")" ] && [ -z "$INIT_RESTORE_DBS" ]; then
    if osql postgres "create database cdda_restore_check_sc${SFX}"; then
      if [ "$(leftover_restore_dbs "$INIT_RESTORE_DBS")" = "cdda_restore_check_sc${SFX}" ]; then ok selfcheck_leftover_checker_detects; else fail selfcheck_leftover_checker_detects; fi
      osql postgres "drop database if exists cdda_restore_check_sc${SFX}"
    else fail "selfcheck_leftover_checker_create: $(short_err)"; fi
  else ok "selfcheck_leftover_checker_detects (omitido: hay bases de otras ejecuciones)"; fi
fi
printf 'esto no es un volcado\n' > "$TMPB/junk.dump"
expect_run restore_junk_refused nz "no empieza por la cabecera PGDMP" bash "$BK" restore-test "$DB" "$TB" "$TB/junk.dump"
out_lacks restore_junk_no_temp_db cdda_restore_check_
cp "$DUMP" "$TMPB/nomanifest.dump"
expect_run restore_without_manifest_fails_clearly nz "falta el manifiesto" bash "$BK" restore-test "$DB" "$TB" "$TB/nomanifest.dump"
out_lacks restore_without_manifest_no_temp_db cdda_restore_check_
no_verified restore_without_manifest_no_verified "$TMPB/nomanifest.dump"
cp "$DUMP" "$TMPB/noend.dump"; man_for "$MAN" noend.dump "$TMPB/noend.manifest.full"; sed '$d' "$TMPB/noend.manifest.full" > "$TMPB/noend.manifest"; rm -f "$TMPB/noend.manifest.full"
expect_run restore_incomplete_manifest_refused nz "esta incompleto" bash "$BK" restore-test "$DB" "$TB" "$TB/noend.dump"
cp "$DUMP" "$TMPB/other.dump"; cp "$MAN" "$TMPB/other.manifest"
expect_run restore_manifest_of_other_dump_refused nz "es del volcado" bash "$BK" restore-test "$DB" "$TB" "$TB/other.dump"
cp "$DUMP" "$TMPB/otherdb.dump"; man_for "$MAN" otherdb.dump "$TMPB/otherdb.manifest"
expect_run restore_manifest_of_other_database_refused nz "es de la base" bash "$BK" restore-test "cdda" "$TB" "$TB/otherdb.dump"

# ==================================================================================================
# 5. manifiesto ALTERADO (recuento, hash, secuencia): restore-test falla y NO escribe .verified;
#    un fallo anula ademas una verificacion anterior del mismo volcado
# ==================================================================================================
tamper_case() {  # <nombre> <sed> <patron esperado>
  local n="$1" b="t-$1"
  cp "$DUMP" "$TMPB/$b.dump"; man_for "$MAN" "$b.dump" "$TMPB/$b.manifest"
  sed -i "$2" "$TMPB/$b.manifest"
  if cmp -s <(sed "s/^dump .*/dump x/" "$TMPB/$b.manifest") <(sed "s/^dump .*/dump x/" "$MAN"); then fail "${n}_fixture_changed (el sed no cambio nada)"; return; fi
  expect_run "$n" nz "$3" bash "$BK" restore-test "$DB" "$TB" "$TB/$b.dump"
  out_lacks "${n}_no_restore_ok" "RESTORE OK"
  no_verified "${n}_no_verified" "$TMPB/$b.dump"
  left="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
  [ -z "$left" ] && ok "${n}_temp_db_dropped" || fail "${n}_temp_db_dropped ($left)"
}
read -r _ _ cc ch <<< "$(man_get "$MAN" "table characters")"
tamper_case manifest_count_tampered "s/^table characters $cc /table characters $((cc + 1)) /" "DIFERENCIA tabla characters filas="
tamper_case manifest_hash_tampered "s/^table characters $cc $ch/table characters $cc 00000000000000000000000000000000/" "(filas iguales, contenido distinto)"
read -r _ _ slo slc shi shc <<< "$(man_get "$MAN" "seq public.audit_log_id_seq")"
tamper_case manifest_sequence_tampered "s/^seq public.audit_log_id_seq .*/seq public.audit_log_id_seq $((slo + 5)) true $((shi + 9)) true/" "DIFERENCIA secuencia public.audit_log_id_seq"
# cota SUPERIOR: antes y despues por DEBAJO del valor restaurado. Una secuencia restaurada tiene
# siempre last_value >= 1 (minvalue), asi que (0,true) queda por debajo en CUALQUIER base, tambien
# en un cdda_test recien creado (con "1 true 2 true" el caso pasaba si la secuencia viva estaba en 2).
tamper_case manifest_sequence_upper_bound_tampered "s/^seq public.audit_log_id_seq .*/seq public.audit_log_id_seq 0 true 0 true/" "DIFERENCIA secuencia public.audit_log_id_seq"
Z32="00000000000000000000000000000000"
tamper_case manifest_migrations_tampered  "s/^migrations .*/migrations 1\/false/" "DIFERENCIA migraciones"
tamper_case manifest_constraints_tampered "s/^constraints \([0-9]*\) .*/constraints \1 $Z32/" "DIFERENCIA restricciones"
tamper_case manifest_indexes_tampered     "s/^indexes \([0-9]*\) .*/indexes \1 $Z32/" "DIFERENCIA indices"
tamper_case manifest_columns_tampered     "s/^columns .*/columns $Z32/" "DIFERENCIA columnas"
tamper_case manifest_acl_tampered         "s/^acl .*/acl $Z32/" "DIFERENCIA permisos"
tamper_case manifest_privs_tampered       "s/^privs .*/privs false,false,false,false,false/" "DIFERENCIA permisos"
tamper_case manifest_table_set_tampered   "s/^tables \(.*\)$/tables \1 zz_extra/" "DIFERENCIA tablas"
tamper_case manifest_sequence_set_tampered "s/^seqs .*/seqs audit_log_id_seq zz_extra_seq/" "DIFERENCIA secuencias"
# sin roles en el manifiesto no se pueden comprobar los permisos: falla (no basta un AVISO)
tamper_case manifest_roles_missing        "s/^roles 2$/roles 0/" "no se pueden comprobar los permisos"
# un manifiesto invalido tambien anula una verificacion anterior (se borra al EMPEZAR el re-verify)
cp "$DUMP" "$TMPB/rv0.dump"; man_for "$MAN" rv0.dump "$TMPB/rv0.manifest"
expect_run restore_rv0_ok 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" "$TB/rv0.dump"
sed -i '$d' "$TMPB/rv0.manifest"
expect_run restore_rv0_invalid_manifest_fails nz "esta incompleto" bash "$BK" restore-test "$DB" "$TB" "$TB/rv0.dump"
no_verified restore_invalid_manifest_invalidates_previous_verified "$TMPB/rv0.dump"
# verificacion anterior anulada por un fallo posterior
cp "$DUMP" "$TMPB/rv.dump"; man_for "$MAN" rv.dump "$TMPB/rv.manifest"
expect_run restore_rv_ok 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$TB" "$TB/rv.dump"
[ -f "$TMPB/rv.dump.verified" ] && ok restore_rv_verified_written || fail restore_rv_verified_written
sed -i "s/^table characters $cc /table characters $((cc + 7)) /" "$TMPB/rv.manifest"
expect_run restore_rv_tampered_fails nz "DIFERENCIA tabla characters" bash "$BK" restore-test "$DB" "$TB" "$TB/rv.dump"
no_verified restore_failure_invalidates_previous_verified "$TMPB/rv.dump"

# ==================================================================================================
# 6. perdida de valores de secuencia: un volcado SIN "SEQUENCE SET" (con su sha en el manifiesto)
#    restaura las mismas filas pero la secuencia vuelve al principio -> DIFERENCIA secuencia
# ==================================================================================================
ST="$TB/s"; mkdir "$INFRA/$ST"
expect_run seqloss_backup_ok 0 "OK manifiesto" bash "$BK" backup "$DB" "$ST" ""
SDUMP="$INFRA/$ST/$(pattern_files "$INFRA/$ST" | head -1)"; SMAN="${SDUMP%.dump}.manifest"
"${COMPOSE[@]}" exec -T postgres sh -c 'exec pg_dump -Fc --exclude-table-data=public.audit_log_id_seq -U "$POSTGRES_USER" -d "$1"' _ "$DB" > "$INFRA/$ST/noseq.dump"
nss="$("${COMPOSE[@]}" exec -T postgres sh -c 'pg_restore -l | grep -c "SEQUENCE SET"' < "$INFRA/$ST/noseq.dump" | tr -d '\r\n')"
if has_pgdmp "$INFRA/$ST/noseq.dump" && [ "$nss" = "0" ]; then ok "seqloss_fixture_dump_has_no_sequence_set"; else fail "seqloss_fixture_dump_has_no_sequence_set ('$nss')"; fi
man_for "$SMAN" noseq.dump "$INFRA/$ST/noseq.manifest"
sed -i "s/^dump_sha256 .*/dump_sha256 $(sha_of "$INFRA/$ST/noseq.dump")/" "$INFRA/$ST/noseq.manifest"
expect_run restore_detects_sequence_loss nz "DIFERENCIA secuencia public.audit_log_id_seq" bash "$BK" restore-test "$DB" "$ST" "$ST/noseq.dump"
out_has restore_sequence_loss_tables_still_equal "OK tabla audit_log"
no_verified restore_sequence_loss_no_verified "$INFRA/$ST/noseq.dump"
expect_run seqloss_control_genuine_dump_ok 0 "RESTORE OK" bash "$BK" restore-test "$DB" "$ST" "$ST/${SDUMP##*/}"

# ==================================================================================================
# 7. rotacion: N mas nuevos con sus companeros; companeros de los borrados y huerfanos fuera; la copia
#    recien creada nunca se borra (reloj atrasado)
# ==================================================================================================
ROT="$TB/rot"; mkdir "$INFRA/$ROT"
for d in 01 02 03 04 05 06 07 08 09; do
  b="cdda-202611${d}T000000Z"
  printf 'PGDMPx' > "$INFRA/$ROT/$b.dump"; printf 'm' > "$INFRA/$ROT/$b.manifest"; printf 'v' > "$INFRA/$ROT/$b.dump.verified"
done
UNREL="notes.txt cdda-keep.dump.bak cdda-old.dump cdda-20250101T000000Z-x.dump aaa.dump cdda-20250101T000000Z.dump.tmp cdda-old.manifest x.dump.verified"
for u in $UNREL; do printf 'x' > "$INFRA/$ROT/$u"; done
# companeros huerfanos: uno viejo (se borra) y uno reciente (se avisa y se conserva)
printf 'm' > "$INFRA/$ROT/cdda-20240101T000000Z.manifest"; printf 'v' > "$INFRA/$ROT/cdda-20240101T000000Z.dump.verified"
touch -d '2 hours ago' "$INFRA/$ROT/cdda-20240101T000000Z.manifest" "$INFRA/$ROT/cdda-20240101T000000Z.dump.verified"
printf 'm' > "$INFRA/$ROT/cdda-20240202T000000Z.manifest"
expect_run rotate_ok 0 "borrado" bash "$BK" rotate "$ROT" 7
want="$(printf 'cdda-202611%sT000000Z.dump\n' 03 04 05 06 07 08 09)"
got="$(pattern_files "$INFRA/$ROT")"
if [ "$got" = "$want" ]; then ok "rotate_keeps_7_newest"; else fail "rotate_keeps_7_newest (quedan: $(printf '%s' "$got" | tr '\n' ' '))"; fi
miss=""; for d in 03 04 05 06 07 08 09; do for s in manifest dump.verified; do [ -f "$INFRA/$ROT/cdda-202611${d}T000000Z.$s" ] || miss="$miss $d.$s"; done; done
[ -z "$miss" ] && ok "rotate_keeps_companions_of_kept" || fail "rotate_keeps_companions_of_kept (faltan:$miss)"
gone=""; for d in 01 02; do for s in manifest dump.verified; do [ -e "$INFRA/$ROT/cdda-202611${d}T000000Z.$s" ] && gone="$gone $d.$s"; done; done
[ -z "$gone" ] && ok "rotate_removes_companions_of_deleted" || fail "rotate_removes_companions_of_deleted (quedan:$gone)"
[ ! -e "$INFRA/$ROT/cdda-20240101T000000Z.manifest" ] && [ ! -e "$INFRA/$ROT/cdda-20240101T000000Z.dump.verified" ] && ok "rotate_removes_old_orphan_companions" || fail "rotate_removes_old_orphan_companions"
[ -f "$INFRA/$ROT/cdda-20240202T000000Z.manifest" ] && ok "rotate_keeps_recent_orphan_companion" || fail "rotate_keeps_recent_orphan_companion"
out_has rotate_warns_recent_orphan "no tiene volcado cdda-20240202T000000Z.dump"
miss=""; for u in $UNREL; do [ -f "$INFRA/$ROT/$u" ] || miss="$miss $u"; done
if [ -z "$miss" ]; then ok "rotate_unrelated_files_untouched"; else fail "rotate_unrelated_files_untouched (borrados:$miss)"; fi
rm -f "$INFRA/$ROT/cdda-20240202T000000Z.manifest"
if [ -n "$SELFCHECK" ]; then
  wrong="$(printf 'cdda-202611%sT000000Z.dump\n' 01 02 03 04 05 06 07)"
  if [ "$got" = "$wrong" ]; then fail selfcheck_rotate_checker_wrong_set; else ok selfcheck_rotate_checker_wrong_set; fi
fi
# backup tambien rota: el nuevo (fecha de hoy) entra con su manifiesto y sale el mas viejo con los suyos
expect_run backup_rotates 0 "OK volcado" bash "$BK" backup "$DB" "$ROT" 7
got="$(pattern_files "$INFRA/$ROT")"
n="$(printf '%s\n' "$got" | grep -c .)"
if [ "$n" = 7 ] && ! printf '%s\n' "$got" | grep -q 'cdda-20261103T000000Z.dump' && printf '%s\n' "$got" | grep -q 'cdda-20261109T000000Z.dump'; then ok "backup_rotates_keep_7"; else fail "backup_rotates_keep_7 ($n: $(printf '%s' "$got" | tr '\n' ' '))"; fi
[ ! -e "$INFRA/$ROT/cdda-20261103T000000Z.manifest" ] && [ ! -e "$INFRA/$ROT/cdda-20261103T000000Z.dump.verified" ] && ok "backup_rotate_removes_companions" || fail "backup_rotate_removes_companions"
miss=""; for u in $UNREL; do [ -f "$INFRA/$ROT/$u" ] || miss="$miss $u"; done
[ -z "$miss" ] && ok "backup_rotate_unrelated_untouched" || fail "backup_rotate_unrelated_untouched (borrados:$miss)"
# reloj atrasado: 3 copias con marcas FUTURAS y BACKUP_KEEP=3: la nueva se conserva (y su manifiesto)
CLK="$TB/clk"; mkdir "$INFRA/$CLK"
for d in 01 02 03; do printf 'PGDMPx' > "$INFRA/$CLK/cdda-209901${d}T000000Z.dump"; printf 'm' > "$INFRA/$CLK/cdda-209901${d}T000000Z.manifest"; done
expect_run backup_clock_back_ok 0 "OK volcado" bash "$BK" backup "$DB" "$CLK" 3
newd="$(printf '%s\n' "$OUT" | sed -n 's/^OK volcado .*\/\(cdda-[0-9TZ]*\.dump\) .*/\1/p' | head -1)"
if [ -n "$newd" ] && [ -f "$INFRA/$CLK/$newd" ] && [ -f "$INFRA/$CLK/${newd%.dump}.manifest" ]; then ok "rotate_never_deletes_new_copy ($newd)"; else fail "rotate_never_deletes_new_copy ('$newd'; quedan $(all_files "$INFRA/$CLK" | tr '\n' ' '))"; fi
got="$(pattern_files "$INFRA/$CLK")"
if [ "$(printf '%s\n' "$got" | grep -c .)" = 3 ] && ! printf '%s\n' "$got" | grep -q 20990101 && [ ! -e "$INFRA/$CLK/cdda-20990101T000000Z.manifest" ]; then ok "rotate_clock_back_keeps_3_and_drops_oldest_with_manifest"
else fail "rotate_clock_back_keeps_3_and_drops_oldest_with_manifest ($(printf '%s' "$got" | tr '\n' ' '))"; fi
# la copia VERIFICADA mas reciente nunca sale por rotacion (aunque quede fuera de BACKUP_KEEP)
VK="$TB/vk"; mkdir "$INFRA/$VK"
for d in 01 02 03; do printf 'PGDMPx' > "$INFRA/$VK/cdda-202610${d}T000000Z.dump"; printf 'm' > "$INFRA/$VK/cdda-202610${d}T000000Z.manifest"; done
printf 'v' > "$INFRA/$VK/cdda-20261001T000000Z.dump.verified"
expect_run rotate_keep1_ok 0 "OK rotacion" bash "$BK" rotate "$VK" 1
got="$(pattern_files "$INFRA/$VK" | tr '\n' ' ')"
if [ "$got" = "cdda-20261001T000000Z.dump cdda-20261003T000000Z.dump " ] && [ -f "$INFRA/$VK/cdda-20261001T000000Z.dump.verified" ] && [ -f "$INFRA/$VK/cdda-20261001T000000Z.manifest" ]; then ok "rotate_keeps_newest_verified_copy"
else fail "rotate_keeps_newest_verified_copy (quedan $got)"; fi
expect_run backup_keep1_ok 0 "OK volcado" bash "$BK" backup "$DB" "$VK" 1
got="$(pattern_files "$INFRA/$VK")"
if [ "$(printf '%s\n' "$got" | grep -c .)" = 2 ] && printf '%s\n' "$got" | grep -q cdda-20261001T000000Z.dump; then ok "backup_keep1_keeps_new_and_verified ($(printf '%s' "$got" | tr '\n' ' '))"
else fail "backup_keep1_keeps_new_and_verified ($(printf '%s' "$got" | tr '\n' ' '))"; fi

# ==================================================================================================
# 8. argumentos no validos: se rechazan (codigo 2, mensaje) y no se escribe nada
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
expect_run args_lock_wait_text_refused    nz "espera de bloqueos no valida" bash "$BK" backup "$DB" "$TB" "" abc
[ "$RC" = 2 ] || fail "args_lock_wait_text_rc2 (rc=$RC)"
expect_run args_lock_wait_too_small_refused nz "espera de bloqueos no valida" bash "$BK" backup "$DB" "$TB" "" 10
L1="$(listing "$TMPB")"; R1="$(leftover_restore_dbs "$INIT_RESTORE_DBS")"
if [ "$L0" = "$L1" ] && [ "$R0" = "$R1" ]; then ok "args_refused_nothing_written"; else fail "args_refused_nothing_written"; fi

# ==================================================================================================
# 9. fallos del backup: base inexistente; pg_dump que escribe una cabecera valida y sale con 1
#    (docker falso); copia matada a medias (TERM y KILL); temporales huerfanos
# ==================================================================================================
FT="$TB/f"; mkdir "$INFRA/$FT"
L0="$(listing "$INFRA/$FT")"
expect_run backup_missing_db_fails nz "no se ha creado ningun volcado" bash "$BK" backup "cdda_nope_${SFX}" "$FT" ""
L1="$(listing "$INFRA/$FT")"
if [ "$L0" = "$L1" ]; then ok "backup_failure_no_final_no_temp_file"; else fail "backup_failure_no_final_no_temp_file (nuevos: $(comm -13 <(printf '%s\n' "$L0") <(printf '%s\n' "$L1") | tr '\n' ' '))"; fi
# docker falso delante en el PATH: pasa todo al docker real salvo pg_dump, que imprime una cabecera
# PGDMP valida y sale con 1
FAKE="$TMPB/fakebin"; mkdir "$FAKE"
REAL_DOCKER="$(command -v docker)"; REAL_DC="$(command -v docker-compose)"
for pair in "docker|$REAL_DOCKER" "docker-compose|$REAL_DC"; do
  nm="${pair%%|*}"; real="${pair#*|}"
  [ -n "$real" ] || continue
  printf '#!/usr/bin/env bash\ncase "$*" in *pg_dump*) printf '"'"'PGDMP\\001\\016\\000\\004\\010falso'"'"'; exit 1 ;; esac\nexec "%s" "$@"\n' "$real" > "$FAKE/$nm"
  chmod +x "$FAKE/$nm"
done
L0="$(listing "$INFRA/$FT")"
OLDPATH="$PATH"; PATH="$FAKE:$PATH"
expect_run backup_fake_pg_dump_header_then_exit1_fails nz "pg_dump fallo (codigo 1)" bash "$BK" backup "$DB" "$FT" ""
PATH="$OLDPATH"
L1="$(listing "$INFRA/$FT")"
if [ "$L0" = "$L1" ]; then ok "backup_fake_pg_dump_leaves_nothing"; else fail "backup_fake_pg_dump_leaves_nothing (nuevos: $(comm -13 <(printf '%s\n' "$L0") <(printf '%s\n' "$L1") | tr '\n' ' '))"; fi
if [ -n "$SELFCHECK" ]; then
  printf 'x' > "$INFRA/$FT/sc"; L2="$(listing "$INFRA/$FT")"; rm -f "$INFRA/$FT/sc"
  [ "$L0" = "$L2" ] && fail selfcheck_listing_detects_new_file || ok selfcheck_listing_detects_new_file
fi
# matar la copia a medias: en cuanto aparece su temporal (sesion abierta / pg_dump en curso)
kill_case() {  # <nombre> <senal>
  local n="$1" sig="$2" dir="$TB/k$2" bp i=0 fin
  mkdir "$INFRA/$dir"
  bash "$BK" backup "$DB" "$dir" "" > "$TMPB/k$sig.log" 2>&1 &
  bp=$!
  while [ "$i" -lt 400 ]; do
    compgen -G "$INFRA/$dir/.cdda-*.dump.tmp-*" >/dev/null && break
    sleep 0.05; i=$((i + 1))
  done
  kill -s "$sig" "$bp" 2>/dev/null
  wait "$bp" 2>/dev/null
  if wait_quiet; then ok "${n}_no_backup_backend_left"; else fail "${n}_no_backup_backend_left (queda una sesion cdda_backup/pg_dump en $DB)"; fi
  fin="$(all_files "$INFRA/$dir" | grep -E '^cdda-')"
  if [ "$i" -lt 400 ] && [ -z "$fin" ]; then ok "${n}_no_final_named_files"; else fail "${n}_no_final_named_files (i=$i; '$fin'; $(tail -2 "$TMPB/k$sig.log" | tr '\n' ' '))"; fi
}
kill_case backup_killed_term TERM
left="$(all_files "$INFRA/$TB/kTERM")"
[ -z "$left" ] && ok "backup_killed_term_temps_removed_by_trap" || fail "backup_killed_term_temps_removed_by_trap ($left)"
kill_case backup_killed_kill KILL
# temporales huerfanos: los exactos de > 60 min se borran con aviso; los recientes se avisan; los
# parecidos nunca se tocan
OT="$TB/o"; mkdir "$INFRA/$OT"
for f in .cdda-20260101T000000Z.dump.tmp-111 .cdda-20260101T000000Z.manifest.tmp-111 .cdda-x.dump.tmp-1 .cdda-20260101T000000Z.dump.tmp-abc; do
  printf 'x' > "$INFRA/$OT/$f"; touch -d '2 hours ago' "$INFRA/$OT/$f"
done
printf 'x' > "$INFRA/$OT/.cdda-20260101T000001Z.dump.tmp-222"
expect_run backup_with_orphan_temps_ok 0 "OK volcado" bash "$BK" backup "$DB" "$OT" ""
out_has orphan_temp_old_deleted_warned "borrado temporal huerfano de una copia anterior (mas de 60 min): $OT/.cdda-20260101T000000Z.dump.tmp-111"
out_has orphan_temp_young_warned "temporal $OT/.cdda-20260101T000001Z.dump.tmp-222 de hace"
[ ! -e "$INFRA/$OT/.cdda-20260101T000000Z.dump.tmp-111" ] && [ ! -e "$INFRA/$OT/.cdda-20260101T000000Z.manifest.tmp-111" ] && ok "orphan_temp_old_exact_removed" || fail "orphan_temp_old_exact_removed"
[ -f "$INFRA/$OT/.cdda-20260101T000001Z.dump.tmp-222" ] && ok "orphan_temp_young_kept" || fail "orphan_temp_young_kept"
[ -f "$INFRA/$OT/.cdda-x.dump.tmp-1" ] && [ -f "$INFRA/$OT/.cdda-20260101T000000Z.dump.tmp-abc" ] && ok "orphan_temp_lookalikes_untouched" || fail "orphan_temp_lookalikes_untouched"
# los temporales que dejo la copia matada con KILL se avisan en la siguiente copia de ese directorio
kt="$(all_files "$INFRA/$TB/kKILL" | grep -E '^\.cdda-' | head -1)"
if [ -n "$kt" ]; then
  expect_run backup_after_kill_warns_orphan 0 "AVISO: temporal $TB/kKILL/$kt" bash "$BK" backup "$DB" "$TB/kKILL" ""
else echo "INFO backup_after_kill_warns_orphan: la copia matada con KILL no dejo temporales"; fi

# ==================================================================================================
# 9b. espera de bloqueos ACOTADA: un DDL (LOCK ... ACCESS EXCLUSIVE) que llega cuando la sesion de la
#     instantanea ya tiene sus ACCESS SHARE y antes que pg_dump: DDL espera a la sesion, pg_dump espera
#     tras el DDL, la sesion espera a bash (PostgreSQL no ve el interbloqueo). Con --lock-wait-timeout
#     el backup FALLA, libera la sesion y el DDL avanza. Base de usar y tirar $SCRL con el esquema de
#     cdda_test (sin datos); espera de prueba corta (4.o argumento del script: 3000 ms).
# ==================================================================================================
SCRL="${SCR}_l"; LT="$TB/l"; mkdir "$INFRA/$LT"
DDL_APP="bt_ddl_${SFX}"
if osql postgres "create database $SCRL" && osql postgres "revoke all on database $SCRL from public" \
   && "${COMPOSE[@]}" exec -T postgres sh -c 'pg_dump -s -U "$POSTGRES_USER" -d "$1" | psql -X -q -v ON_ERROR_STOP=1 -U "$POSTGRES_USER" -d "$2" >/dev/null' _ "$DB" "$SCRL" 2>/dev/null; then
  ok "lockwait_scratch_db_with_schema"
  # sesion DDL: espera (max 30 s, cada 10 ms) a que la sesion cdda_backup tenga su ACCESS SHARE sobre
  # characters en $SCRL y entonces pide ACCESS EXCLUSIVE (con su propio lock_timeout de 90 s)
  DDLSQL="do \$d\$ declare i int := 0; begin while not exists (select 1 from pg_locks l join pg_stat_activity a on a.pid = l.pid where a.application_name = 'cdda_backup' and a.datname = '$SCRL' and l.relation = 'public.characters'::regclass and l.granted) and i < 3000 loop perform pg_sleep(0.01); perform pg_stat_clear_snapshot(); i := i + 1; end loop; if i >= 3000 then raise exception 'la sesion de backup no aparecio'; end if; set local lock_timeout = '90s'; lock table public.characters in access exclusive mode; end \$d\$"
  ( "${COMPOSE[@]}" exec -T postgres sh -c 'PGAPPNAME="$3" exec psql -X -q -v ON_ERROR_STOP=1 -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$SCRL" "$DDLSQL" "$DDL_APP" > "$TMPB/ddl.log" 2>&1; echo "rc=$?" >> "$TMPB/ddl.log" ) &
  DDLP=$!
  sleep 1
  t0="$(date +%s)"
  bash "$BK" backup "$SCRL" "$LT" "" 3000 > "$TMPB/lock.log" 2>&1 &
  LBP=$!
  # espera ACOTADA: si el backup no termina en 45 s se considera colgado (el sabotaje sin timeout)
  i=0; while kill -0 "$LBP" 2>/dev/null && [ "$i" -lt 150 ]; do sleep 0.3; i=$((i + 1)); done
  if kill -0 "$LBP" 2>/dev/null; then
    fail "lockwait_backup_fails_instead_of_hanging (sigue esperando tras 45 s: se desbloquea terminando el DDL)"
    osql postgres "select pg_terminate_backend(pid) from pg_stat_activity where application_name = '$DDL_APP'"
    wait "$LBP" 2>/dev/null; LRC=0
  else
    wait "$LBP"; LRC=$?
    el=$(( $(date +%s) - t0 ))
    if [ "$LRC" -ne 0 ] && grep -q "pg_dump fallo" "$TMPB/lock.log" && grep -q "no se ha creado ningun volcado" "$TMPB/lock.log"; then ok "lockwait_backup_fails_instead_of_hanging (rc=$LRC en ${el} s)"
    else fail "lockwait_backup_fails_instead_of_hanging (rc=$LRC: $(tail -2 "$TMPB/lock.log" | tr '\n' ' '))"; fi
    grep -q "bloqueo" "$TMPB/lock.log" && ok "lockwait_message_mentions_lock" || fail "lockwait_message_mentions_lock ($(tail -1 "$TMPB/lock.log"))"
  fi
  wait "$DDLP" 2>/dev/null
  if grep -q '^rc=0$' "$TMPB/ddl.log"; then ok "lockwait_ddl_proceeds_after_backup_fails"; else fail "lockwait_ddl_proceeds_after_backup_fails ($(tr '\n' ' ' < "$TMPB/ddl.log" | cut -c1-160))"; fi
  if wait_quiet_db "$SCRL"; then ok "lockwait_no_backup_backend_left"; else fail "lockwait_no_backup_backend_left"; fi
  fin="$(all_files "$INFRA/$LT" | grep -E '^(cdda-|\.cdda-)')"
  [ -z "$fin" ] && ok "lockwait_no_files_left" || fail "lockwait_no_files_left ($fin)"
else fail "lockwait_scratch_db_with_schema: $(short_err)"; fi

# ==================================================================================================
# 10. guarda de migrate-down: solo un volcado reciente CON manifiesto y .verified que coinciden
#     (solo contra la base de usar y tirar $SCR: nunca un migrate-down real)
# ==================================================================================================
G="$TB/g"; mkdir "$INFRA/$G"
GD="$INFRA/$G/${DUMP##*/}"; GM="${GD%.dump}.manifest"; GV="$GD.verified"
# conjunto VALIDO para la base de la guarda ($SCR): el volcado real de la seccion 1, su manifiesto con
# "database $SCR" y "created" de ahora, y el .verified con el formato exacto de restore-test (seccion 2)
# recalculado. Cada negativa parte de este conjunto y rompe UNA sola regla (las que cambian el volcado
# o el manifiesto ANTES de firmar vuelven a firmar, para que solo la regla probada pueda rechazarlas).
g_sign() { printf '%s  %s\n%s  %s\n' "$(sha_of "$GD")" "${GD##*/}" "$(sha_of "$GM")" "${GM##*/}" > "$GV"; }
g_reset() {
  rm -f "$INFRA/$G"/*; cp "$TMPB/keep-dump.bin" "$GD"
  sed -e "s/^database .*/database $SCR/" -e "s/^created .*/created $(date -u +%Y-%m-%dT%H:%M:%SZ)/" "$TMPB/keep-man.bin" > "$GM"
  g_sign
}
guard_refuses() {  # <nombre> <motivo esperado>
  expect_run "$1" nz "No se ha tocado nada" bash "$GUARD" "$SCR" yes "$G"
  out_has "${1}_reason" "$2"
}
if ! has_pgdmp "$TMPB/keep-dump.bin" || [ ! -f "$TMPB/keep-ver.bin" ]; then
  fail "guard_section (no hay volcado verificado de las secciones 1-2: no se prueba la guarda)"
elif osql postgres "create database $SCR" && osql postgres "revoke all on database $SCR from public" \
   && osql "$SCR" "create table characters (id int); insert into characters values (1);"; then
  ok "scratch_db_with_character"
  g_reset
  expect_run guard_accepts_verified_fresh_dump 0 "${DUMP##*/}" bash "$GUARD" "$SCR" yes "$G"
  g_reset; rm -f "$GV"
  guard_refuses guard_refuses_missing_verified "falta ${GV##*/}"
  # .verified de OTRO volcado (nombres de otra copia, hashes de esta: solo cambia a quien se refiere);
  # se construye aqui para no depender de la seccion 3
  g_reset; printf '%s  %s\n%s  %s\n' "$(sha_of "$GD")" cdda-20000101T000000Z.dump "$(sha_of "$GM")" cdda-20000101T000000Z.manifest > "$GV"
  guard_refuses guard_refuses_verified_of_other_dump "es de otro volcado"
  g_reset; printf '%064d  %s\n%064d  %s\n' 0 "${GD##*/}" 0 "${GM##*/}" > "$GV"
  guard_refuses guard_refuses_wrong_verified_content "cambio o se trunco despues"
  g_reset; head -c $(( $(wc -c < "$GD") - 100 )) "$TMPB/keep-dump.bin" > "$GD"
  guard_refuses guard_refuses_truncated_after_verify "cambio o se trunco despues"
  g_reset; rm -f "$GM"
  guard_refuses guard_refuses_missing_manifest "falta el manifiesto"
  g_reset; sed -i 's/^table characters \([0-9]*\) /table characters 999\1 /' "$GM"
  guard_refuses guard_refuses_modified_manifest "el manifiesto cambio"
  g_reset; touch -d '2 hours ago' "$GD"
  guard_refuses guard_refuses_old_verified_dump "no hay ningun archivo"
  g_reset; touch -d '2 hours' "$GD"
  guard_refuses guard_refuses_future_verified_dump "no hay ningun archivo"
  # contenido sin cabecera PGDMP pero con manifiesto y .verified que SI coinciden
  g_reset; printf 'esto no es un volcado de pg_dump, pero esta firmado\n' > "$GD"; g_sign
  guard_refuses guard_refuses_non_pgdmp_with_valid_set "no hay ningun archivo"
  # manifiesto de otra base (firmado)
  g_reset; sed -i "s/^database .*/database cdda_otra/" "$GM"; g_sign
  guard_refuses guard_refuses_manifest_of_other_database "es de la base cdda_otra"
  # manifiesto creado hace 2 h aunque el volcado tenga mtime reciente (firmado)
  g_reset; sed -i "s/^created .*/created $(date -u -d '2 hours ago' +%Y-%m-%dT%H:%M:%SZ)/" "$GM"; g_sign
  guard_refuses guard_refuses_manifest_created_too_old "fecha de creacion"
  g_reset; sed -i "s/^created .*/created $(date -u -d '2 hours' +%Y-%m-%dT%H:%M:%SZ)/" "$GM"; g_sign
  guard_refuses guard_refuses_manifest_created_in_future "fecha de creacion"
  g_reset
  expect_run guard_refuses_verified_without_force nz "No se ha tocado nada" bash "$GUARD" "$SCR" "" "$G"
  if [ -n "$SELFCHECK" ]; then
    g_reset; rm -f "$GV"
    run bash "$GUARD" "$SCR" yes "$G"
    if matches nz "es de otro volcado"; then fail selfcheck_guard_reason_checker; else ok selfcheck_guard_reason_checker; fi
  fi
else fail "scratch_db_with_character: $(short_err)"; fi

# ==================================================================================================
# final: el infra/backups/ real no cambio
# ==================================================================================================
if [ "$(listing "$INFRA/backups")" = "$REAL_BEFORE" ]; then ok "real_backups_dir_untouched"; else fail "real_backups_dir_untouched"; fi
cleanup || FAILS=$((FAILS+1))
if [ "$FAILS" -ne 0 ]; then echo "RESULTADO: $FAILS comprobaciones FAIL"; exit 1; fi
echo "RESULTADO: todo OK"
