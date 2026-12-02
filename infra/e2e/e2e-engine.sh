#!/usr/bin/env bash
# Recorrido de extremo a extremo del MOTOR con base de datos (fase I3, Task 11):
#   make -C infra e2e-engine          (aceptacion: 1 arranque del motor, ~5 min)
#   make -C infra e2e-engine-faults   (aceptacion + pruebas de fallo reales: 3 arranques, ~16 min)
#   bash infra/e2e/e2e-engine.sh [--faults] [--keep-logs]
#
# Requisitos: la pila cdda-infra arriba y migrada (make up; make migrate), curl y docker en el PATH,
# y YA COMPILADOS en build-client/src/: cataclysm-server.exe (NET=ON, DB=ON) y cataclysm-probe.exe
# (cmake --build build-client --target cataclysm-server cataclysm-probe -j1). El script no compila.
#
# Que hace (imprime "OK <paso>" / "FAIL <paso>: <motivo>"; sale con 1 si falla CUALQUIER paso):
#   - arranca el motor (--db --world-slug valle-muerto, --user-dir NUEVO .e2e-engine-user-<hex>/,
#     --save-interval-sec 5, puerto UDP aleatorio en 127.0.0.1) a traves de infra/engine-env.sh:
#     DATABASE_URL (rol cdda_engine, base de desarrollo cdda) y el TICKET_SECRET REAL de infra/.env
#     (el mismo con el que firma el gateway) llegan SOLO por entorno, nunca por argv ni al registro;
#   - con curl contra el gateway: registro -> login -> join -> ticket -> cataclysm-probe ADMITTED;
#     ticket manipulado -> ticket_signature; el mismo ticket por segunda vez -> ticket_signature
#     (un solo uso); un ticket sin usar pasado su exp -> ticket_expired; cuenta baneada (SOLO la
#     cuenta desechable de esta ejecucion) -> banned; segunda conexion de la misma cuenta -> la
#     primera recibe 'replaced'; parada ordenada con una SENAL real (kill -INT: en MSYS2 llega como
#     Ctrl+C al proceso nativo; mismo manejador que SIGTERM) -> guardado final, lost=0, saved_at
#     reciente; ningun secreto ni ticket en los registros del motor ni en la salida del probe;
#   - con --faults, ademas: PostgreSQL CONGELADO (docker compose pause) y PARADO (docker compose
#     stop) durante el juego: el conectado sigue, una admision nueva da 'unavailable', el tick sigue
#     (latido bd=caida), al volver se escriben los guardados en cola (saved_at avanza); se MIDEN los
#     tiempos reales; despues kill -9 del motor con un jugador conectado, retirada del cerrojo
#     obsoleto, rearranque y reconexion: se restaura el estado (mismo personaje, posicion y version
#     de la fila). Con el plazo de consulta del cliente (I4) el congelado DEBE detectarse (aviso o
#     bd=caida en <= intervalo + 8 + 10 + 5 s) y recuperarse al descongelar; al final, parada
#     ordenada con postgres CONGELADO (debe salir en <= 60 s) y tercer arranque para la parada sana.
#
# NUNCA usa --persistence-test-hooks ni PERSTEST_ALLOW_HOOKS (ganchos de prueba de la Task 10).
#
# BASE DE DATOS: el gateway esta cableado a la base de DESARROLLO cdda, asi que esta prueba (como
# make e2e) escribe filas DESECHABLES en cdda: cuentas e2eeng_<hex>_a/_b y sus sesiones, personajes y
# auditoria; es la UNICA excepcion a "las pruebas solo en cdda_test". Garantias:
#   - al empezar barre filas de ejecuciones matadas (cuentas 'e2eeng\_%' con '_' escapado);
#   - toma una INSTANTANEA de cdda (recuentos + md5 de TODAS las filas de accounts, sessions,
#     characters, audit_log, worlds, world_clock y schema_migrations) y, al salir, tras borrar lo
#     suyo y restaurar world_clock de valle-muerto (current_turn y updated_at), exige que la
#     instantanea sea IDENTICA: nada ajeno cambio y no queda nada propio. No se niega a correr si
#     hay cuentas ajenas: no las toca, y la comparacion lo demuestra.
#
# LIMPIEZA (trap EXIT/INT/TERM): vuelve a arrancar/descongelar postgres si lo paro esta ejecucion,
# cierra los probe, para el motor (kill -INT; si no sale, kill -9), borra las filas propias,
# restaura el reloj, borra el --user-dir y el directorio temporal, y verifica cero restos (filas,
# procesos con los PID de Windows que lanzo, directorios).
#
# PRESUPUESTO DE PETICIONES AL GATEWAY (60/min compartidas por la IP de la pasarela de Docker; login
# 5/min por (IP, usuario)): aceptacion = 1 healthz + 2 register + 2 login + 4 join = 9;
# --faults suma 4 join (+1 por cada primera admision que de unavailable tras volver postgres o tras rearrancar) = 13-15. Cada usuario hace UN login. Antes de empezar se lee el contador global
# en Redis (sin gastar peticiones) y si no cabe se espera UNA vez a la ventana siguiente.
# La salud del gateway tras volver postgres se mira con docker inspect (no gasta peticiones).
#
# SECRETOS: contrasenas aleatorias por ejecucion; tokens y tickets solo en variables del shell; a
# curl por stdin (-K -) y al probe por stdin (printf builtin): nunca en argv ni en archivos.
set -u
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || { echo "FAIL setup: no se puede entrar en infra/"; exit 1; }
INFRA="$(pwd)"
ROOT="$(cd "$INFRA/.." && pwd)"

FAULTS=0
KEEP_LOGS=0
while [ $# -gt 0 ]; do
  case "$1" in
    --faults) FAULTS=1; shift ;;
    --keep-logs) KEEP_LOGS=1; shift ;;
    *) echo "FAIL setup: argumento desconocido: $1 (uso: bash infra/e2e/e2e-engine.sh [--faults] [--keep-logs])"; exit 2 ;;
  esac
done

BASE="http://127.0.0.1:8080"
WORLD_SLUG="valle-muerto"
DEV_DB="cdda"
SERVER_REL="build-client/src/cataclysm-server.exe"
PROBE_REL="build-client/src/cataclysm-probe.exe"
WORLD_NAME="E2EEngine"
SAVE_INT=5
PG_CONTAINER="cdda-infra-postgres-1"
GW_CONTAINER="cdda-infra-gateway-1"
if [ "$FAULTS" = "1" ]; then PLANNED=13; else PLANNED=9; fi
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'

FAILS=0
REQS=0
ok()    { echo "OK $1"; }
fail()  { echo "FAIL $1: $2"; FAILS=$((FAILS + 1)); }
abort() { echo "FAIL $1: $2"; FAILS=$((FAILS + 1)); echo "ABORTADO: el resto de pasos depende de este."; exit 1; }
info()  { echo "  ($*)"; }
now_ms() { local t="${EPOCHREALTIME/[.,]/}"; echo $(( t / 1000 )); }
randhex() { od -An -tx1 -N"$1" /dev/urandom | tr -d ' \n'; }

if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi
CURL="$(command -v curl || true)"
[ -z "$CURL" ] && [ -x /mingw64/bin/curl ] && CURL=/mingw64/bin/curl

# --- estado de la ejecucion (lo usa la limpieza) ----------------------------------------------
TOKEN="$(randhex 8)"
PREFIX="e2eeng_${TOKEN}_"
USER_A="${PREFIX}a"
USER_B="${PREFIX}b"
PW_A="Pw-$(randhex 16)-a"
PW_B="Pw-$(randhex 16)-b"
USER_DIR=".e2e-engine-user-${TOKEN:0:12}/"
TMPD=""
ENGINE_PID=""
ENGINE_WINPID=""
ENGINE_LOG=""
ENGINE_N=0
PORT=""
WINPIDS=()
declare -A HOLD_PID=()
declare -A HOLD_OUT=()
SECRETS=()
SNAP0=""
CLOCK0=""
WLD=""
PG_STOPPED=0
PG_PAUSED=0
STARTED=0
CLEANED=0

# --- psql como propietario dentro del contenedor (SQL por stdin; valores como :'x') ----------
psql_q() { # psql_q "<sql>" [var=valor ...] -> salida -tA de la base de desarrollo
  local sql="$1"; shift
  local vars=() kv
  for kv in "$@"; do vars+=(-v "$kv"); done
  printf '%s\n' "$sql" | docker exec -i "$PG_CONTAINER" sh -c \
    'db="$1"; shift; psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$db" "$@"' _ "$DEV_DB" "${vars[@]}" 2>&1 | tr -d '\r'
}

# Instantanea completa de cdda: recuentos + md5 de todas las filas de cada tabla (orden estable).
snapshot() {
  psql_q "select 'accounts=' || (select count(*) from accounts)
  || ' sessions=' || (select count(*) from sessions)
  || ' characters=' || (select count(*) from characters)
  || ' audit_log=' || (select count(*) from audit_log)
  || ' md5=' || md5(
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from accounts t), '') || '#' ||
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from sessions t), '') || '#' ||
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from characters t), '') || '#' ||
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from audit_log t), '') || '#' ||
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from worlds t), '') || '#' ||
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from world_clock t), '') || '#' ||
       coalesce((select string_agg(md5(t::text), '' order by md5(t::text)) from schema_migrations t), ''));"
}

# --- peticiones HTTP (como e2e.sh: configuracion de curl por stdin) ---------------------------
cfg_escape() { local s="${1//\\/\\\\}"; printf '%s' "${s//\"/\\\"}"; }
req_once() {
  local method="$1" path="$2" tok="${3:--}" body="${4:--}" out rc
  REQS=$((REQS + 1))
  out="$({
    printf 'url = "%s"\n' "$BASE$path"
    printf 'request = "%s"\n' "$method"
    printf 'max-time = 20\n'
    [ "$tok" != "-" ] && printf 'header = "Authorization: Bearer %s"\n' "$(cfg_escape "$tok")"
    if [ "$body" != "-" ]; then
      printf 'header = "Content-Type: application/json"\n'
      printf 'data-binary = "%s"\n' "$(cfg_escape "$body")"
    fi
  } | "$CURL" -sS -K - -D - -w '\n%{http_code}' 2>&1)"
  rc=$?
  ST="${out##*$'\n'}"
  out="${out%$'\n'*}"
  if [ $rc -ne 0 ] || [ "$ST" = "000" ]; then ST="000"; HDRS=""; BODY="$out"; return 0; fi
  HDRS="${out%%$'\r\n\r\n'*}"; HDRS="${HDRS//$'\r'/}"
  if [[ "$out" == *$'\r\n\r\n'* ]]; then BODY="${out#*$'\r\n\r\n'}"; else BODY=""; fi
  BODY="${BODY%$'\n'}"
}
req() {
  req_once "$@"
  if [ "$ST" = "429" ]; then
    local ra
    ra="$(printf '%s\n' "$HDRS" | sed -n 's/^[Rr]etry-[Aa]fter: *\([0-9]*\).*/\1/p' | head -1)"
    [ -z "$ra" ] && ra=60
    [ "$ra" -gt 61 ] && ra=61
    info "429 en $1 $2: espero Retry-After=${ra}s y reintento una vez"
    sleep "$ra"
    req_once "$@"
  fi
}
jstr() { if [[ "$1" =~ \"$2\":\"([^\"]*)\" ]]; then printf '%s' "${BASH_REMATCH[1]}"; fi; }
jnum() { if [[ "$1" =~ \"$2\":([0-9]+) ]]; then printf '%s' "${BASH_REMATCH[1]}"; fi; }
show() { printf '%s %s' "$ST" "${BODY:0:120}"; }   # solo respuestas SIN secretos

# join <access_token> -> deja JT (ticket) y JEXP (expires_at); 0 si 200
join() {
  local t0
  t0="$(date +%s)"
  req POST /v1/join "$1" "{\"world_slug\":\"$WORLD_SLUG\"}"
  JT="$(jstr "$BODY" ticket)"; JEXP="$(jnum "$BODY" expires_at)"; JHOST="$t0"
  if [ "$ST" = "200" ] && [ -n "$JT" ] && [[ "$JEXP" =~ ^[0-9]+$ ]]; then SECRETS+=("$JT"); return 0; fi
  return 1
}

# --- probe -----------------------------------------------------------------------------------
# probe_once <ticket> -> deja POUT (salida) y PRC (codigo); el ticket va por stdin.
probe_once() {
  local t0
  t0="$(now_ms)"
  POUT="$(printf '%s\n' "$1" | "$ROOT/$PROBE_REL" --host 127.0.0.1 --port "$PORT" --timeout-ms 30000 2>&1)"
  PRC=$?
  PMS=$(( $(now_ms) - t0 ))
  POUT="${POUT//$'\r'/}"
}
# hold_start <nombre> <ticket>: probe que se queda conectado hasta que se borre su archivo testigo
# (se cierra su stdin -> desconexion ordenada); su salida va a $TMPD/probe-<nombre>.out.
hold_start() {
  local name="$1" flag="$TMPD/hold-$1" out="$TMPD/probe-$1.out"
  : > "$flag"; : > "$out"
  { printf '%s\n' "$2"; while [ -e "$flag" ]; do sleep 0.3; done; } | \
    "$ROOT/$PROBE_REL" --host 127.0.0.1 --port "$PORT" --timeout-ms 30000 --hold-sec 1500 --until-eof > "$out" 2>&1 &
  HOLD_PID[$name]=$!
  HOLD_OUT[$name]="$out"
  sleep 0.3
  local w; w="$(cat "/proc/${HOLD_PID[$name]}/winpid" 2>/dev/null || true)"
  [[ "$w" =~ ^[0-9]+$ ]] && WINPIDS+=("$w")
}
hold_stop() { # hold_stop <nombre> [espera_s]: cierra su stdin y espera a que salga
  local name="$1" to="${2:-15}" pid="${HOLD_PID[$1]:-}" end
  rm -f "$TMPD/hold-$name"
  [ -n "$pid" ] || return 0
  end=$((SECONDS + to))
  while kill -0 "$pid" 2>/dev/null && [ $SECONDS -lt $end ]; do sleep 0.2; done
  if kill -0 "$pid" 2>/dev/null; then kill -KILL "$pid" 2>/dev/null; return 1; fi
  return 0
}
hold_alive() { kill -0 "${HOLD_PID[$1]:-0}" 2>/dev/null; }

# wait_for <archivo> <desde_linea> <ERE> <timeout_s> [pid]: 0 si aparece tras esa linea; 1 timeout;
# 2 si el proceso pid murio antes.
wait_for() {
  local f="$1" from="$2" re="$3" to="$4" pid="${5:-}" end=$((SECONDS + $4))
  while :; do
    tail -n +"$((from + 1))" "$f" 2>/dev/null | grep -aEq -- "$re" && return 0
    if [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; then
      tail -n +"$((from + 1))" "$f" 2>/dev/null | grep -aEq -- "$re" && return 0
      return 2
    fi
    [ $SECONDS -ge $end ] && return 1
    sleep 0.25
  done
}
lines_of() { wc -l < "$1" 2>/dev/null | tr -d ' ' || echo 0; }
last_match() { tail -n +"$(( $2 + 1 ))" "$1" 2>/dev/null | grep -aE -- "$3" | tail -n 1; }

# --- motor -----------------------------------------------------------------------------------
engine_start() { # engine_start create|load
  ENGINE_N=$((ENGINE_N + 1))
  ENGINE_LOG="$TMPD/engine-$ENGINE_N.log"
  : > "$ENGINE_LOG"
  local args=(--world "$WORLD_NAME" --user-dir "$USER_DIR" --port "$PORT" --players 4
              --autosave-minutes 0 --db --world-slug "$WORLD_SLUG" --save-interval-sec "$SAVE_INT")
  [ "$1" = "create" ] && args+=(--create-world)
  ( cd "$ROOT" && exec bash "$INFRA/engine-env.sh" --db "$DEV_DB" -- "./$SERVER_REL" "${args[@]}" ) >> "$ENGINE_LOG" 2>&1 &
  ENGINE_PID=$!
  STARTED=1
  ENGINE_WINPID=""
}
engine_note_winpid() {
  local w; w="$(cat "/proc/$ENGINE_PID/winpid" 2>/dev/null || true)"
  if [[ "$w" =~ ^[0-9]+$ ]]; then ENGINE_WINPID="$w"; WINPIDS+=("$w"); fi
}
engine_alive() { [ -n "$ENGINE_PID" ] && kill -0 "$ENGINE_PID" 2>/dev/null; }
engine_wait_exit() { # engine_wait_exit <timeout_s>: 0 si salio
  local end=$((SECONDS + $1))
  while engine_alive && [ $SECONDS -lt $end ]; do sleep 0.5; done
  ! engine_alive
}
engine_wait_ready() { # 0 listo; deja READY_S
  local t0=$SECONDS r
  wait_for "$ENGINE_LOG" 0 '^Server ready' 900 "$ENGINE_PID"; r=$?
  READY_S=$((SECONDS - t0))
  [ $r -eq 0 ] || return $r
  grep -aq '^\[persistence\] persistencia activa: mundo valle-muerto' "$ENGINE_LOG" || return 3
  engine_note_winpid
  return 0
}
engine_tail() { [ -n "$ENGINE_LOG" ] && { echo "  --- ultimas lineas de $(basename "$ENGINE_LOG") ---"; tail -n "${1:-25}" "$ENGINE_LOG" | sed 's/^/  | /'; }; }

# --- filas del personaje -------------------------------------------------------------------------
acc_id() { psql_q "select id from accounts where username = :'u';" "u=$1"; }
# row <account_id> -> "id|status|version|sv|x,y,z|saved_epoch|age_s" del personaje vivo (o vacio)
row() {
  psql_q "select id || '|' || status || '|' || version || '|' || coalesce(savegame_version::text, 'null') || '|'
   || pos_x || ',' || pos_y || ',' || pos_z || '|' || coalesce(extract(epoch from saved_at)::bigint::text, 'null') || '|'
   || coalesce(extract(epoch from now() - saved_at)::int::text, 'null')
   from characters where account_id = :'a'::uuid and status = 'alive';" "a=$1"
}
db_epoch() { psql_q "select extract(epoch from now())::bigint;"; }
field() { local a; IFS='|' read -r -a a <<< "$1"; printf '%s' "${a[$(( $2 - 1 ))]-}"; }  # field "<a|b|c>" <n> (1-based)

# --- postgres: congelar/parar y volver (SOLO el servicio postgres del proyecto cdda-infra) -----
pg_health() { docker inspect -f '{{.State.Health.Status}}' "$1" 2>/dev/null | tr -d '\r'; }
pg_restore_service() { # vuelve a dejar postgres (y lo que dependa) en marcha y sano
  local svc st end
  if [ "$PG_PAUSED" = "1" ]; then "${COMPOSE[@]}" unpause postgres >/dev/null 2>&1; PG_PAUSED=0; fi
  if [ "$PG_STOPPED" = "1" ]; then "${COMPOSE[@]}" start postgres >/dev/null 2>&1; PG_STOPPED=0; fi
  for svc in postgres redis gateway; do
    st="$(docker inspect -f '{{.State.Running}}' "cdda-infra-$svc-1" 2>/dev/null | tr -d '\r')"
    [ "$st" = "true" ] || "${COMPOSE[@]}" start "$svc" >/dev/null 2>&1
  done
  end=$((SECONDS + 150))
  while [ $SECONDS -lt $end ]; do
    [ "$(pg_health "$PG_CONTAINER")" = "healthy" ] && [ "$(pg_health "$GW_CONTAINER")" = "healthy" ] \
      && [ "$(pg_health cdda-infra-redis-1)" = "healthy" ] && return 0
    sleep 1
  done
  return 1
}

# --- limpieza ------------------------------------------------------------------------------------
leftover_procs() { # imprime los PID de Windows lanzados por esta ejecucion que siguen vivos
  local w out
  for w in "${WINPIDS[@]}"; do
    out="$(tasklist /FI "PID eq $w" /FO CSV /NH 2>/dev/null | tr -d '\r')"
    case "$out" in *cataclysm-server.exe*|*cataclysm-probe.exe*) printf '%s ' "$w" ;; esac
  done
}
cleanup() {
  local rc=$? n out snap1 left_dirs procs
  [ "$CLEANED" = "1" ] && return
  CLEANED=1
  trap - EXIT INT TERM
  echo "--- limpieza ---"
  # 1) postgres de vuelta (si esta ejecucion lo congelo o lo paro)
  if [ "$PG_PAUSED" = "1" ] || [ "$PG_STOPPED" = "1" ]; then
    if pg_restore_service; then ok "cleanup_postgres_back (postgres de nuevo en marcha y sano)"
    else fail cleanup_postgres_back "postgres/gateway no volvieron a estar sanos en 150 s: revisar make -C infra ps"; fi
  fi
  # 2) probes
  for n in "${!HOLD_PID[@]}"; do hold_stop "$n" 5 >/dev/null 2>&1; done
  # 3) motor
  if engine_alive; then
    info "el motor sigue vivo: kill -INT y espera (<= 120 s)"
    kill -INT "$ENGINE_PID" 2>/dev/null
    engine_wait_exit 120 || { info "no salio: kill -9"; kill -KILL "$ENGINE_PID" 2>/dev/null; engine_wait_exit 10; }
  fi
  procs="$(leftover_procs)"
  if [ -n "$procs" ]; then
    info "procesos propios aun vivos (PID Windows $procs): taskkill /F"
    for n in $procs; do taskkill /F /PID "$n" >/dev/null 2>&1; done
    sleep 1
    procs="$(leftover_procs)"
  fi
  # 4) filas propias y reloj (solo si la instantanea inicial existe: si no, no se creo nada)
  if [ -n "$SNAP0" ]; then
    if ! [[ "$PREFIX" =~ ^e2eeng_[0-9a-f]{16}_$ ]]; then
      fail cleanup "prefijo invalido: no se borra nada"
    else
      out="$(psql_q "begin;
create temp table e2e_acc on commit drop as select id, username from accounts where starts_with(username, :'p');
delete from sessions   where account_id in (select id from e2e_acc);
delete from characters where account_id in (select id from e2e_acc);
delete from audit_log  where actor in (select username from e2e_acc) or actor in (select id::text from e2e_acc);
delete from accounts   where id in (select id from e2e_acc);
commit;" "p=$PREFIX")"
      [ -n "$out" ] && fail cleanup_rows "borrado de filas propias: ${out:0:300}"
      if [ -n "$WLD" ] && [ -n "$CLOCK0" ]; then
        out="$(psql_q "update world_clock set current_turn = split_part(:'c', '|', 1)::bigint,
          updated_at = split_part(:'c', '|', 2)::timestamptz where world_id = :'w'::uuid;" "c=$CLOCK0" "w=$WLD")"
        [ -n "$out" ] && fail cleanup_clock "restaurar world_clock: ${out:0:300}"
      fi
      snap1="$(snapshot)"
      if [ "$snap1" = "$SNAP0" ]; then
        ok "cleanup_db (filas propias borradas y world_clock restaurado: instantanea de cdda identica a la inicial: ${snap1%% md5=*})"
      else
        fail cleanup_db "la instantanea de cdda NO coincide con la inicial: antes '${SNAP0}' despues '${snap1}'"
      fi
    fi
  fi
  # 5) directorios
  if [[ "$USER_DIR" =~ ^\.e2e-engine-user-[0-9a-f]{12}/$ ]] && [ -d "$ROOT/$USER_DIR" ]; then rm -rf -- "${ROOT:?}/$USER_DIR"; fi
  if [ -n "$TMPD" ] && [ -d "$TMPD" ]; then
    if [ "$KEEP_LOGS" = "1" ]; then info "registros conservados en $TMPD (--keep-logs)"; else rm -rf -- "$TMPD"; fi
  fi
  left_dirs=""
  [ -e "$ROOT/$USER_DIR" ] && left_dirs="$USER_DIR"
  if [ "$STARTED" = "1" ] || [ -n "$SNAP0" ]; then
    if [ -z "$procs" ] && [ -z "$left_dirs" ]; then ok "cleanup_leftovers (0 procesos propios vivos, user-dir borrado)"
    else fail cleanup_leftovers "procesos propios vivos: '${procs}' directorios: '${left_dirs}'"; fi
  fi
  if [ "$FAILS" -eq 0 ] && [ $rc -eq 0 ]; then
    echo "E2E-ENGINE OK ($([ "$FAULTS" = 1 ] && echo 'aceptacion + fallos' || echo aceptacion)): todos los pasos pasaron; peticiones al gateway: $REQS (planificadas $PLANNED, limite global 60/min)"
    exit 0
  fi
  [ "$FAILS" -eq 0 ] && echo "FAIL script: el script termino con codigo $rc antes de completar los pasos"
  echo "E2E-ENGINE FAIL: $FAILS paso(s) fallaron; peticiones al gateway: $REQS"
  exit 1
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# =================================================================================================
# 0. requisitos (claros y antes de tocar nada)
# =================================================================================================
[ -n "$CURL" ] || abort prereq "no se encuentra curl"
[ -f "$INFRA/.env" ] || abort prereq "no existe infra/.env (make -C infra up)"
[ -x "$ROOT/$SERVER_REL" ] || abort prereq "no existe $SERVER_REL: compila antes (export PATH=/c/msys64/ucrt64/bin:\$PATH; cmake --build build-client --target cataclysm-server -j1)"
[ -x "$ROOT/$PROBE_REL" ] || abort prereq "no existe $PROBE_REL: compila antes (cmake --build build-client --target cataclysm-probe -j1)"
help_out="$(cd "$ROOT" && bash "$INFRA/engine-env.sh" --db "$DEV_DB" -- "./$SERVER_REL" --help 2>&1)"
[[ "$help_out" == *"--db --world-slug SLUG"* ]] || abort prereq "$SERVER_REL no es un binario DB=ON (su --help no lista --db): recompila con -DNET=ON -DDB=ON"
help_out=""
for c in "$PG_CONTAINER" "$GW_CONTAINER" cdda-infra-redis-1; do
  [ "$(pg_health "$c")" = "healthy" ] || abort prereq "el contenedor $c no esta sano: make -C infra up"
done
[ "$(docker inspect -f '{{index .Config.Labels "com.docker.compose.project"}}' "$PG_CONTAINER" | tr -d '\r')" = "cdda-infra" ] \
  || abort prereq "$PG_CONTAINER no es del proyecto cdda-infra"
running="$(tasklist /FI "IMAGENAME eq cataclysm-server.exe" /FO CSV /NH 2>/dev/null | tr -d '\r' | grep -c 'cataclysm-server.exe')"
[ "$running" = "0" ] || abort prereq "ya hay $running cataclysm-server.exe en marcha: paralos antes (memoria justa y un solo motor por mundo de la BD)"
[ "$(psql_q "select current_database();")" = "$DEV_DB" ] || abort prereq "la base de desarrollo no es $DEV_DB"
[[ "$TOKEN" =~ ^[0-9a-f]{16}$ ]] && [ ${#PW_A} -eq 37 ] || abort prereq "no se pudieron generar valores aleatorios"
ok "prereq (servidor DB=ON y probe compilados, pila sana, ningun motor en marcha)"

# barrido de restos de ejecuciones matadas: cuentas e2eeng_* ('_' escapado) y su rastro
out="$(psql_q "begin;
create temp table st on commit drop as select id, username from accounts where username like 'e2eeng\_%' escape '\';
with s as (delete from sessions where account_id in (select id from st) returning 1) select count(*) from s;
with c as (delete from characters where account_id in (select id from st) returning 1) select count(*) from c;
with l as (delete from audit_log where actor in (select username from st) or actor in (select id::text from st) returning 1) select count(*) from l;
with a as (delete from accounts where id in (select id from st) returning 1) select count(*) from a;
commit;")"
out="${out//$'\n'/ }"
[[ "$out" =~ ^[0-9]+\ [0-9]+\ [0-9]+\ [0-9]+$ ]] || abort sweep "barrido fallido: ${out:0:200}"
info "barrido de restos e2eeng_*: sesiones/personajes/auditoria/cuentas = $out"
for d in "$ROOT"/.e2e-engine-user-*/; do
  [ -d "$d" ] || continue
  case "$(basename "$d")" in .e2e-engine-user-[0-9a-f]*) rm -rf -- "$d"; info "user-dir obsoleto borrado: $(basename "$d")" ;; esac
done

WLD="$(psql_q "select id from worlds where slug = :'s' and status = 'active';" "s=$WORLD_SLUG")"
[[ "$WLD" =~ $UUID_RE ]] || abort prereq "no se encuentra el mundo activo $WORLD_SLUG en $DEV_DB"
CLOCK0="$(psql_q "select current_turn || '|' || updated_at from world_clock where world_id = :'w'::uuid;" "w=$WLD")"
[[ "$CLOCK0" =~ ^[0-9]+\|.+ ]] || abort prereq "el mundo no tiene fila world_clock: $CLOCK0"
SNAP0="$(snapshot)"
[[ "$SNAP0" =~ ^accounts=[0-9]+\ sessions=[0-9]+\ characters=[0-9]+\ audit_log=[0-9]+\ md5=[0-9a-f]{32}$ ]] || { SNAP0=""; abort snapshot "no se pudo tomar la instantanea de cdda"; }
ok "snapshot (cdda antes: ${SNAP0%% md5=*}; world_clock $WORLD_SLUG = ${CLOCK0%%|*})"

# valores de los secretos SOLO para contar apariciones en los registros (nunca se imprimen)
env_get() { local line v=""; while IFS= read -r line || [ -n "$line" ]; do line="${line%$'\r'}"; case "$line" in "$1="*) v="${line#*=}" ;; esac; done < "$INFRA/.env"; printf '%s' "$v"; }
SEC_TICKET="$(env_get TICKET_SECRET)"
SEC_ENGPW="$(env_get ENGINE_DB_PASSWORD)"
[ ${#SEC_TICKET} -ge 32 ] && [ ${#SEC_ENGPW} -ge 16 ] || abort prereq "TICKET_SECRET o ENGINE_DB_PASSWORD ausentes en infra/.env"

TMPD="$(mktemp -d)" || abort prereq "mktemp -d"
PORT=$(( 20000 + 0x${TOKEN:12:4} % 9000 ))
info "e2e-engine: modo $([ "$FAULTS" = 1 ] && echo 'aceptacion + fallos' || echo aceptacion); usuarios ${USER_A}/${USER_B}; puerto UDP $PORT; user-dir $USER_DIR"

# =================================================================================================
# 1. presupuesto del gateway y arranque del motor (en paralelo con el registro)
# =================================================================================================
budget_probe() {
  docker exec -i cdda-infra-redis-1 sh -c '
    export REDISCLI_AUTH="$REDIS_PASSWORD"
    now=$(date +%s); w=$((now / 60)); max=0
    for k in $(redis-cli --scan --pattern "rl:ip:*:$w"); do
      case "$k" in rl:ip:127.0.0.1:*) continue ;; esac
      v=$(redis-cli get "$k"); [ -n "$v" ] && [ "$v" -gt "$max" ] && max=$v
    done
    echo "$max $((60 - now % 60))"' 2>/dev/null | tr -d '\r'
}
probe_b="$(budget_probe)"
if [[ "$probe_b" =~ ^([0-9]+)\ ([0-9]+)$ ]]; then
  used="${BASH_REMATCH[1]}"; left="${BASH_REMATCH[2]}"
  if [ $((used + 5)) -gt 60 ]; then info "presupuesto casi agotado ($used/60): espero ${left}s"; sleep $((left + 1)); fi
  ok "budget (usadas $used/60 en la ventana actual; esta ejecucion planifica $PLANNED repartidas en varios minutos)"
else
  info "aviso: no se pudo leer el contador global en Redis"
fi

engine_start create
info "motor arrancado (PID MSYS $ENGINE_PID): esperando 'Server ready' (mundo nuevo: 1-4 min)"

req GET /healthz
[ "$ST" = "200" ] && [ "$BODY" = '{"status":"ok"}' ] && ok "health (200)" || abort health "gateway: $(show)"
for who in A B; do
  if [ "$who" = A ]; then u="$USER_A"; p="$PW_A"; else u="$USER_B"; p="$PW_B"; fi
  req POST /v1/register - "{\"username\":\"$u\",\"password\":\"$p\"}"
  id="$(jstr "$BODY" account_id)"
  [ "$ST" = "201" ] && [[ "$id" =~ $UUID_RE ]] && [ "$(acc_id "$u")" = "$id" ] && ok "register_$who (201, $id)" || abort "register_$who" "$(show)"
  req POST /v1/login - "{\"username\":\"$u\",\"password\":\"$p\"}"
  at="$(jstr "$BODY" access_token)"
  [ "$ST" = "200" ] && [ -n "$at" ] || abort "login_$who" "codigo $ST"
  SECRETS+=("$at" "$(jstr "$BODY" refresh_token)")
  if [ "$who" = A ]; then ACC_A="$id"; AT_A="$at"; else ACC_B="$id"; AT_B="$at"; fi
  ok "login_$who (200)"
done
PW_A=""; PW_B=""

engine_wait_ready; r=$?
case $r in
  0) ok "engine_ready (Server ready + persistencia activa en ${READY_S}s; PID Windows ${ENGINE_WINPID:-?})" ;;
  2) engine_tail; abort engine_ready "el motor termino antes de estar listo" ;;
  3) engine_tail; abort engine_ready "'Server ready' sin la linea '[persistence] persistencia activa: mundo valle-muerto'" ;;
  *) engine_tail; abort engine_ready "sin 'Server ready' en 900 s" ;;
esac

# =================================================================================================
# 2. aceptacion
# =================================================================================================
# ticket para la prueba de caducidad: se pide YA y se usa pasado su exp (>= 61 s)
join "$AT_A" || abort join_expiry "join: $(show)"
T_EXPIRY="$JT"; T_EXPIRY_EXP="$JEXP"; T_EXPIRY_HOST="$JHOST"
SKEW=$(( T_EXPIRY_EXP - 60 - T_EXPIRY_HOST ))
ok "join_expiry (ticket de ${#T_EXPIRY} bytes, exp=$T_EXPIRY_EXP; reloj gateway - reloj anfitrion ~ ${SKEW}s)"
sleep 1.2                                 # dos join de la misma cuenta en el mismo segundo = mismo ticket (sin jti)
join "$AT_A" || abort join_t1 "join: $(show)"
T1="$JT"
ok "join_t1"

# 2.1 ticket manipulado (un caracter del payload, firma intacta) -> ticket_signature
p64="${T1%%.*}"; sig="${T1#*.}"; c="${p64:10:1}"; if [ "$c" = "A" ]; then r="B"; else r="A"; fi
probe_once "${p64:0:10}$r${p64:11}.$sig"
[ "$PRC" = "1" ] && [ "$POUT" = "REJECTED ticket_signature" ] && ok "probe_tampered (REJECTED ticket_signature en ${PMS} ms)" \
  || fail probe_tampered "esperado 'REJECTED ticket_signature' y codigo 1; obtenido codigo $PRC: ${POUT:0:200}"

# 2.2 ticket valido -> ADMITTED (se queda conectado: probe A1)
mark="$(lines_of "$ENGINE_LOG")"
hold_start A1 "$T1"
if wait_for "${HOLD_OUT[A1]}" 0 '^(ADMITTED|REJECTED|ERROR)' 40; then
  first="$(head -n 1 "${HOLD_OUT[A1]}" | tr -d '\r')"
  [[ "$first" =~ ^ADMITTED\ player_id=[0-9]+$ ]] && ok "probe_admitted ($first)" || abort probe_admitted "primera linea del probe: ${first:0:200}"
else
  abort probe_admitted "el probe no respondio en 40 s: $(head -c 300 "${HOLD_OUT[A1]}")"
fi
if wait_for "$ENGINE_LOG" "$mark" "avatar listo: cliente [0-9]+ personaje [0-9a-f-]{36} id [0-9]+ origen new" 20; then
  ok "engine_avatar_new ($(last_match "$ENGINE_LOG" "$mark" 'avatar listo' | sed 's/^\[persistence\] //'))"
else
  fail engine_avatar_new "el registro del motor no muestra 'avatar listo ... origen new'"
fi
R="$(row "$ACC_A")"
if [[ "$(field "$R" 1)" =~ $UUID_RE ]] && [ "$(field "$R" 2)" = "alive" ] && [ "$(field "$R" 4)" = "39" ] && [ "$(field "$R" 6)" != "null" ]; then
  CHR_A="$(field "$R" 1)"; ok "row_created (personaje $CHR_A vivo, version $(field "$R" 3), savegame_version 39, guardado al crear)"
else
  fail row_created "fila del personaje de A inesperada: '${R:0:200}'"; CHR_A=""
fi

# 2.3 el MISMO ticket por segunda vez -> ticket_signature (un solo uso), sin echar a A1
mark="$(lines_of "$ENGINE_LOG")"
probe_once "$T1"
[ "$PRC" = "1" ] && [ "$POUT" = "REJECTED ticket_signature" ] && ok "probe_reused (REJECTED ticket_signature: el ticket es de un solo uso)" \
  || fail probe_reused "esperado 'REJECTED ticket_signature'; obtenido codigo $PRC: ${POUT:0:200}"
if wait_for "$ENGINE_LOG" "$mark" 'ticket ya usado' 5; then ok "engine_reuse_logged (el registro dice 'ticket ya usado', sin el ticket)"; else fail engine_reuse_logged "sin 'ticket ya usado' en el registro"; fi
hold_alive A1 && ! grep -aq '^EVENT' "${HOLD_OUT[A1]}" && ok "a1_still_connected (la repeticion no echo al jugador)" || fail a1_still_connected "A1: $(tail -n 3 "${HOLD_OUT[A1]}")"

# 2.4 cuenta baneada (SOLO la desechable B de esta ejecucion): ticket pedido antes de banear
join "$AT_B" || abort join_banned "join B: $(show)"
TB="$JT"
out="$(psql_q "with u as (update accounts set banned = true where username = :'u' and starts_with(username, :'p') returning 1) select count(*) from u;" "u=$USER_B" "p=$PREFIX")"
[ "$out" = "1" ] && ok "ban_b (accounts.banned = true en 1 fila: ${USER_B})" || abort ban_b "update banned: ${out:0:200}"
probe_once "$TB"
[ "$PRC" = "1" ] && [ "$POUT" = "REJECTED banned" ] && ok "probe_banned (REJECTED banned en ${PMS} ms)" \
  || fail probe_banned "esperado 'REJECTED banned'; obtenido codigo $PRC: ${POUT:0:200}"

# 2.5 segunda conexion de la misma cuenta -> la primera recibe 'replaced'
sleep 1.2
join "$AT_A" || abort join_t2 "join: $(show)"
T2="$JT"
mark="$(lines_of "$ENGINE_LOG")"
hold_start A2 "$T2"
if wait_for "${HOLD_OUT[A2]}" 0 '^(ADMITTED|REJECTED|ERROR)' 40 && grep -aEq '^ADMITTED player_id=[0-9]+$' "${HOLD_OUT[A2]}"; then
  ok "probe_second ($(head -n 1 "${HOLD_OUT[A2]}" | tr -d '\r'))"
else
  fail probe_second "segunda conexion: $(head -c 300 "${HOLD_OUT[A2]}")"
fi
if wait_for "${HOLD_OUT[A1]}" 0 '^EVENT replaced' 15; then
  ok "first_replaced (A1: $(grep -a '^EVENT' "${HOLD_OUT[A1]}" | tr '\n' ';' | tr -d '\r'))"
else
  fail first_replaced "A1 no recibio 'replaced': $(tail -n 4 "${HOLD_OUT[A1]}" | tr '\n' ';')"
fi
if wait_for "$ENGINE_LOG" "$mark" "avatar listo: cliente [0-9]+ personaje ${CHR_A:-x} id [0-9]+ origen (handoff|row)" 15; then
  ok "engine_same_character (la segunda conexion continua con el MISMO personaje $CHR_A)"
else
  fail engine_same_character "sin 'avatar listo ... personaje ${CHR_A:-?}' tras la segunda conexion"
fi

# 2.6 ticket sin usar pasado su exp (>= 61 s tras pedirlo) -> ticket_expired
while [ "$(date +%s)" -lt $(( T_EXPIRY_EXP + 1 )) ]; do sleep 0.5; done
probe_once "$T_EXPIRY"
[ "$PRC" = "1" ] && [ "$POUT" = "REJECTED ticket_expired" ] && ok "probe_expired (REJECTED ticket_expired, $(( $(date +%s) - T_EXPIRY_HOST ))s despues de pedirlo)" \
  || fail probe_expired "esperado 'REJECTED ticket_expired'; obtenido codigo $PRC: ${POUT:0:200}"
T_EXPIRY=""

# =================================================================================================
# 3. pruebas de fallo reales (--faults)
# =================================================================================================
if [ "$FAULTS" = "1" ]; then
  hb_turn() { last_match "$ENGINE_LOG" "$1" '^\[server\] turn=' | sed -n 's/^\[server\] turn=\([0-9]*\).*/\1/p'; }

  # 3.1 postgres CONGELADO (docker compose pause): sin RST/FIN, el par TCP del anfitrion es el
  #     proxy de puertos de Docker Desktop (en I3 el escritor NO lo detectaba). Con el plazo de
  #     consulta del cliente (I4, Task 3: 8 s) el escritor DEBE detectarlo: su siguiente escritura
  #     (reloj/lote cada $SAVE_INT turnos) vence a los 8 s -> aviso "base de datos no disponible" y
  #     latido bd=caida (cada 10 s). Cota: $SAVE_INT + 8 + 10 s + holgura de 5 s. Al descongelar los
  #     guardados en cola se escriben (la version de A avanza) y vuelve bd=ok.
  RP="$(row "$ACC_A")"; VP="$(field "$RP" 3)"
  mark="$(lines_of "$ENGINE_LOG")"
  t0="$(now_ms)"
  "${COMPOSE[@]}" pause postgres >/dev/null 2>&1 && PG_PAUSED=1
  [ "$PG_PAUSED" = "1" ] && ok "pg_pause (docker compose pause postgres en $(( $(now_ms) - t0 )) ms)" || abort pg_pause "no se pudo congelar postgres"
  det=""; det_bound=$(( SAVE_INT + 8 + 10 + 5 ))
  if wait_for "$ENGINE_LOG" "$mark" 'bd=caida|base de datos no disponible' 45; then det="$(( ($(now_ms) - t0) / 1000 ))"; fi
  det_line="$(last_match "$ENGINE_LOG" "$mark" 'plazo de consulta vencido' | cut -c1-160)"
  # El congelado dura 45 s en total (como en I3) para ver varios latidos con la BD congelada.
  while [ $(( $(now_ms) - t0 )) -lt 45000 ]; do sleep 0.5; done
  t_thaw="$(now_ms)"
  "${COMPOSE[@]}" unpause postgres >/dev/null 2>&1 && PG_PAUSED=0
  [ "$PG_PAUSED" = "0" ] || abort pg_unpause "no se pudo descongelar postgres"
  turns="$(last_match "$ENGINE_LOG" "$mark" '^\[server\] turn=' | sed -n 's/^\[server\] turn=\([0-9]*\).*/\1/p')"
  if [ -n "$det" ] && [ "$det" -le "$det_bound" ]; then
    MEAS_PAUSE="congelado: el motor marco la BD no disponible a los ~${det}s (cota ${det_bound}s)"
    ok "pause_detected (aviso/bd=caida a los ${det}s <= ${det_bound}s; ${det_line:-sin linea 'plazo de consulta vencido'})"
  else
    MEAS_PAUSE="congelado 45 s: NO detectado en la cota (${det:-nunca}s, cota ${det_bound}s)"
    fail pause_detected "sin aviso ni bd=caida en ${det_bound}s con postgres congelado (detectado: ${det:-nunca})"
  fi
  hb_n="$(tail -n +"$((mark + 1))" "$ENGINE_LOG" | grep -ac '^\[server\] turn=')"
  if [ "$hb_n" -ge 3 ] && hold_alive A2; then ok "pause_tick_continues ($hb_n latidos durante el congelado, ultimo turn=${turns:-?}; A2 conectado; $MEAS_PAUSE)"
  else fail pause_tick_continues "latidos durante el congelado=$hb_n, A2 vivo=$(hold_alive A2 && echo si || echo no)"; fi
  end=$((SECONDS + 60)); thaw_landed=""
  while [ $SECONDS -lt $end ]; do
    RT="$(row "$ACC_A")"
    if [[ "$(field "$RT" 3)" =~ ^[0-9]+$ ]] && [[ "$VP" =~ ^[0-9]+$ ]] && [ "$(field "$RT" 3)" -gt "$VP" ]; then thaw_landed=1; break; fi
    sleep 1
  done
  if [ -n "$thaw_landed" ]; then ok "pause_recovers (tras descongelar la version de A avanza $VP -> $(field "$RT" 3) en $(( ($(now_ms) - t_thaw) / 1000 ))s)"
  else fail pause_recovers "la version de A no avanzo en 60 s tras descongelar ('${RT:0:120}', antes $VP)"; fi
  wait_for "$ENGINE_LOG" "$(lines_of "$ENGINE_LOG")" 'bd=ok' 40 >/dev/null; info "tras descongelar: $(last_match "$ENGINE_LOG" 0 '^\[persistence\] jugadores=' | sed 's/^\[persistence\] //')"

  # 3.2 ticket para la admision durante la caida: se pide JUSTO ANTES de parar (el gateway tambien
  #     necesita la BD; el ticket dura 60 s)
  sleep 1.2
  join "$AT_A" || abort join_outage "join: $(show)"
  T_OUT="$JT"
  ok "join_outage (ticket pedido antes de parar postgres; dura 60 s)"
  R0="$(row "$ACC_A")"; V0="$(field "$R0" 3)"

  # 3.3 postgres PARADO (docker compose stop: SIGINT = parada rapida, cierra las conexiones)
  mark="$(lines_of "$ENGINE_LOG")"
  turn_before="$(hb_turn 0)"
  t0="$(now_ms)"
  PG_STOPPED=1
  "${COMPOSE[@]}" stop postgres >/dev/null 2>&1
  t_stopped="$(now_ms)"
  st="$(docker inspect -f '{{.State.Running}}' "$PG_CONTAINER" | tr -d '\r')"
  [ "$st" = "false" ] && ok "pg_stop (docker compose stop postgres en $(( t_stopped - t0 )) ms)" || abort pg_stop "postgres sigue en marcha ($st)"
  gw_running="$(docker inspect -f '{{.State.Running}}' "$GW_CONTAINER" | tr -d '\r')"
  info "gateway en marcha tras parar postgres: $gw_running"
  if wait_for "$ENGINE_LOG" "$mark" 'bd=caida' 40; then
    DET_STOP=$(( ($(now_ms) - t_stopped) / 1000 ))
    ok "bd_caida (latido con bd=caida ${DET_STOP}s despues de parar; el latido sale cada 10 s y el escritor solo lo nota en su siguiente escritura: reloj cada $SAVE_INT turnos)"
  else
    DET_STOP="no detectado"; fail bd_caida "sin latido bd=caida en 40 s"
  fi
  # admision nueva -> unavailable (falla cerrada), midiendo la latencia
  probe_once "$T_OUT"
  T_OUT=""
  MEAS_ADMIT="${PMS} ms"
  [ "$PRC" = "1" ] && [ "$POUT" = "REJECTED unavailable" ] && ok "admission_unavailable (REJECTED unavailable en ${PMS} ms)" \
    || fail admission_unavailable "esperado 'REJECTED unavailable'; obtenido codigo $PRC en ${PMS} ms: ${POUT:0:200}"
  sleep 12
  turn_during="$(hb_turn "$mark")"
  if hold_alive A2 && ! grep -aq '^EVENT' "${HOLD_OUT[A2]}"; then ok "connected_survives (A2 sigue conectado sin eventos con la BD parada)"
  else fail connected_survives "A2: $(tail -n 3 "${HOLD_OUT[A2]}" | tr '\n' ';')"; fi
  if [[ "$turn_before" =~ ^[0-9]+$ ]] && [[ "$turn_during" =~ ^[0-9]+$ ]] && [ "$turn_during" -gt "$turn_before" ]; then
    ok "tick_continues (turn $turn_before -> $turn_during con la BD parada)"
  else
    fail tick_continues "turn antes='$turn_before' durante='$turn_during'"
  fi
  # desconexion con la BD parada: el guardado final queda EN COLA
  mark2="$(lines_of "$ENGINE_LOG")"
  hold_stop A2 15 && ok "a2_disconnect_during_outage (desconexion ordenada del probe)" || fail a2_disconnect_during_outage "el probe no salio"
  if wait_for "$ENGINE_LOG" "$mark2" '^\[persistence\] jugadores=0 cola=[1-9]' 25; then
    ok "save_queued ($(last_match "$ENGINE_LOG" "$mark2" '^\[persistence\] jugadores=0' | sed 's/^\[persistence\] //'))"
  else
    fail save_queued "sin latido 'jugadores=0 cola>=1' tras la desconexion"
  fi
  # vuelta de postgres
  t0="$(now_ms)"
  "${COMPOSE[@]}" start postgres >/dev/null 2>&1
  if pg_restore_service; then PG_STOPPED=0; ok "pg_start (postgres y gateway sanos en $(( ($(now_ms) - t0) / 1000 ))s)"
  else abort pg_start "postgres/gateway no volvieron a estar sanos"; fi
  end=$((SECONDS + 90)); landed=""
  while [ $SECONDS -lt $end ]; do
    R1="$(row "$ACC_A")"
    if [[ "$(field "$R1" 3)" =~ ^[0-9]+$ ]] && [ "$(field "$R1" 3)" -gt "$V0" ]; then landed=1; break; fi
    sleep 1
  done
  MEAS_RECOVER="$(( ($(now_ms) - t0) / 1000 ))s desde 'start postgres'"
  if [ -n "$landed" ]; then ok "queued_save_lands (version $V0 -> $(field "$R1" 3), saved_at hace $(field "$R1" 7)s; $MEAS_RECOVER)"
  else fail queued_save_lands "la version no avanzo en 90 s: '${R1:0:200}'"; fi
  wait_for "$ENGINE_LOG" "$(lines_of "$ENGINE_LOG")" 'bd=ok' 30 && ok "bd_ok_again ($(last_match "$ENGINE_LOG" 0 '^\[persistence\] jugadores=' | sed 's/^\[persistence\] //'))" \
    || fail bd_ok_again "sin latido bd=ok tras volver postgres"

  # 3.4 kill -9 con el jugador conectado, cerrojo obsoleto, rearranque, reconexion.
  #     Reconexion tras la caida: la conexion del hilo de admision quedo rota durante la parada y
  #     la PRIMERA admision despues puede fallar cerrada (unavailable) mientras se reconecta; el
  #     contrato del cliente es pedir un ticket NUEVO y reintentar (>= 1 s entre join): se hace
  #     como mucho una vez y se informa.
  sleep 1.2
  join "$AT_A" || abort join_a3 "join: $(show)"
  mark="$(lines_of "$ENGINE_LOG")"
  hold_start A3 "$JT"
  wait_for "${HOLD_OUT[A3]}" 0 '^(ADMITTED|REJECTED|ERROR)' 40
  A3_NOTE="al primer intento"
  if grep -aq '^REJECTED unavailable' "${HOLD_OUT[A3]}"; then
    MEAS_FIRST_ADMIT="la primera admision tras volver postgres dio 'unavailable' ($(last_match "$ENGINE_LOG" "$mark" 'BD no disponible' | sed 's/^\[admission\] //' | cut -c1-120)); el reintento con ticket nuevo entro"
    info "primera admision tras la vuelta: REJECTED unavailable (conexion de admision obsoleta); reintento con un ticket nuevo"
    hold_stop A3 5 >/dev/null
    sleep 1.2
    join "$AT_A" || abort join_a3_retry "join: $(show)"
    mark="$(lines_of "$ENGINE_LOG")"
    hold_start A3 "$JT"
    A3_NOTE="al segundo intento (el primero: unavailable)"
  else
    MEAS_FIRST_ADMIT="la primera admision tras volver postgres entro sin reintento"
  fi
  wait_for "${HOLD_OUT[A3]}" 0 '^ADMITTED' 40 && ok "probe_a3_admitted (reconexion tras la caida con un ticket NUEVO, $A3_NOTE)" || abort probe_a3_admitted "$(head -c 300 "${HOLD_OUT[A3]}")"
  wait_for "$ENGINE_LOG" "$mark" "avatar listo: .*personaje ${CHR_A:-x} .*origen (handoff|row)" 15 && ok "a3_same_character" || fail a3_same_character "sin 'avatar listo' del mismo personaje"
  sleep $(( SAVE_INT * 3 ))                 # al menos dos lotes periodicos
  # La fila de referencia se lee DESPUES de la muerte: un guardado por lotes puede confirmarse
  # justo en el instante del kill (es un UPDATE versionado completo, no una escritura a medias).
  T_KILL="$(db_epoch)"
  kill -KILL "$ENGINE_PID" 2>/dev/null
  if engine_wait_exit 15; then ok "kill9 (motor terminado con kill -9 con A conectado)"
  else abort kill9 "el motor sigue vivo tras kill -9"; fi
  sleep 3                                    # que termine (o se aborte) cualquier transaccion en vuelo
  RK="$(row "$ACC_A")"; VK="$(field "$RK" 3)"; SK="$(field "$RK" 6)"
  wait_for "${HOLD_OUT[A3]}" 0 '^EVENT disconnected' 60 >/dev/null; hold_stop A3 5 >/dev/null
  if [[ "$SK" =~ ^[0-9]+$ ]] && [[ "$T_KILL" =~ ^[0-9]+$ ]] && [ $(( T_KILL - SK )) -le $(( SAVE_INT + 5 )) ]; then
    ok "kill9_loss_bound (ultimo guardado de la fila $(( T_KILL - SK ))s antes del kill (negativo = confirmado en el mismo instante) <= intervalo $SAVE_INT s + 5 s; version $VK)"
  else fail kill9_loss_bound "fila tras el kill '${RK:0:200}', kill en $T_KILL (intervalo $SAVE_INT)"; fi
  sleep 5
  R2="$(row "$ACC_A")"
  [ "$(field "$R2" 3)" = "$VK" ] && [ "$(field "$R2" 2)" = "alive" ] && [ "$(field "$R2" 1)" = "$CHR_A" ] \
    && ok "row_intact_after_kill (misma fila $CHR_A, version $VK, viva)" || fail row_intact_after_kill "antes '$RK' despues '$R2'"
  LOCK="$ROOT/${USER_DIR}save/$WORLD_NAME/server.lock"
  if [ -e "$LOCK" ]; then rm -f -- "$LOCK" && ok "stale_lock_removed (cerrojo obsoleto del cierre sucio retirado)"; else fail stale_lock_removed "no habia server.lock tras kill -9"; fi
  engine_start load
  engine_wait_ready; r=$?
  [ $r -eq 0 ] && ok "engine_restart (mismo mundo cargado de disco en ${READY_S}s)" || { engine_tail; abort engine_restart "codigo $r"; }
  sleep 1.2
  join "$AT_A" || abort join_a4 "join: $(show)"
  RB="$(row "$ACC_A")"
  mark="$(lines_of "$ENGINE_LOG")"
  hold_start A4 "$JT"
  wait_for "${HOLD_OUT[A4]}" 0 '^ADMITTED' 40 && ok "probe_a4_admitted" || abort probe_a4_admitted "$(head -c 300 "${HOLD_OUT[A4]}")"
  if wait_for "$ENGINE_LOG" "$mark" "avatar listo: .*personaje ${CHR_A:-x} .*origen row en " 20; then
    ln="$(last_match "$ENGINE_LOG" "$mark" 'avatar listo')"
    pos="$(printf '%s' "$ln" | sed -n 's/.* en \(-\{0,1\}[0-9]*,-\{0,1\}[0-9]*,-\{0,1\}[0-9]*\).*/\1/p')"
    if [ "$pos" = "$(field "$RB" 5)" ] && [ "$(field "$RB" 3)" = "$VK" ]; then
      ok "restored_from_row (personaje $CHR_A cargado de la fila: posicion $pos = fila, version $VK sin cambios por el reinicio)"
    elif [ "$(field "$RB" 3)" = "$VK" ] && tail -n +"$((mark + 1))" "$ENGINE_LOG" | grep -aqF "AVISO: la posición guardada $(field "$RB" 5) está fuera de la burbuja"; then
      # Camino documentado (una sola burbuja): tras el kill -9 el mundo vuelve a su ultimo guardado
      # en disco y la burbuja puede quedar en otro sitio; la posicion de la fila queda fuera y el
      # motor coloca al personaje junto al primario, con aviso.
      ok "restored_from_row (personaje $CHR_A cargado de la fila, version $VK sin cambios; su posicion guardada $(field "$RB" 5) quedo FUERA de la burbuja del mundo recargado: colocado junto al primario en $pos, con el aviso documentado)"
    else
      fail restored_from_row "linea '${ln:0:200}' posicion '$pos' fila '$RB' version esperada $VK"
    fi
  else
    fail restored_from_row "sin 'avatar listo ... origen row' del personaje $CHR_A"
  fi

  # 3.5 parada ordenada con postgres CONGELADO (I4, Task 3). Antes no tenia cota; ahora la acota el
  #     plazo de consulta del cliente: puerta y lector ociosos (0 s) + escritor T=10 s + <= 8 s del
  #     trabajo en curso (+ guardado del mundo). Se exige salir en <= 60 s (cota documentada en
  #     docs/infra.md: <= 49 s + guardado del mundo). Lo encolado al apagar se pierde (lost>=0) y la
  #     fila conserva su ultimo guardado confirmado.
  sleep $(( SAVE_INT + 2 ))                 # un lote confirmado antes de congelar
  RZ="$(row "$ACC_A")"; VZ="$(field "$RZ" 3)"
  mark="$(lines_of "$ENGINE_LOG")"
  "${COMPOSE[@]}" pause postgres >/dev/null 2>&1 && PG_PAUSED=1
  [ "$PG_PAUSED" = "1" ] || abort pg_pause_stop "no se pudo congelar postgres"
  sleep 2
  t0="$(now_ms)"
  kill -INT "$ENGINE_PID" 2>/dev/null
  if engine_wait_exit 90; then
    MEAS_FROZEN_STOP="$(( ($(now_ms) - t0) / 1000 ))s"
    lostl="$(last_match "$ENGINE_LOG" "$mark" 'escritor detenido' | sed 's/^\[persistence\] //')"
    if [ "$(( ($(now_ms) - t0) / 1000 ))" -le 60 ] && [ -n "$lostl" ] && \
       grep -aq '^\[server\] exit code 0' <(tail -n +"$((mark + 1))" "$ENGINE_LOG"); then
      ok "frozen_graceful_stop (salio en $MEAS_FROZEN_STOP con postgres congelado, <= 60 s; $lostl)"
    else
      fail frozen_graceful_stop "salio en $MEAS_FROZEN_STOP; '${lostl:-sin escritor detenido}'; $(tail -n 3 "$ENGINE_LOG" | tr '\n' ';')"
    fi
  else
    MEAS_FROZEN_STOP="no salio en 90 s"
    fail frozen_graceful_stop "el motor no salio en 90 s con postgres congelado"
    kill -KILL "$ENGINE_PID" 2>/dev/null; engine_wait_exit 15
  fi
  "${COMPOSE[@]}" unpause postgres >/dev/null 2>&1 && PG_PAUSED=0
  [ "$PG_PAUSED" = "0" ] || abort pg_unpause_stop "no se pudo descongelar postgres"
  pg_restore_service || abort pg_health_after_frozen_stop "postgres/redis/gateway no volvieron a estar sanos"
  wait_for "${HOLD_OUT[A4]}" 0 '^EVENT disconnected' 30 >/dev/null; hold_stop A4 5 >/dev/null
  sleep 3                                    # una sentencia abandonada puede aplicarse al descongelar
  R5="$(row "$ACC_A")"
  if [ "$(field "$R5" 1)" = "$CHR_A" ] && [ "$(field "$R5" 2)" = "alive" ] && [[ "$(field "$R5" 3)" =~ ^[0-9]+$ ]] && \
     [ "$(field "$R5" 3)" -ge "$VZ" ]; then
    ok "row_intact_after_frozen_stop (fila $CHR_A viva, version $VZ -> $(field "$R5" 3): ultimo guardado confirmado o la sentencia abandonada aplicada al descongelar)"
  else
    fail row_intact_after_frozen_stop "antes '$RZ' despues '$R5'"
  fi
  [ -e "$LOCK" ] && { rm -f -- "$LOCK"; info "server.lock presente tras la parada congelada: retirado"; }
  # Tercer arranque: la parada ordenada SANA de la seccion 4 se hace sobre este motor.
  engine_start load
  engine_wait_ready; r=$?
  [ $r -eq 0 ] && ok "engine_restart_2 (mismo mundo en ${READY_S}s, tras la parada congelada)" || { engine_tail; abort engine_restart_2 "codigo $r"; }
  sleep 1.2
  join "$AT_A" || abort join_a5 "join: $(show)"
  mark="$(lines_of "$ENGINE_LOG")"
  hold_start A5 "$JT"
  wait_for "${HOLD_OUT[A5]}" 0 '^(ADMITTED|REJECTED|ERROR)' 40
  if grep -aq '^REJECTED unavailable' "${HOLD_OUT[A5]}"; then
    info "primera admision del tercer motor: REJECTED unavailable; reintento con un ticket nuevo"
    hold_stop A5 5 >/dev/null
    sleep 1.2
    join "$AT_A" || abort join_a5_retry "join: $(show)"
    hold_start A5 "$JT"
  fi
  wait_for "${HOLD_OUT[A5]}" 0 '^ADMITTED' 40 && ok "probe_a5_admitted" || abort probe_a5_admitted "$(head -c 300 "${HOLD_OUT[A5]}")"
  wait_for "$ENGINE_LOG" "$mark" "avatar listo: .*personaje ${CHR_A:-x} .*origen row" 20 && ok "a5_same_character" || fail a5_same_character "sin 'avatar listo ... origen row' del personaje $CHR_A"
  HOLD_FINAL=A5
else
  HOLD_FINAL=A2
fi

# =================================================================================================
# 4. parada ordenada con senal real (kill -INT = Ctrl+C del proceso nativo; mismo manejador que
#    SIGTERM): guardado final, lost=0, saved_at reciente
# =================================================================================================
RS="$(row "$ACC_A")"; VS="$(field "$RS" 3)"
sleep 1
T_STOP="$(db_epoch)"
mark="$(lines_of "$ENGINE_LOG")"
t0="$(now_ms)"
kill -INT "$ENGINE_PID" 2>/dev/null
if wait_for "$ENGINE_LOG" "$mark" '^\[server\] shutdown requested \(SIGINT' 15; then ok "signal_delivered (el motor recibio la senal: 'shutdown requested (SIGINT / Ctrl+C)')"
else fail signal_delivered "el motor no registro la senal en 15 s"; fi
if engine_wait_exit 120; then
  ok "graceful_exit (salio en $(( ($(now_ms) - t0) / 1000 ))s; presupuesto de apagado <= 52 s + guardado del mundo con la base sana (docs/infra.md))"
else
  fail graceful_exit "el motor no salio en 120 s"
fi
grep -aq '^\[persistence\] escritor detenido: lost=0 ' <(tail -n +"$((mark + 1))" "$ENGINE_LOG") \
  && ok "writer_lost_0 ($(last_match "$ENGINE_LOG" "$mark" 'escritor detenido' | sed 's/^\[persistence\] //'))" \
  || fail writer_lost_0 "sin 'escritor detenido: lost=0': $(last_match "$ENGINE_LOG" "$mark" 'escritor detenido')"
grep -aq '^\[server\] world saved' <(tail -n +"$((mark + 1))" "$ENGINE_LOG") && grep -aq '^\[server\] exit code 0' <(tail -n +"$((mark + 1))" "$ENGINE_LOG") \
  && ok "world_saved_exit_0 ('world saved' y 'exit code 0')" || fail world_saved_exit_0 "$(tail -n 5 "$ENGINE_LOG" | tr '\n' ';')"
RF="$(row "$ACC_A")"
if [[ "$(field "$RF" 6)" =~ ^[0-9]+$ ]] && [ "$(field "$RF" 6)" -ge "$T_STOP" ] && [ "$(field "$RF" 3)" -gt "$VS" ]; then
  ok "row_saved_on_stop (saved_at posterior a la senal (hace $(field "$RF" 7)s), version $VS -> $(field "$RF" 3))"
else
  fail row_saved_on_stop "fila tras la parada '${RF:0:200}' (senal en $T_STOP, version previa $VS)"
fi
wait_for "${HOLD_OUT[$HOLD_FINAL]}" 0 '^EVENT disconnected' 20 && ok "hold_disconnected_on_stop ($HOLD_FINAL: $(grep -a '^EVENT disconnected' "${HOLD_OUT[$HOLD_FINAL]}" | tr -d '\r'))" \
  || fail hold_disconnected_on_stop "$HOLD_FINAL: $(tail -n 3 "${HOLD_OUT[$HOLD_FINAL]}" | tr '\n' ';')"
n="$(psql_q "select count(*) from audit_log where actor = :'a' and event_type = 'character_shutdown_save';" "a=$ACC_A")"
[ "$n" = "1" ] && ok "audit_shutdown_save (1 fila character_shutdown_save de A)" || fail audit_shutdown_save "recuento $n"

# =================================================================================================
# 5. ningun secreto ni ticket en los registros del motor ni en la salida de los probe
# =================================================================================================
count_in() { local hay="$1" needle="$2" rest; [ -z "$needle" ] && { echo 0; return; }; rest="${hay//"$needle"/}"; echo $(( (${#hay} - ${#rest}) / ${#needle} )); }
ALL="$(cat "$TMPD"/engine-*.log "$TMPD"/probe-*.out 2>/dev/null)"
leaks=""
n="$(count_in "$ALL" "$SEC_TICKET")"; [ "$n" -ne 0 ] && leaks="$leaks ticket_secret=$n"
n="$(count_in "$ALL" "$SEC_ENGPW")"; [ "$n" -ne 0 ] && leaks="$leaks engine_db_password=$n"
n="$(count_in "$ALL" "postgresql://")"; [ "$n" -ne 0 ] && leaks="$leaks dsn=$n"
i=0; for s in "${SECRETS[@]}"; do i=$((i + 1)); n="$(count_in "$ALL" "$s")"; [ "$n" -ne 0 ] && leaks="$leaks secreto#$i=$n"; done
n_ctl="$(count_in "$ALL" "$ACC_A")"
if [ "$n_ctl" -lt 1 ]; then fail no_secrets_in_logs "control positivo fallido: el id de cuenta de A no aparece en los registros (${#ALL} bytes)"
elif [ -n "$leaks" ]; then fail no_secrets_in_logs "secretos en los registros:$leaks"
else ok "no_secrets_in_logs (${#ALL} bytes de registros: TICKET_SECRET, contrasena del motor, DSN y ${#SECRETS[@]} tokens/tickets con 0 apariciones; control positivo: id de A $n_ctl)"; fi
ALL=""; SEC_TICKET=""; SEC_ENGPW=""

if [ "$FAULTS" = "1" ]; then
  echo "MEDIDAS: congelado -> ${MEAS_PAUSE}; parado -> bd=caida en el latido a los ${DET_STOP}s; admision con la BD parada -> unavailable en ${MEAS_ADMIT}; recuperacion -> guardado en cola escrito ${MEAS_RECOVER}; parada con la BD congelada -> ${MEAS_FROZEN_STOP:-?}; ${MEAS_FIRST_ADMIT:-}"
fi
exit 0
