#!/usr/bin/env bash
# Copias de seguridad de PostgreSQL (I3, Task 4). Lo llaman "make backup" y "make restore-test"
# (el make de MSYS2 no pasa variables de entorno a las recetas: todo llega como argumento).
#
#   bash db/backup.sh backup       [base] [dir] [keep]   pg_dump -Fc + rotacion
#   bash db/backup.sh rotate       [dir] [keep]          solo la rotacion
#   bash db/backup.sh restore-test [base] [dir] [archivo] restaura en una base temporal y compara
#
#   base     por defecto cdda; ^[a-z][a-z0-9_]{0,62}$
#   dir      por defecto backups; ruta RELATIVA a infra/ (letras, digitos, '.', '_', '-', '/'),
#            sin componentes '..' ni rutas absolutas (la misma regla que BACKUP_DIR en la guarda)
#   keep     por defecto 7; entero 1-365: volcados cdda-AAAAMMDDTHHMMSSZ.dump que se conservan
#   archivo  (restore-test) volcado concreto, ruta relativa a infra/ con la misma regla, *.dump;
#            vacio = el mas reciente de dir (por la marca UTC del nombre)
# Salida: 0 bien; 2 argumentos no validos (no se ha tocado nada); 1 fallo (mensaje en espanol).
#
# Seguridad:
#   - pg_dump y pg_restore corren DENTRO del contenedor postgres como el PROPIETARIO
#     (POSTGRES_USER, socket local): ninguna contrasena pasa por la linea de comandos ni se imprime;
#     nunca se usan los roles restringidos (no pueden leerlo todo).
#   - backup escribe a un temporal oculto en el MISMO directorio (.cdda-<ts>.dump.tmp-<pid>) con
#     umask 077 y solo lo renombra al nombre final si pg_dump salio con 0 y el archivo no esta
#     vacio y empieza por la cabecera PGDMP de pg_dump -Fc; si no, lo borra (trap, tambien INT/TERM).
#   - la rotacion solo considera archivos regulares con el nombre EXACTO
#     cdda-AAAAMMDDTHHMMSSZ.dump; nada mas del directorio se borra nunca.
#   - restore-test crea cdda_restore_check_<hex>, restaura con pg_restore --exit-on-error
#     --single-transaction y la BORRA siempre al salir (trap EXIT, tambien en fallo e INT/TERM).
#     Nunca escribe en la base de origen.
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi

NAME_RE='^cdda-[0-9]{8}T[0-9]{6}Z\.dump$'
DB_RE='^[a-z][a-z0-9_]{0,62}$'
PATH_RE='^[A-Za-z0-9._-][A-Za-z0-9._/-]*$'
ROLES_HINT="Si el volcado se restaura en OTRO cluster, los roles cdda_gateway y cdda_engine deben existir antes (make roles) o hay que restaurar con pg_restore --no-acl (sin permisos; luego make roles)."

usage() {
  echo "uso: backup.sh backup [base] [dir] [keep] | rotate [dir] [keep] | restore-test [base] [dir] [archivo]" >&2
  exit 2
}
bad() { echo "ERROR: $1" >&2; echo "No se ha tocado nada." >&2; exit 2; }
die() { echo "ERROR: $1" >&2; exit 1; }

check_db()   { [[ "$1" =~ $DB_RE ]] || bad "nombre de base no valido (use solo a-z, 0-9 y '_', empezando por letra, hasta 63)."; }
check_dir()  {
  if ! [[ "$1" =~ $PATH_RE ]] || [[ "/$1/" == *"/../"* ]]; then
    bad "BACKUP_DIR no valido: debe ser una ruta relativa dentro de infra/ (letras, digitos, '.', '_', '-', '/'; sin '..' ni ruta absoluta)."
  fi
}
check_keep() {
  if ! [[ "$1" =~ ^[1-9][0-9]{0,2}$ ]] || [ "$1" -gt 365 ]; then
    bad "BACKUP_KEEP no valido: debe ser un entero entre 1 y 365."
  fi
}
check_file() {
  if ! [[ "$1" =~ $PATH_RE ]] || [[ "/$1/" == *"/../"* ]] || [[ "$1" != *.dump ]]; then
    bad "BACKUP_FILE no valido: debe ser una ruta relativa dentro de infra/ terminada en .dump (letras, digitos, '.', '_', '-', '/'; sin '..' ni ruta absoluta)."
  fi
}
is_pgdmp() { [ -f "$1" ] && [ -s "$1" ] && [ "$(head -c 5 "$1" 2>/dev/null)" = "PGDMP" ]; }

# volcados con el nombre exacto en $1, del mas nuevo al mas viejo (la marca UTC del nombre ordena)
list_dumps() {
  local f b
  for f in "$1"/cdda-*.dump; do
    b="${f##*/}"
    [[ "$b" =~ $NAME_RE ]] && [ -f "$f" ] && [ ! -L "$f" ] && printf '%s\n' "$b"
  done | LC_ALL=C sort -r
}

# consulta como propietario: salida (sin \r) en $QV; devuelve el codigo de psql
qv() {
  local out rc
  out="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>/dev/null)"; rc=$?
  QV="${out//$'\r'/}"
  return $rc
}

do_rotate() {  # <dir> <keep>
  local dir="$1" keep="$2" b i=0 del=0 total
  local -a files
  mapfile -t files < <(list_dumps "$dir")
  total=${#files[@]}
  for b in "${files[@]}"; do
    i=$((i + 1))
    [ "$i" -le "$keep" ] && continue
    if rm -f -- "$dir/$b"; then echo "rotacion: borrado $dir/$b"; del=$((del + 1))
    else die "rotacion: no se pudo borrar $dir/$b"; fi
  done
  echo "OK rotacion: $((total - del)) de $total volcados cdda-AAAAMMDDTHHMMSSZ.dump conservados en $dir (BACKUP_KEEP=$keep); ningun otro archivo se toca"
}

do_backup() {  # <base> <dir> <keep>
  local db="$1" dir="$2" keep="$3" ts final rc size
  mkdir -p -- "$dir" || die "no se pudo crear el directorio $dir"
  ts="$(date -u +%Y%m%dT%H%M%SZ)"
  final="$dir/cdda-$ts.dump"
  [ -e "$final" ] && die "ya existe $final (dos copias en el mismo segundo): repita dentro de un segundo."
  TMP="$dir/.cdda-$ts.dump.tmp-$$"
  trap 'rm -f -- "$TMP"' EXIT
  trap 'exit 130' INT TERM
  umask 077
  # pg_dump en formato personalizado (-Fc, comprimido) dentro del contenedor, como el propietario
  # por el socket local; la salida binaria llega por stdout al temporal del host
  "${COMPOSE[@]}" exec -T postgres sh -c 'exec pg_dump -Fc -U "$POSTGRES_USER" -d "$1"' _ "$db" > "$TMP"
  rc=$?
  if [ "$rc" -ne 0 ]; then
    die "pg_dump fallo (codigo $rc) con la base $db: no se ha creado ningun volcado."
  fi
  if ! is_pgdmp "$TMP"; then
    die "el volcado de $db esta vacio o no empieza por la cabecera PGDMP de pg_dump -Fc: no se ha creado ningun volcado."
  fi
  chmod 600 "$TMP"
  mv -f -- "$TMP" "$final" || die "no se pudo renombrar el volcado a $final"
  size="$(wc -c < "$final" | tr -d ' ')"
  echo "OK volcado $final ($size bytes; base $db; pg_dump -Fc como propietario)"
  do_rotate "$dir" "$keep"
}

RDB=""
drop_rdb() {  # trap EXIT de restore-test: la base temporal se borra SIEMPRE
  local rc=$?
  trap - EXIT
  if [ -n "$RDB" ]; then
    qv postgres "drop database if exists $RDB with (force)"
    qv postgres "select count(*) from pg_database where datname = '$RDB'"
    if [ "$QV" = "0" ]; then echo "INFO base temporal $RDB borrada"
    else echo "ERROR: no se pudo borrar la base temporal $RDB: borrela a mano (drop database $RDB with (force))." >&2; rc=1; fi
  fi
  exit "$rc"
}

do_restore_test() {  # <base> <dir> <archivo|"">
  local db="$1" dir="$2" f="$3" rc t tables_src tables_dst sq dq line name cnt hash dcnt dhash diffs=0 ntab=0
  local REQUIRED="accounts audit_log characters schema_migrations sessions world_clock worlds"
  if [ -z "$f" ]; then
    [ -d "$dir" ] || die "no existe el directorio de volcados $dir (make backup lo crea)."
    f="$(list_dumps "$dir" | head -1)"
    [ -n "$f" ] || die "no hay ningun volcado cdda-AAAAMMDDTHHMMSSZ.dump en $dir (haga antes make backup)."
    f="$dir/$f"
  fi
  [ -f "$f" ] || die "no existe el volcado $f"
  is_pgdmp "$f" || die "$f esta vacio o no empieza por la cabecera PGDMP de pg_dump -Fc: no es un volcado restaurable."
  qv "$db" "select 1" && [ "$QV" = "1" ] || die "no se pudo consultar la base de origen $db (pila parada o base inexistente?)."

  RDB="cdda_restore_check_$(od -An -N4 -tx1 /dev/urandom | tr -d ' \n')"
  [[ "$RDB" =~ ^cdda_restore_check_[0-9a-f]{8}$ ]] || die "no se pudo generar el nombre de la base temporal"
  trap drop_rdb EXIT
  trap 'exit 130' INT TERM
  echo "INFO volcado: $f"
  echo "INFO base temporal: $RDB (se borra al terminar)"
  qv postgres "create database $RDB" || die "no se pudo crear la base temporal $RDB"
  qv postgres "revoke all on database $RDB from public" || die "no se pudo restringir la base temporal $RDB"

  "${COMPOSE[@]}" exec -T postgres sh -c 'exec pg_restore --exit-on-error --single-transaction -U "$POSTGRES_USER" -d "$1"' _ "$RDB" < "$f"
  rc=$?
  if [ "$rc" -ne 0 ]; then
    die "pg_restore fallo (codigo $rc): el volcado $f NO se puede restaurar (truncado, corrupto o de otra version). $ROLES_HINT"
  fi
  echo "OK pg_restore de $f en $RDB"

  # --- tablas: el MISMO conjunto en origen y copia, y las conocidas presentes -------------------
  sq="select coalesce(string_agg(tablename, ' ' order by tablename collate \"C\"), '') from pg_tables where schemaname = 'public'"
  qv "$db" "$sq" || die "no se pudo listar las tablas de $db"; tables_src="$QV"
  qv "$RDB" "$sq" || die "no se pudo listar las tablas de $RDB"; tables_dst="$QV"
  for t in $REQUIRED; do
    case " $tables_src " in *" $t "*) ;; *) die "la base de origen $db no tiene la tabla $t: no es una base del esquema cdda." ;; esac
  done
  for t in $tables_src; do [[ "$t" =~ ^[a-z_][a-z0-9_]{0,62}$ ]] || die "nombre de tabla inesperado en $db: $t"; done
  if [ "$tables_src" != "$tables_dst" ]; then
    echo "DIFERENCIA tablas: origen [$tables_src] / restaurada [$tables_dst]"
    die "la copia restaurada NO tiene las mismas tablas que $db: el volcado esta incompleto."
  fi

  # --- filas y hash del contenido de CADA tabla (filas como texto, ordenadas en bytes) ----------
  sq=""
  for t in $tables_src; do
    [ -n "$sq" ] && sq="$sq union all "
    sq="${sq}select '$t'||' '||count(*)||' '||coalesce(md5(string_agg(x.r, chr(10) order by x.r collate \"C\")), '-') from (select t::text as r from public.$t t) x"
  done
  qv "$db" "$sq" || die "no se pudo calcular filas/hash en $db"; local src_rows="$QV"
  qv "$RDB" "$sq" || die "no se pudo calcular filas/hash en $RDB"; local dst_rows="$QV"
  while read -r name cnt hash; do
    [ -n "$name" ] || continue
    ntab=$((ntab + 1))
    line="$(printf '%s\n' "$dst_rows" | awk -v n="$name" '$1 == n { print $2 " " $3 }')"
    dcnt="${line%% *}"; dhash="${line#* }"
    if [ -z "$line" ]; then
      echo "DIFERENCIA tabla $name: no existe en la copia restaurada"; diffs=$((diffs + 1))
    elif [ "$cnt" != "$dcnt" ]; then
      echo "DIFERENCIA tabla $name filas=$cnt origen / $dcnt restaurada"; diffs=$((diffs + 1))
    elif [ "$hash" != "$dhash" ]; then
      echo "DIFERENCIA tabla $name filas=$cnt origen / $dcnt restaurada (filas iguales, contenido distinto)"; diffs=$((diffs + 1))
    else
      echo "OK tabla $name filas=$cnt md5=${hash:0:12}"
    fi
  done <<< "$src_rows"
  [ "$ntab" -ge 7 ] || { echo "DIFERENCIA: solo se compararon $ntab tablas"; diffs=$((diffs + 1)); }

  # --- version de las migraciones ---------------------------------------------------------------
  sq="select version||'/'||dirty from schema_migrations"
  qv "$db" "$sq" || die "no se pudo leer schema_migrations de $db"; local vs="$QV"
  qv "$RDB" "$sq" || die "no se pudo leer schema_migrations de $RDB"; local vd="$QV"
  if [ -n "$vs" ] && [ "$vs" = "$vd" ]; then echo "OK migraciones version $vs (origen = restaurada)"
  else echo "DIFERENCIA migraciones: origen '$vs' / restaurada '$vd'"; diffs=$((diffs + 1)); fi

  # --- restricciones (CHECK de 000003 incluidas), indices y columnas -----------------------------
  local cq iq colq csrc cdst isrc idst cols cold nchk nidx
  cq="select count(*) filter (where contype = 'c')||' '||md5(coalesce(string_agg(conrelid::regclass::text||'.'||conname||':'||contype::text||':'||pg_get_constraintdef(c.oid), chr(10) order by conrelid::regclass::text collate \"C\", conname collate \"C\"), '')) from pg_constraint c join pg_namespace n on n.oid = c.connamespace where n.nspname = 'public'"
  iq="select count(*)||' '||md5(coalesce(string_agg(indexname||'='||indexdef, chr(10) order by indexname collate \"C\"), '')) from pg_indexes where schemaname = 'public'"
  colq="select md5(coalesce(string_agg(table_name||'.'||column_name||':'||data_type||':'||is_nullable||':'||coalesce(column_default, ''), chr(10) order by table_name collate \"C\", column_name collate \"C\"), '')) from information_schema.columns where table_schema = 'public'"
  qv "$db" "$cq" && csrc="$QV" && qv "$RDB" "$cq" && cdst="$QV" \
    && qv "$db" "$iq" && isrc="$QV" && qv "$RDB" "$iq" && idst="$QV" \
    && qv "$db" "$colq" && cols="$QV" && qv "$RDB" "$colq" && cold="$QV" \
    || die "no se pudo leer el catalogo (restricciones/indices/columnas)"
  nchk="${csrc%% *}"; nidx="${isrc%% *}"
  if [ "$csrc" = "$cdst" ] && [ "$isrc" = "$idst" ] && [ "$cols" = "$cold" ]; then
    echo "OK restricciones e indices iguales ($nchk CHECK, $nidx indices, mismas columnas; definiciones comparadas por hash)"
  else
    [ "$csrc" = "$cdst" ] || echo "DIFERENCIA restricciones: origen [$csrc] / restaurada [$cdst] (num. CHECK y hash de definiciones)"
    [ "$isrc" = "$idst" ] || echo "DIFERENCIA indices: origen [$isrc] / restaurada [$idst] (num. indices y hash de definiciones)"
    [ "$cols" = "$cold" ] || echo "DIFERENCIA columnas: el hash de nombres/tipos/defectos no coincide"
    diffs=$((diffs + 1))
  fi

  # --- permisos de los roles (los GRANT del volcado) ---------------------------------------------
  qv postgres "select count(*) from pg_roles where rolname in ('cdda_gateway','cdda_engine')" || die "no se pudo consultar pg_roles"
  if [ "$QV" = "2" ]; then
    local aq as ad pq ps pd
    # ACL efectivas: un NULL (por defecto) se sustituye por acldefault() y los elementos se ordenan
    # (pg_dump omite un ACL igual al del propietario, p. ej. schema_migrations tras roles.sql, y el
    # orden de los aclitem depende del orden de los GRANT)
    aq="select md5(coalesce(string_agg(x, chr(10) order by x collate \"C\"), '')) from (
          select 'rel '||c.relname||' '||(select string_agg(e::text, ',' order by e::text collate \"C\") from unnest(coalesce(c.relacl, acldefault(case when c.relkind = 'S' then 's' else 'r' end::\"char\", c.relowner))) e) x from pg_class c join pg_namespace n on n.oid = c.relnamespace where n.nspname = 'public' and c.relkind in ('r','S','v')
          union all select 'col '||c.relname||'.'||a.attname||' '||(select string_agg(e::text, ',' order by e::text collate \"C\") from unnest(a.attacl) e) from pg_attribute a join pg_class c on c.oid = a.attrelid join pg_namespace n on n.oid = c.relnamespace where n.nspname = 'public' and a.attacl is not null
          union all select 'nsp '||(select string_agg(e::text, ',' order by e::text collate \"C\") from unnest(coalesce(nspacl, acldefault('n', nspowner))) e) from pg_namespace where nspname = 'public') s"
    # el UPDATE del motor en characters es POR COLUMNAS (Task 8a): has_column_privilege, no de tabla
    pq="select has_table_privilege('cdda_gateway','public.characters','SELECT')||','||has_table_privilege('cdda_gateway','public.characters','INSERT')||','||has_column_privilege('cdda_engine','public.characters','data','UPDATE')||','||has_column_privilege('cdda_engine','public.characters','account_id','UPDATE')||','||has_column_privilege('cdda_engine','public.accounts','password_hash','SELECT')"
    qv "$db" "$aq" && as="$QV" && qv "$RDB" "$aq" && ad="$QV" && qv "$db" "$pq" && ps="$QV" && qv "$RDB" "$pq" && pd="$QV" \
      || die "no se pudo comparar los permisos"
    if [ "$as" = "$ad" ] && [ "$ps" = "$pd" ]; then
      echo "OK permisos de los roles restaurados (ACL de tablas, columnas y esquema iguales; cdda_gateway SELECT/INSERT characters, cdda_engine UPDATE characters.data/.account_id / SELECT password_hash = $pd)"
    else
      echo "DIFERENCIA permisos: ACL o has_table_privilege distintos (origen $ps / restaurada $pd)"; diffs=$((diffs + 1))
    fi
  else
    echo "AVISO: los roles cdda_gateway/cdda_engine no existen en este cluster: no se comprueban los permisos. $ROLES_HINT"
  fi

  if [ "$diffs" -ne 0 ]; then
    die "la copia restaurada NO coincide con la base $db ($diffs diferencia(s)). Si $db recibio escrituras despues del volcado, repita make backup y make restore-test con la base en reposo; si no, el volcado no es fiel."
  fi
  echo "RESTORE OK: $f restaurado en $RDB y comparado con $db ($ntab tablas con filas y hash iguales, migraciones, restricciones, indices y permisos)"
}

mode="${1-}"; [ $# -gt 0 ] && shift
case "$mode" in
  backup)
    db="${1:-cdda}"; dir="${2:-backups}"; keep="${3:-7}"
    check_db "$db"; check_dir "$dir"; check_keep "$keep"
    do_backup "$db" "$dir" "$keep" ;;
  rotate)
    dir="${1:-backups}"; keep="${2:-7}"
    check_dir "$dir"; check_keep "$keep"
    [ -d "$dir" ] || die "no existe el directorio de volcados $dir"
    do_rotate "$dir" "$keep" ;;
  restore-test)
    db="${1:-cdda}"; dir="${2:-backups}"; file="${3-}"
    check_db "$db"; check_dir "$dir"; [ -n "$file" ] && check_file "$file"
    do_restore_test "$db" "$dir" "$file" ;;
  *) usage ;;
esac
