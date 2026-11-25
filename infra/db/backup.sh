#!/usr/bin/env bash
# Copias de seguridad de PostgreSQL (I3, Tasks 4 y 4b). Lo llaman "make backup" y "make restore-test"
# (el make de MSYS2 no pasa variables de entorno a las recetas: todo llega como argumento).
#
#   bash db/backup.sh backup       [base] [dir] [keep] [espera_bloqueos_ms]
#                                                         pg_dump -Fc + manifiesto + rotacion; la espera
#                                                         maxima de bloqueos (1000-600000, por defecto
#                                                         60000) acota pg_dump y la sesion (las pruebas
#                                                         usan una corta)
#   bash db/backup.sh rotate       [dir] [keep]          solo la rotacion
#   bash db/backup.sh restore-test [base] [dir] [archivo] restaura en una base temporal y compara
#                                                         con el MANIFIESTO del volcado
#
#   base     por defecto cdda; ^[a-z][a-z0-9_]{0,62}$
#   dir      por defecto backups; ruta RELATIVA a infra/ (letras, digitos, '.', '_', '-', '/'),
#            sin componentes '..' ni rutas absolutas (la misma regla que BACKUP_DIR en la guarda)
#   keep     por defecto 7; entero 1-365: volcados cdda-AAAAMMDDTHHMMSSZ.dump que se conservan
#   archivo  (restore-test) volcado concreto, ruta relativa a infra/ con la misma regla, *.dump;
#            vacio = el mas reciente de dir (por la marca UTC del nombre)
# Salida: 0 bien; 2 argumentos no validos (no se ha tocado nada); 1 fallo (mensaje en espanol).
#
# Archivos de una copia (mismo directorio, misma marca UTC):
#   cdda-<ts>.dump           pg_dump -Fc
#   cdda-<ts>.manifest       recuentos y hashes por tabla, hashes del catalogo y valores de las
#                            secuencias, calculados en la MISMA instantanea que el volcado
#   cdda-<ts>.dump.verified  sha256 del volcado y del manifiesto; SOLO lo escribe un restore-test
#                            que termino en RESTORE OK (lo exige la guarda de migrate-down)
#
# Instantanea (Task 4b): backup abre UNA sesion psql (coproceso de bash sobre un unico
# "docker compose exec -T", sin credenciales en argv: propietario por el socket local del
# contenedor), hace BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY + pg_export_snapshot(), calcula
# el manifiesto en esa transaccion y, con la sesion todavia abierta, corre pg_dump --snapshot=<id>.
# Volcado y manifiesto describen el MISMO estado aunque el gateway o el motor escriban a la vez.
# Las secuencias no son transaccionales: se leen ANTES y DESPUES de pg_dump y el manifiesto guarda
# ese intervalo (pg_dump las lee entre medias); restore-test exige que el valor restaurado caiga
# dentro (con la base en reposo los dos extremos son iguales).
#
# Seguridad:
#   - pg_dump, pg_restore y psql corren DENTRO del contenedor postgres como el PROPIETARIO
#     (POSTGRES_USER, socket local): ninguna contrasena pasa por la linea de comandos ni se imprime.
#   - backup escribe a temporales ocultos en el MISMO directorio (.cdda-<ts>.dump.tmp-<pid> y
#     .cdda-<ts>.manifest.tmp-<pid>) con umask 077 y chmod 600; los publica con mv -n (primero el
#     manifiesto, despues el volcado: el volcado es el punto de confirmacion) solo si pg_dump salio
#     con 0, el archivo empieza por PGDMP y el manifiesto esta completo. Si algo falla (tambien
#     INT/TERM) el trap borra los temporales y un manifiesto ya publicado sin su volcado.
#   - la rotacion solo considera nombres EXACTOS; nunca borra la copia recien creada; borra cada
#     volcado junto a sus companeros (.manifest, .dump.verified) y los companeros huerfanos.
#   - restore-test crea cdda_restore_check_<hex>, restaura con pg_restore --exit-on-error
#     --single-transaction y la BORRA siempre al salir. Nunca escribe en la base de origen.
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi

NAME_RE='^cdda-[0-9]{8}T[0-9]{6}Z\.dump$'
COMP_RE='^cdda-[0-9]{8}T[0-9]{6}Z\.(manifest|dump\.verified)$'
TMP_RE='^\.cdda-[0-9]{8}T[0-9]{6}Z\.(dump|manifest|dump\.verified)\.tmp-[0-9]+$'
DB_RE='^[a-z][a-z0-9_]{0,62}$'
PATH_RE='^[A-Za-z0-9._-][A-Za-z0-9._/-]*$'
MANIFEST_HDR='# cdda-backup-manifest v1'
REQUIRED_TABLES="accounts audit_log characters schema_migrations sessions world_clock worlds"
SESSION_TIMEOUT=600      # segundos maximos de espera de una respuesta de la sesion psql
ORPHAN_TMP_AGE=3600      # temporales huerfanos: se borran con mas de 60 min
ORPHAN_COMP_AGE=120      # companeros sin volcado: se borran con mas de 2 min
ROLES_HINT="Si el volcado se restaura en OTRO cluster, los roles cdda_gateway y cdda_engine deben existir antes (make roles) o hay que restaurar con pg_restore --no-acl (sin permisos; luego make roles)."

usage() {
  echo "uso: backup.sh backup [base] [dir] [keep] [espera_bloqueos_ms] | rotate [dir] [keep] | restore-test [base] [dir] [archivo]" >&2
  exit 2
}
bad() { echo "ERROR: $1" >&2; echo "No se ha tocado nada." >&2; exit 2; }
die() { echo "ERROR: $1" >&2; exit 1; }
bdie() { die "$1: no se ha creado ningun volcado."; }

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

# sha256 en el ANFITRION (sha256sum o, si falta, openssl); vacio y codigo 1 si no se puede
sha256_of() {
  local h=""
  if command -v sha256sum >/dev/null 2>&1; then h="$(sha256sum < "$1" 2>/dev/null)"
  elif command -v openssl >/dev/null 2>&1; then h="$(openssl dgst -sha256 -r < "$1" 2>/dev/null)"; fi
  h="${h%% *}"; h="${h#\\}"
  [[ "$h" =~ ^[0-9a-f]{64}$ ]] || return 1
  printf '%s' "$h"
}
age_of() {  # segundos desde la ultima modificacion de $1 (codigo 1 si no se puede)
  local m
  m="$(date -r "$1" +%s 2>/dev/null)" || return 1
  printf '%s' $(( $(date +%s) - m ))
}

# volcados con el nombre exacto en $1, del mas nuevo al mas viejo (la marca UTC del nombre ordena)
list_dumps() {
  local f b
  for f in "$1"/cdda-*.dump; do
    b="${f##*/}"
    [[ "$b" =~ $NAME_RE ]] && [ -f "$f" ] && [ ! -L "$f" ] && printf '%s\n' "$b"
  done | LC_ALL=C sort -r
}

# --- limpieza unica (trap EXIT; tambien en fallo e INT/TERM) ---------------------------------------
TMP=""; TMPM=""; TMPV=""; FINALM_UNDO=""; FINAL_DUMP=""; RDB=""; QERRF=""; SW=""; SR=""; SESS_PID=""
on_exit() {
  local rc=$?
  trap - EXIT
  [ -n "$SESS_PID" ] && close_session
  [ -n "$TMP" ] && rm -f -- "$TMP"
  [ -n "$TMPM" ] && rm -f -- "$TMPM"
  [ -n "$TMPV" ] && rm -f -- "$TMPV"
  # manifiesto publicado cuyo volcado no llego a publicarse: fuera (nunca un companero huerfano). Si
  # la senal llega justo despues de publicar el volcado, el manifiesto se queda (es de ese volcado)
  if [ -n "$FINALM_UNDO" ] && [ ! -e "$FINAL_DUMP" ]; then rm -f -- "$FINALM_UNDO"; fi
  if [ -n "$RDB" ]; then
    qv postgres "drop database if exists $RDB with (force)"
    qv postgres "select count(*) from pg_database where datname = '$RDB'"
    if [ "$QV" = "0" ]; then echo "INFO base temporal $RDB borrada"
    else echo "ERROR: no se pudo borrar la base temporal $RDB: borrela a mano (drop database $RDB with (force))." >&2; rc=1; fi
  fi
  [ -n "$QERRF" ] && rm -f -- "$QERRF"
  exit "$rc"
}
trap on_exit EXIT
trap 'exit 130' INT TERM

# consulta como propietario: salida (sin \r) en $QV; primera linea del stderr de psql en $QE si
# falla; devuelve el codigo de psql
qv() {
  local out rc
  [ -n "$QERRF" ] || QERRF="$(mktemp 2>/dev/null)" || QERRF=""
  out="$("${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" -c "$2"' _ "$1" "$2" 2>"${QERRF:-/dev/null}")"; rc=$?
  QV="${out//$'\r'/}"
  QE=""
  if [ "$rc" -ne 0 ] && [ -n "$QERRF" ]; then QE="$(head -1 "$QERRF" 2>/dev/null | tr -d '\r')"; fi
  return $rc
}
rdb_run() {  # ejecutor de consultas sobre la base temporal (restore-test): resultado en $R
  local rc
  qv "$RDB" "$1"; rc=$?
  if [ "$rc" -eq 0 ]; then R="$QV"; else R="${QE:-psql fallo (codigo $rc)}"; fi
  return $rc
}

# --- sesion psql mantenida abierta (backup) ----------------------------------------------------------
# Un unico "docker compose exec -T" con psql leyendo de un coproceso; stderr unido a stdout (dentro
# del contenedor) para poder mostrar el error; cada consulta va seguida de \echo de un centinela.
open_session() {  # <base>
  coproc CDDA_PSQL { "${COMPOSE[@]}" exec -T postgres sh -c 'PGAPPNAME=cdda_backup exec psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$1" 2>&1' _ "$1"; }
  SESS_PID="$CDDA_PSQL_PID"
  # copias propias de los descriptores (bash borra CDDA_PSQL al terminar el coproceso)
  exec {SW}>&"${CDDA_PSQL[1]}" {SR}<&"${CDDA_PSQL[0]}"
  exec {CDDA_PSQL[1]}>&- {CDDA_PSQL[0]}<&-
}
sess_run() {  # <sql>: resultado en $R (sin \r); codigo 1 si psql fallo, termino o no respondio
  local l out=""
  # el ';' final es imprescindible: sin el, psql deja la consulta en el bufer y ejecuta antes el \echo
  if ! ( trap '' PIPE; printf '%s;\n%s\n' "${1%;}" '\echo @@CDDA_FIN@@' >&"$SW" ) 2>/dev/null; then
    R="la sesion psql se cerro"; return 1
  fi
  while IFS= read -r -t "$SESSION_TIMEOUT" l <&"$SR"; do
    l="${l%$'\r'}"
    if [ "$l" = "@@CDDA_FIN@@" ]; then R="${out%$'\n'}"; return 0; fi
    # con exito, los avisos del servidor (stderr unido a stdout) no son datos: a stderr y fuera de R;
    # un ERROR hace salir a psql (ON_ERROR_STOP) y no llega al centinela
    case "$l" in
      WARNING:*|NOTICE:*|INFO:*|DETAIL:*|HINT:*|CONTEXT:*) printf 'psql: %s\n' "$l" >&2; continue ;;
    esac
    out+="$l"$'\n'
  done
  R="${out%$'\n'}"
  [ -n "$R" ] || R="la sesion psql termino o no respondio en ${SESSION_TIMEOUT} s"
  return 1
}
close_session() {
  local i=0
  [ -n "$SW" ] && exec {SW}>&-
  SW=""
  while [ -n "$SESS_PID" ] && kill -0 "$SESS_PID" 2>/dev/null && [ "$i" -lt 50 ]; do sleep 0.2; i=$((i + 1)); done
  [ -n "$SESS_PID" ] && kill "$SESS_PID" 2>/dev/null
  [ -n "$SR" ] && exec {SR}<&-
  SR=""; SESS_PID=""
}

# --- estado comparable de una base (mismo SQL en backup y en restore-test) ---------------------------
# state_lines <ejecutor>: deja en $STATE las lineas "tables", "table <t> <filas> <md5>",
# "migrations", "constraints", "indexes", "columns", "roles" y, si los dos roles existen, "acl" y
# "privs". El ejecutor recibe el SQL y deja el resultado en $R.
state_lines() {
  local run="$1" tables t sq
  $run "select coalesce(string_agg(tablename, ' ' order by tablename collate \"C\"), '') from pg_tables where schemaname = 'public'" || return 1
  tables="$R"
  for t in $tables; do [[ "$t" =~ ^[a-z_][a-z0-9_]{0,62}$ ]] || { R="nombre de tabla inesperado: $t"; return 1; }; done
  STATE="tables $tables"
  # filas y hash del contenido de cada tabla: md5 de cada fila como texto, md5 de la lista ordenada
  # (sin un unico valor gigante: el tope de 1 GB por valor no aplica a tablas grandes)
  sq=""
  for t in $tables; do
    [ -n "$sq" ] && sq="$sq union all "
    sq="${sq}select 'table $t '||count(*)||' '||coalesce(md5(string_agg(x.h, ',' order by x.h collate \"C\")), '-') from (select md5((t.*)::text) as h from public.$t t) x"
  done
  if [ -n "$sq" ]; then $run "$sq" || return 1; STATE+=$'\n'"$R"; fi
  $run "select 'migrations '||coalesce((select string_agg(version||'/'||dirty, ',') from schema_migrations), '-')" || return 1
  STATE+=$'\n'"$R"
  $run "select 'constraints '||count(*) filter (where contype = 'c')||' '||md5(coalesce(string_agg(conrelid::regclass::text||'.'||conname||':'||contype::text||':'||pg_get_constraintdef(c.oid), chr(10) order by conrelid::regclass::text collate \"C\", conname collate \"C\"), '')) from pg_constraint c join pg_namespace n on n.oid = c.connamespace where n.nspname = 'public'" || return 1
  STATE+=$'\n'"$R"
  $run "select 'indexes '||count(*)||' '||md5(coalesce(string_agg(indexname||'='||indexdef, chr(10) order by indexname collate \"C\"), '')) from pg_indexes where schemaname = 'public'" || return 1
  STATE+=$'\n'"$R"
  $run "select 'columns '||md5(coalesce(string_agg(table_name||'.'||column_name||':'||data_type||':'||is_nullable||':'||coalesce(column_default, ''), chr(10) order by table_name collate \"C\", column_name collate \"C\"), '')) from information_schema.columns where table_schema = 'public'" || return 1
  STATE+=$'\n'"$R"
  $run "select 'roles '||count(*) from pg_roles where rolname in ('cdda_gateway','cdda_engine')" || return 1
  STATE+=$'\n'"$R"
  if [ "$R" = "roles 2" ]; then
    # ACL efectivas: un NULL se sustituye por acldefault() y los elementos se ordenan (pg_dump omite
    # un ACL igual al del propietario y el orden de los aclitem depende del orden de los GRANT)
    $run "select 'acl '||md5(coalesce(string_agg(x, chr(10) order by x collate \"C\"), '')) from (
          select 'rel '||c.relname||' '||(select string_agg(e::text, ',' order by e::text collate \"C\") from unnest(coalesce(c.relacl, acldefault(case when c.relkind = 'S' then 's' else 'r' end::\"char\", c.relowner))) e) x from pg_class c join pg_namespace n on n.oid = c.relnamespace where n.nspname = 'public' and c.relkind in ('r','S','v')
          union all select 'col '||c.relname||'.'||a.attname||' '||(select string_agg(e::text, ',' order by e::text collate \"C\") from unnest(a.attacl) e) from pg_attribute a join pg_class c on c.oid = a.attrelid join pg_namespace n on n.oid = c.relnamespace where n.nspname = 'public' and a.attacl is not null
          union all select 'nsp '||(select string_agg(e::text, ',' order by e::text collate \"C\") from unnest(coalesce(nspacl, acldefault('n', nspowner))) e) from pg_namespace where nspname = 'public') s" || return 1
    STATE+=$'\n'"$R"
    # el UPDATE del motor en characters es POR COLUMNAS (Task 8a): has_column_privilege
    $run "select 'privs '||has_table_privilege('cdda_gateway','public.characters','SELECT')||','||has_table_privilege('cdda_gateway','public.characters','INSERT')||','||has_column_privilege('cdda_engine','public.characters','data','UPDATE')||','||has_column_privilege('cdda_engine','public.characters','account_id','UPDATE')||','||has_column_privilege('cdda_engine','public.accounts','password_hash','SELECT')" || return 1
    STATE+=$'\n'"$R"
  fi
  return 0
}
# seq_lines <ejecutor>: deja en $SEQS "seqs <lista>" y una linea "seq public.<s> <last_value> <is_called>"
# por secuencia de public (last_value/is_called leidos de la propia secuencia: exactos, tambien
# tras setval(..., false))
seq_lines() {
  local run="$1" seqs s sq=""
  $run "select coalesce(string_agg(c.relname, ' ' order by c.relname collate \"C\"), '') from pg_class c join pg_namespace n on n.oid = c.relnamespace where n.nspname = 'public' and c.relkind = 'S'" || return 1
  seqs="$R"
  for s in $seqs; do
    [[ "$s" =~ ^[a-z_][a-z0-9_]{0,62}$ ]] || { R="nombre de secuencia inesperado: $s"; return 1; }
    [ -n "$sq" ] && sq="$sq union all "
    sq="${sq}select 'seq public.$s '||last_value||' '||is_called from public.$s"
  done
  SEQS="seqs $seqs"
  if [ -n "$sq" ]; then $run "$sq" || return 1; SEQS+=$'\n'"$R"; fi
  return 0
}

# --- temporales huerfanos de copias matadas (SIGKILL no pasa por el trap) ----------------------------
warn_orphan_temps() {  # <dir>
  local f b age
  for f in "$1"/.cdda-*; do
    b="${f##*/}"
    [[ "$b" =~ $TMP_RE ]] && [ -f "$f" ] && [ ! -L "$f" ] || continue
    age="$(age_of "$f")" || continue
    if [ "$age" -gt "$ORPHAN_TMP_AGE" ]; then
      if rm -f -- "$f"; then echo "AVISO: borrado temporal huerfano de una copia anterior (mas de 60 min): $f"
      else echo "AVISO: no se pudo borrar el temporal huerfano $f"; fi
    else
      echo "AVISO: temporal $f de hace $age s: otra copia en curso o una matada hace poco (se borrara cuando tenga mas de 60 min)"
    fi
  done
}

do_rotate() {  # <dir> <keep> [volcado protegido: la copia recien creada]
  local dir="$1" keep="$2" protect="${3-}" b i=0 del=0 total slots c f d age vprotect=""
  local -a files
  mapfile -t files < <(list_dumps "$dir")
  total=${#files[@]}
  slots="$keep"
  # la copia recien creada ocupa una plaza y NUNCA se borra (aunque otras tengan marcas posteriores:
  # reloj atrasado o copias traidas de otro equipo)
  if [ -n "$protect" ] && [ -f "$dir/$protect" ]; then slots=$((keep - 1)); fi
  # la copia VERIFICADA (con .dump.verified) mas reciente tampoco sale nunca: es la unica que abre la
  # guarda de migrate-down. Dentro de las BACKUP_KEEP ocupa su plaza; fuera, se conserva de mas.
  for b in "${files[@]}"; do
    if [ -f "$dir/$b.verified" ] && [ ! -L "$dir/$b.verified" ]; then vprotect="$b"; break; fi
  done
  for b in "${files[@]}"; do
    [ "$b" = "$protect" ] && continue
    i=$((i + 1))
    [ "$i" -le "$slots" ] && continue
    if [ "$b" = "$vprotect" ]; then echo "rotacion: se conserva $dir/$b (la copia verificada mas reciente)"; continue; fi
    if rm -f -- "$dir/$b"; then echo "rotacion: borrado $dir/$b"; del=$((del + 1))
    else die "rotacion: no se pudo borrar $dir/$b"; fi
    for c in "$dir/${b%.dump}.manifest" "$dir/$b.verified"; do
      if [ -e "$c" ] || [ -L "$c" ]; then
        rm -f -- "$c" && echo "rotacion: borrado $c" || die "rotacion: no se pudo borrar $c"
      fi
    done
  done
  # companeros cuyo volcado ya no existe (p. ej. borrado a mano): fuera si tienen mas de 2 min (un
  # manifiesto recien publicado por otra copia en curso precede a su volcado unos microsegundos)
  for f in "$dir"/cdda-*.manifest "$dir"/cdda-*.dump.verified; do
    c="${f##*/}"
    [[ "$c" =~ $COMP_RE ]] && [ -f "$f" ] || continue
    case "$c" in *.manifest) d="${c%.manifest}.dump" ;; *) d="${c%.verified}" ;; esac
    [ -e "$dir/$d" ] && continue
    age="$(age_of "$f")" || continue
    if [ "$age" -gt "$ORPHAN_COMP_AGE" ]; then
      rm -f -- "$f" && echo "rotacion: borrado companero huerfano $f (no existe $d)" || die "rotacion: no se pudo borrar $f"
    else
      echo "AVISO: $f no tiene volcado $d (reciente: se borrara en una rotacion posterior)"
    fi
  done
  echo "OK rotacion: $((total - del)) de $total volcados cdda-AAAAMMDDTHHMMSSZ.dump conservados en $dir (BACKUP_KEEP=$keep; cada uno con su .manifest y .dump.verified); ningun otro archivo se toca"
}

do_backup() {  # <base> <dir> <keep> <espera maxima de bloqueos, ms>
  local db="$1" dir="$2" keep="$3" lockms="$4" ts final finalm rc size snap sha t lo hi s v1 c1 v2 c2 created nseq
  umask 077                                   # antes de crear el directorio (700) y los archivos
  mkdir -p -- "$dir" || die "no se pudo crear el directorio $dir"
  warn_orphan_temps "$dir"
  ts="$(date -u +%Y%m%dT%H%M%SZ)"
  created="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  final="$dir/cdda-$ts.dump"
  finalm="$dir/cdda-$ts.manifest"
  if [ -e "$final" ] || [ -e "$finalm" ]; then die "ya existe $final (dos copias en el mismo segundo): repita dentro de un segundo."; fi
  TMP="$dir/.cdda-$ts.dump.tmp-$$"
  TMPM="$dir/.cdda-$ts.manifest.tmp-$$"
  : > "$TMP" && chmod 600 "$TMP" || bdie "no se pudo crear el temporal $TMP"

  # 1. sesion abierta: instantanea exportada y manifiesto calculado DENTRO de ella
  open_session "$db"
  sess_run "begin isolation level repeatable read read only;" || bdie "no se pudo abrir la sesion psql con la base $db (${R%%$'\n'*})"
  # espera de bloqueos ACOTADA tambien en la sesion: un DDL ya en curso no la deja colgada
  sess_run "set local lock_timeout = '${lockms}ms';" || bdie "no se pudo fijar lock_timeout (${R%%$'\n'*})"
  sess_run "select pg_export_snapshot();" || bdie "no se pudo exportar la instantanea (${R%%$'\n'*})"
  snap="$R"
  [[ "$snap" =~ ^[0-9A-Fa-f]+-[0-9A-Fa-f]+-[0-9]+$ ]] || bdie "identificador de instantanea inesperado"
  state_lines sess_run || bdie "no se pudo calcular el manifiesto de $db (${R%%$'\n'*})"
  for t in $REQUIRED_TABLES; do
    case " ${STATE%%$'\n'*} " in *" $t "*) ;; *) bdie "la base $db no tiene la tabla $t: no es una base del esquema cdda" ;; esac
  done
  seq_lines sess_run || bdie "no se pudo leer las secuencias de $db (${R%%$'\n'*})"
  lo="$SEQS"

  # 2. pg_dump en formato personalizado con ESA instantanea, mientras la sesion sigue abierta; la
  #    salida binaria llega por stdout al temporal del host (los descriptores de la sesion no se heredan).
  #    --lock-wait-timeout: la sesion de la instantanea conserva sus ACCESS SHARE hasta el COMMIT; un DDL
  #    (ACCESS EXCLUSIVE) que llegue antes que pg_dump espera a la sesion, pg_dump espera tras el DDL y la
  #    sesion espera a este script: PostgreSQL no lo ve como interbloqueo. Con la espera acotada pg_dump
  #    falla, el trap cierra la sesion (ROLLBACK) y el DDL sigue; sin ella todo quedaria colgado (y las
  #    consultas del gateway/motor, encoladas tras el DDL).
  "${COMPOSE[@]}" exec -T postgres sh -c 'exec pg_dump -Fc --snapshot="$2" --lock-wait-timeout="$3" -U "$POSTGRES_USER" -d "$1"' _ "$db" "$snap" "$lockms" > "$TMP" {SW}>&- {SR}<&-
  rc=$?
  [ "$rc" -eq 0 ] || bdie "pg_dump fallo (codigo $rc) con la base $db (si un DDL esperaba un bloqueo, pg_dump se rinde a los $lockms ms; repita la copia)"
  is_pgdmp "$TMP" || bdie "el volcado de $db esta vacio o no empieza por la cabecera PGDMP de pg_dump -Fc"

  # 3. secuencias otra vez (cota superior: pg_dump las leyo entre las dos lecturas) y fin
  seq_lines sess_run || bdie "no se pudo releer las secuencias de $db (${R%%$'\n'*})"
  hi="$SEQS"
  sess_run "commit;" || bdie "la transaccion de la instantanea fallo al terminar (${R%%$'\n'*})"
  close_session
  [ "${lo%%$'\n'*}" = "${hi%%$'\n'*}" ] || bdie "las secuencias de $db cambiaron durante la copia (DDL concurrente)"

  sha="$(sha256_of "$TMP")" || bdie "no se pudo calcular el sha256 del volcado (sha256sum u openssl en el anfitrion)"
  {
    printf '%s\n' "$MANIFEST_HDR" "dump cdda-$ts.dump" "database $db" "created $created" "snapshot $snap"
    printf '%s\n' "$STATE" "${lo%%$'\n'*}"
    nseq=0
    while read -r t s v1 c1; do
      [ "$t" = "seq" ] || continue
      v2=""; c2=""
      read -r _ _ v2 c2 <<< "$(printf '%s\n' "$hi" | awk -v n="$s" '$1 == "seq" && $2 == n')"
      [[ "$v1" =~ ^-?[0-9]+$ && "$v2" =~ ^-?[0-9]+$ ]] || { echo "@@SEQ_ERR@@"; continue; }
      printf 'seq %s %s %s %s %s\n' "$s" "$v1" "$c1" "$v2" "$c2"
      nseq=$((nseq + 1))
    done <<< "$lo"
    printf '%s\n' "dump_sha256 $sha" "end"
  } > "$TMPM" || bdie "no se pudo escribir el manifiesto $TMPM"
  grep -q '@@SEQ_ERR@@' "$TMPM" && bdie "valores de secuencia inesperados"
  chmod 600 "$TMPM" "$TMP"

  # 4. publicar: primero el manifiesto, despues el volcado (punto de confirmacion). mv -n no pisa
  #    nada; si el temporal sigue ahi, otra copia simultanea publico ese nombre antes
  mv -n -- "$TMPM" "$finalm" 2>/dev/null
  [ ! -e "$TMPM" ] && [ -f "$finalm" ] || bdie "no se pudo publicar $finalm (otra copia en el mismo segundo?)"
  TMPM=""; FINAL_DUMP="$final"; FINALM_UNDO="$finalm"
  mv -n -- "$TMP" "$final" 2>/dev/null
  [ ! -e "$TMP" ] && [ -f "$final" ] || bdie "no se pudo publicar $final (otra copia en el mismo segundo?)"
  TMP=""; FINALM_UNDO=""
  size="$(wc -c < "$final" | tr -d ' ')"
  echo "OK volcado $final ($size bytes; base $db; pg_dump -Fc --snapshot como propietario)"
  echo "OK manifiesto $finalm (instantanea $snap; $(printf '%s\n' "$STATE" | grep -c '^table ') tablas, $(printf '%s\n' "$lo" | grep -c '^seq ') secuencias; sha256 del volcado ${sha:0:12})"
  do_rotate "$dir" "$keep" "cdda-$ts.dump"
}

# --- restore-test --------------------------------------------------------------------------------
# load_manifest <manifiesto> <nombre del volcado> <base>: valida y carga EXP[clave]=resto
declare -A EXP ACT
load_manifest() {
  local m="$1" want="$2" db="$3" first last line key rest n=0
  first="$(head -1 "$m" | tr -d '\r')"
  last="$(tail -n 1 "$m" | tr -d '\r')"
  [ "$first" = "$MANIFEST_HDR" ] || die "el manifiesto $m no es valido (falta la cabecera '$MANIFEST_HDR')."
  [ "$last" = "end" ] || die "el manifiesto $m no es valido: esta incompleto (falta la linea final 'end')."
  while IFS= read -r line || [ -n "$line" ]; do
    line="${line%$'\r'}"
    n=$((n + 1)); [ "$n" -eq 1 ] && continue
    [ "$line" = "end" ] && continue
    key="${line%% *}"; rest="${line#* }"
    [ "$rest" = "$line" ] && rest=""
    case "$key" in
      table|seq) EXP["$key ${rest%% *}"]="${rest#* }" ;;
      *) EXP["$key"]="$rest" ;;
    esac
  done < "$m"
  [ "${EXP[dump]-}" = "$want" ] || die "el manifiesto $m es del volcado '${EXP[dump]-}', no de $want: no se restaura."
  [ "${EXP[database]-}" = "$db" ] || die "el manifiesto $m es de la base '${EXP[database]-}', no de $db (indique esa base)."
  [[ "${EXP[dump_sha256]-}" =~ ^[0-9a-f]{64}$ ]] || die "el manifiesto $m no es valido (dump_sha256)."
  for key in tables migrations constraints indexes columns roles seqs; do
    [ -n "${EXP[$key]+x}" ] || die "el manifiesto $m no es valido (falta '$key')."
  done
}
load_actual() {  # $STATE y $SEQS de la base restaurada -> ACT
  local line key rest
  while IFS= read -r line; do
    [ -n "$line" ] || continue
    key="${line%% *}"; rest="${line#* }"
    [ "$rest" = "$line" ] && rest=""
    case "$key" in
      table|seq) ACT["$key ${rest%% *}"]="${rest#* }" ;;
      *) ACT["$key"]="$rest" ;;
    esac
  done <<< "$STATE"$'\n'"$SEQS"
}
seq_le() {  # <v1> <c1> <v2> <c2>: (v1,c1) <= (v2,c2) para secuencias ascendentes (false < true)
  [ "$1" -lt "$3" ] && return 0
  [ "$1" -gt "$3" ] && return 1
  [ "$2" = "true" ] && [ "$4" != "true" ] && return 1
  return 0
}

do_restore_test() {  # <base> <dir> <archivo|"">
  local db="$1" dir="$2" f="$3" m v rc t name cnt hash dcnt dhash diffs=0 ntab=0 sha1 sha2 shm s lo1 lc1 hi1 hc1 av ac
  if [ -z "$f" ]; then
    [ -d "$dir" ] || die "no existe el directorio de volcados $dir (make backup lo crea)."
    f="$(list_dumps "$dir" | head -1)"
    [ -n "$f" ] || die "no hay ningun volcado cdda-AAAAMMDDTHHMMSSZ.dump en $dir (haga antes make backup)."
    f="$dir/$f"
  fi
  [ -f "$f" ] || die "no existe el volcado $f"
  m="${f%.dump}.manifest"
  v="$f.verified"
  # una verificacion anterior deja de valer NADA MAS EMPEZAR: solo el resultado de ESTA ejecucion
  # cuenta (tambien si falla enseguida por cabecera o manifiesto)
  if [ -e "$v" ]; then rm -f -- "$v" || die "no se pudo borrar la verificacion anterior $v"; echo "INFO verificacion anterior $v anulada (se reescribe solo si esta termina en RESTORE OK)"; fi
  is_pgdmp "$f" || die "$f esta vacio o no empieza por la cabecera PGDMP de pg_dump -Fc: no es un volcado restaurable."
  [ -f "$m" ] || die "falta el manifiesto $m: restore-test compara contra el manifiesto que escribe make backup en la misma instantanea que el volcado (los volcados anteriores a la Task 4b no lo tienen: haga make backup de nuevo)."
  # sha256 del manifiesto ANTES de cargarlo: el .verified final certifica exactamente lo comparado
  shm="$(sha256_of "$m")" || die "no se pudo calcular el sha256 de $m (sha256sum u openssl en el anfitrion)."
  load_manifest "$m" "${f##*/}" "$db"
  sha1="$(sha256_of "$f")" || die "no se pudo calcular el sha256 de $f (sha256sum u openssl en el anfitrion)."
  [ "$sha1" = "${EXP[dump_sha256]}" ] || die "el sha256 de $f no coincide con el de su manifiesto: el volcado cambio o se trunco despues de la copia (o el manifiesto es de otro volcado). No se restaura."
  qv postgres "select 1" && [ "$QV" = "1" ] || die "no se pudo conectar como propietario (pila parada?): ${QE:-sin detalle}"

  RDB="cdda_restore_check_$(od -An -N4 -tx1 /dev/urandom | tr -d ' \n')"
  [[ "$RDB" =~ ^cdda_restore_check_[0-9a-f]{8}$ ]] || { RDB=""; die "no se pudo generar el nombre de la base temporal"; }
  echo "INFO volcado: $f"
  echo "INFO manifiesto: $m (base ${EXP[database]}, instantanea ${EXP[snapshot]-?}, creado ${EXP[created]-?})"
  echo "INFO base temporal: $RDB (se borra al terminar)"
  qv postgres "create database $RDB" || die "no se pudo crear la base temporal $RDB: ${QE:-sin detalle}"
  qv postgres "revoke all on database $RDB from public" || die "no se pudo restringir la base temporal $RDB: ${QE:-sin detalle}"

  "${COMPOSE[@]}" exec -T postgres sh -c 'exec pg_restore --exit-on-error --single-transaction -U "$POSTGRES_USER" -d "$1"' _ "$RDB" < "$f"
  rc=$?
  [ "$rc" -eq 0 ] || die "pg_restore fallo (codigo $rc): el volcado $f NO se puede restaurar (truncado, corrupto o de otra version). $ROLES_HINT"
  echo "OK pg_restore de $f en $RDB"

  state_lines rdb_run || die "no se pudo leer la copia restaurada: $R"
  seq_lines rdb_run || die "no se pudo leer las secuencias de la copia restaurada: $R"
  load_actual

  # --- tablas: el MISMO conjunto en el manifiesto y en la copia, y las conocidas presentes ----------
  for t in $REQUIRED_TABLES; do
    case " ${EXP[tables]} " in *" $t "*) ;; *) die "el manifiesto no tiene la tabla $t: no es una copia del esquema cdda." ;; esac
  done
  if [ "${EXP[tables]}" != "${ACT[tables]-}" ]; then
    echo "DIFERENCIA tablas: manifiesto [${EXP[tables]}] / restaurada [${ACT[tables]-}]"
    die "la copia restaurada NO tiene las mismas tablas que el manifiesto: el volcado esta incompleto."
  fi
  # --- filas y hash del contenido de CADA tabla -------------------------------------------------------
  for name in ${EXP[tables]}; do
    ntab=$((ntab + 1))
    read -r cnt hash <<< "${EXP[table $name]-}"
    read -r dcnt dhash <<< "${ACT[table $name]-}"
    if [ -z "$cnt" ]; then
      echo "DIFERENCIA tabla $name: no aparece en el manifiesto"; diffs=$((diffs + 1))
    elif [ -z "$dcnt" ]; then
      echo "DIFERENCIA tabla $name: no existe en la copia restaurada"; diffs=$((diffs + 1))
    elif [ "$cnt" != "$dcnt" ]; then
      echo "DIFERENCIA tabla $name filas=$cnt manifiesto / $dcnt restaurada"; diffs=$((diffs + 1))
    elif [ "$hash" != "$dhash" ]; then
      echo "DIFERENCIA tabla $name filas=$cnt manifiesto / $dcnt restaurada (filas iguales, contenido distinto)"; diffs=$((diffs + 1))
    else
      echo "OK tabla $name filas=$cnt md5=${hash:0:12}"
    fi
  done
  [ "$ntab" -ge 7 ] || { echo "DIFERENCIA: solo se compararon $ntab tablas"; diffs=$((diffs + 1)); }

  # --- version de las migraciones -----------------------------------------------------------------
  if [ "${EXP[migrations]}" != "-" ] && [ "${EXP[migrations]}" = "${ACT[migrations]-}" ]; then echo "OK migraciones version ${EXP[migrations]} (manifiesto = restaurada)"
  else echo "DIFERENCIA migraciones: manifiesto '${EXP[migrations]}' / restaurada '${ACT[migrations]-}'"; diffs=$((diffs + 1)); fi

  # --- restricciones (CHECK incluidas), indices y columnas ------------------------------------------
  if [ "${EXP[constraints]}" = "${ACT[constraints]-}" ] && [ "${EXP[indexes]}" = "${ACT[indexes]-}" ] && [ "${EXP[columns]}" = "${ACT[columns]-}" ]; then
    echo "OK restricciones e indices iguales (${EXP[constraints]%% *} CHECK, ${EXP[indexes]%% *} indices, mismas columnas; definiciones comparadas por hash)"
  else
    [ "${EXP[constraints]}" = "${ACT[constraints]-}" ] || echo "DIFERENCIA restricciones: manifiesto [${EXP[constraints]}] / restaurada [${ACT[constraints]-}] (num. CHECK y hash de definiciones)"
    [ "${EXP[indexes]}" = "${ACT[indexes]-}" ] || echo "DIFERENCIA indices: manifiesto [${EXP[indexes]}] / restaurada [${ACT[indexes]-}] (num. indices y hash de definiciones)"
    [ "${EXP[columns]}" = "${ACT[columns]-}" ] || echo "DIFERENCIA columnas: el hash de nombres/tipos/defectos no coincide"
    diffs=$((diffs + 1))
  fi

  # --- permisos de los roles (los GRANT del volcado) ------------------------------------------------
  if [ "${EXP[roles]}" = "2" ] && [ "${ACT[roles]-}" = "2" ]; then
    if [ "${EXP[acl]-}" = "${ACT[acl]-}" ] && [ "${EXP[privs]-}" = "${ACT[privs]-}" ] && [ -n "${EXP[acl]-}" ]; then
      echo "OK permisos de los roles restaurados (ACL de tablas, columnas y esquema iguales; cdda_gateway SELECT/INSERT characters, cdda_engine UPDATE characters.data/.account_id / SELECT password_hash = ${ACT[privs]-})"
    else
      echo "DIFERENCIA permisos: ACL o has_table_privilege distintos (manifiesto ${EXP[privs]-} / restaurada ${ACT[privs]-})"; diffs=$((diffs + 1))
    fi
  else
    # sin los dos roles en ambos lados no se pueden comprobar los permisos: no se certifica la copia
    echo "DIFERENCIA permisos: los roles cdda_gateway/cdda_engine no existen en el cluster de la copia o en este (manifiesto roles=${EXP[roles]}, aqui roles=${ACT[roles]-}): no se pueden comprobar los permisos. $ROLES_HINT"
    diffs=$((diffs + 1))
  fi

  # --- secuencias: el valor restaurado dentro del intervalo [antes, despues] de pg_dump --------------
  if [ "${EXP[seqs]}" != "${ACT[seqs]-}" ]; then
    echo "DIFERENCIA secuencias: manifiesto [${EXP[seqs]}] / restaurada [${ACT[seqs]-}]"; diffs=$((diffs + 1))
  else
    for s in ${EXP[seqs]}; do
      read -r lo1 lc1 hi1 hc1 <<< "${EXP[seq public.$s]-}"
      read -r av ac <<< "${ACT[seq public.$s]-}"
      if ! [[ "$lo1" =~ ^-?[0-9]+$ && "$hi1" =~ ^-?[0-9]+$ && "$av" =~ ^-?[0-9]+$ ]]; then
        echo "DIFERENCIA secuencia public.$s: valores no validos (manifiesto '${EXP[seq public.$s]-}', restaurada '${ACT[seq public.$s]-}')"; diffs=$((diffs + 1))
      elif seq_le "$lo1" "$lc1" "$av" "$ac" && seq_le "$av" "$ac" "$hi1" "$hc1"; then
        echo "OK secuencia public.$s last_value=$av is_called=$ac (manifiesto: entre $lo1/$lc1 y $hi1/$hc1)"
      else
        echo "DIFERENCIA secuencia public.$s: restaurada $av/$ac fuera de [$lo1/$lc1, $hi1/$hc1] del manifiesto (volcado sin SEQUENCE SET?)"; diffs=$((diffs + 1))
      fi
    done
  fi

  if [ "$diffs" -ne 0 ]; then
    die "la copia restaurada NO coincide con el manifiesto $m ($diffs diferencia(s)): el volcado no es fiel a la instantanea de la copia. No se escribe ${v##*/}."
  fi
  # --- verificacion para la guarda de migrate-down: sha256 del volcado y del manifiesto ---------------
  sha2="$(sha256_of "$f")" && [ "$sha2" = "$sha1" ] || die "$f cambio durante restore-test: no se escribe ${v##*/}."
  sha2="$(sha256_of "$m")" && [ "$sha2" = "$shm" ] || die "$m cambio durante restore-test: no se escribe ${v##*/}."
  TMPV="$(dirname -- "$v")/.${v##*/}.tmp-$$"
  printf '%s  %s\n%s  %s\n' "$sha1" "${f##*/}" "$shm" "${m##*/}" > "$TMPV" && chmod 600 "$TMPV" && mv -f -- "$TMPV" "$v" \
    || die "no se pudo escribir $v"
  TMPV=""
  echo "OK verificado: $v (sha256 del volcado ${sha1:0:12} y del manifiesto ${shm:0:12})"
  echo "RESTORE OK: $f restaurado en $RDB y comparado con su manifiesto ($ntab tablas con filas y hash iguales, migraciones, restricciones, indices, permisos y secuencias)"
}

mode="${1-}"; [ $# -gt 0 ] && shift
case "$mode" in
  backup)
    db="${1:-cdda}"; dir="${2:-backups}"; keep="${3:-7}"; lockms="${4:-60000}"
    check_db "$db"; check_dir "$dir"; check_keep "$keep"
    if ! [[ "$lockms" =~ ^[1-9][0-9]{3,5}$ ]] || [ "$lockms" -gt 600000 ]; then
      bad "espera de bloqueos no valida: entero de 1000 a 600000 ms (por defecto 60000)."
    fi
    do_backup "$db" "$dir" "$keep" "$lockms" ;;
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
