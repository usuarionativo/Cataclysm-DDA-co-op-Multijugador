#!/usr/bin/env bash
# Recorrido de extremo a extremo del gateway (fase I2): make -C infra e2e
# (o: bash infra/e2e/e2e.sh desde cualquier directorio; el script se situa en infra/).
#
# Requisitos: la pila arriba y migrada (make up; make migrate), curl y docker en el PATH.
# No necesita jq, python ni node: las respuestas del gateway son JSON plano y pequeno y se
# leen con expresiones regulares de bash (SUPUESTO: campos sin comillas escapadas dentro de
# los valores y orden de campos fijo de Go; si eso cambia, este script dira FAIL).
#
# Imprime "OK <paso>" / "FAIL <paso>: <motivo>" y sale con 1 si falla CUALQUIER paso.
#
# SECRETOS. Usuario e2e_<hex> y contrasena aleatoria NUEVOS en cada ejecucion. La contrasena,
# los tokens y el ticket solo viven en variables del shell:
#   - a curl le llegan por stdin como archivo de configuracion (-K -), escritos con el builtin
#     printf: no aparecen en la linea de comandos de ningun proceso (ps) ni en archivos;
#   - las respuestas se capturan en variables (nunca en archivos temporales);
#   - el ticket llega a verify-ticket por stdin;
#   - las comprobaciones "contiene la contrasena/el token" se hacen con coincidencias de bash
#     (sin grep con el secreto como argumento).
#   Limites: el entorno del proceso bash y la memoria de curl/docker los contienen mientras
#   corren (cualquiera con permisos de depuracion sobre el usuario podria leerlos), y el cuerpo
#   de las peticiones viaja en claro por HTTP en 127.0.0.1 (no hay TLS en esta etapa).
#
# PRESUPUESTO DE PETICIONES (Task 7: todo el trafico del equipo llega al gateway con la MISMA
# IP, la de la pasarela de Docker, y comparte 60 peticiones/min; el login tiene 5 intentos/min
# por IP y usuario):
#   peticiones HTTP de una ejecucion sin reintentos = 18:
#     1 healthz, 2 register, 1 login malo, 1 login usuario inexistente, 1 login bueno,
#     2 worlds (con y sin token), 1 join, 1 join mundo desconocido, 1 join sin Content-Type,
#     3 refresh (rotar, reusar el viejo, el nuevo ya muerto), 1 login tras revocar todo,
#     2 logout (204 e idempotente 204), 1 refresh tras logout                        = 18
#   + como mucho 1 reintento por peticion tras un 429 (solo si llega un 429).
#   Intentos de login por clave (IP, usuario): usuario de la ejecucion = 3 (malo, bueno, tras
#   revocar todo) <= 5; usuario inexistente = 1 (otra clave) <= 5.
#   Antes de empezar se lee en Redis el contador global de la ventana actual (sin pasar por el
#   gateway); si no caben las peticiones planificadas se espera UNA vez a la ventana siguiente.
#   verify-ticket, psql, pg_dump y docker logs no pasan por el gateway (no cuentan).
#
# LIMPIEZA: al salir (trap EXIT, tambien si un paso falla a mitad) se borran SOLO las filas de
# esta ejecucion. La cuenta se elige UNICAMENTE por el nombre de usuario de la ejecucion
# (e2e_<hex>, validado con regex); el account_id que devuelve el gateway solo se usa para
# compararlo con el id de ese usuario en la base (si no coincide: FAIL y se borra por nombre).
# Se borran las sesiones y personajes de esa cuenta, las filas de audit_log cuyo actor es el
# usuario, el usuario inexistente de la ejecucion o el id de esa cuenta, y la cuenta. Las claves
# rl: de Redis se dejan (caducan solas).
#
# AUTOVERIFICACION: E2E_SELFCHECK=1 bash e2e/e2e.sh prueba la comprobacion "sin texto en claro
# en la base" con volcados falsos (sin tocar la pila).
set -u
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || { echo "FAIL setup: no se puede entrar en infra/"; exit 1; }

BASE="${E2E_BASE_URL:-http://127.0.0.1:8080}"
PLANNED=18
WORLD_SLUG="valle-muerto"

FAILS=0
count_in() { # count_in <texto> <aguja> -> numero de apariciones (bash puro)
  local hay="$1" needle="$2" rest
  [ -z "$needle" ] && { echo 0; return; }
  rest="${hay//"$needle"/}"
  echo $(( (${#hay} - ${#rest}) / ${#needle} ))
}
# check_dump <volcado> <rc de pg_dump>: comprobacion "sin texto en claro en la base". Cuenta en el
# volcado la contrasena Y cada token/ticket de SECRETS (todos deben dar 0), con los controles
# positivos (cabecera de pg_dump y el usuario de la ejecucion presente). Deja el veredicto en
# DUMP_OK (1/0) y el texto en DUMP_MSG (sin secretos: solo recuentos).
check_dump() {
  local dump="$1" rc="$2" n_pw n_user n s i=0 leaks=""
  DUMP_OK=0
  if [ "$rc" -ne 0 ] || [[ "$dump" != *"PostgreSQL database dump"* ]]; then
    DUMP_MSG="pg_dump fallo (rc=$rc): ${dump:0:200}"; return 1
  fi
  n_user="$(count_in "$dump" "$E2E_USER")"
  if [ "$n_user" -lt 1 ]; then
    DUMP_MSG="control positivo fallido: el usuario $E2E_USER no aparece en el volcado (${#dump} bytes): la busqueda no es fiable"; return 1
  fi
  n_pw="$(count_in "$dump" "$PW")"; [ "$n_pw" -ne 0 ] && leaks="$leaks contrasena=$n_pw"
  for s in "${SECRETS[@]}"; do
    i=$((i + 1))
    n="$(count_in "$dump" "$s")"; [ "$n" -ne 0 ] && leaks="$leaks secreto#$i=$n"
  done
  if [ -n "$leaks" ]; then
    DUMP_MSG="texto en claro en el volcado de la base:$leaks (secreto#1..: access/refresh/ticket por orden de aparicion)"; return 1
  fi
  DUMP_OK=1
  DUMP_MSG="pg_dump ${#dump} bytes: contrasena y ${#SECRETS[@]} tokens/ticket con 0 apariciones; control positivo: usuario $n_user"
}

# --- modo de autoverificacion: E2E_SELFCHECK=1 bash e2e/e2e.sh -------------------------------
# No toca la pila (ni docker ni curl): alimenta check_dump con volcados FALSOS y exige que un
# token, el ticket o la contrasena en el volcado hagan fallar el paso, y que un volcado limpio pase.
if [ -n "${E2E_SELFCHECK:-}" ]; then
  E2E_USER="e2e_00112233aabbccdd"; PW="Pw-fake-password-selfcheck-0000000-x"
  SECRETS=("fakeAccess.eyJ0ZXN0IjoxfQ.sig1" "fakeRefreshTokenAAAABBBBCCCC" "fakeTicketPayload.sig2")
  HDR="-- PostgreSQL database dump"$'\n'
  ROW=$'\n'"COPY public.accounts (id, username) FROM stdin;"$'\n'"1f0e	$E2E_USER"$'\n'
  sc() { # sc <nombre> <esperado ok|fail> <volcado> [rc]
    check_dump "$3" "${4:-0}"
    local got=fail; [ "$DUMP_OK" = "1" ] && got=ok
    if [ "$got" = "$2" ]; then echo "OK selfcheck_$1 ($got: $DUMP_MSG)"; else echo "FAIL selfcheck_$1 (esperado $2, obtenido $got: $DUMP_MSG)"; FAILS=$((FAILS + 1)); fi
  }
  sc clean_dump_passes        ok   "$HDR$ROW"
  sc access_token_in_dump     fail "$HDR$ROW"$'\n'"x	${SECRETS[0]}"
  sc refresh_token_in_dump    fail "$HDR$ROW"$'\n'"\\x00	${SECRETS[1]}	2026"
  sc ticket_in_dump           fail "$HDR${SECRETS[2]}$ROW"
  sc password_in_dump         fail "$HDR$ROW$PW"
  sc missing_user_control     fail "$HDR"$'\n'"COPY public.accounts (id, username) FROM stdin;"
  sc missing_dump_header      fail "$ROW"
  sc pg_dump_nonzero_rc       fail "$HDR$ROW" 1
  if [ "$FAILS" -ne 0 ]; then echo "E2E SELFCHECK FAIL: $FAILS"; exit 1; fi
  echo "E2E SELFCHECK OK"; exit 0
fi

if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi
CURL="$(command -v curl || true)"
[ -z "$CURL" ] && [ -x /mingw64/bin/curl ] && CURL=/mingw64/bin/curl
if [ -z "$CURL" ]; then echo "FAIL setup: no se encuentra curl"; exit 1; fi

REQS=0
ok()   { echo "OK $1"; }
fail() { echo "FAIL $1: $2"; FAILS=$((FAILS + 1)); }
abort() { echo "FAIL $1: $2"; FAILS=$((FAILS + 1)); echo "ABORTADO: el resto de pasos depende de este."; exit 1; }

randhex() { od -An -tx1 -N"$1" /dev/urandom | tr -d ' \n'; }
UUID_RE='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'

E2E_USER="e2e_$(randhex 8)"          # 20 caracteres, cumple ^[a-z0-9_]{3,32}$
UNKNOWN_USER="e2e_nx_$(randhex 8)"   # nunca se registra
PW="Pw-$(randhex 16)-x"              # 37 caracteres, 128 bits aleatorios; no se imprime nunca
if ! [[ "$E2E_USER" =~ ^e2e_[0-9a-f]{16}$ && "$UNKNOWN_USER" =~ ^e2e_nx_[0-9a-f]{16}$ && ${#PW} -eq 37 ]]; then
  echo "FAIL setup: no se pudieron generar valores aleatorios (od /dev/urandom)"; exit 1
fi
ACC_ID=""
ATTEMPTED_REGISTER=0
SECRETS=()                           # tokens y ticket vistos (para buscarlos en los registros)

# --- psql dentro del contenedor (SQL por stdin; valores como variables psql :'x') -----------
psql_q() { # psql_q "<sql>" [var=valor ...]  -> salida -tA
  local sql="$1"; shift
  local vars=() kv
  for kv in "$@"; do vars+=(-v "$kv"); done
  printf '%s\n' "$sql" | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$POSTGRES_DB" "$@"' _ "${vars[@]}" 2>&1 | tr -d '\r'
}

# --- peticion HTTP --------------------------------------------------------------------------
# req METODO RUTA [token|-] [cuerpo|-] [json|nojson]
# Deja ST (codigo), HDRS (cabeceras) y BODY (cuerpo). Cuenta la peticion en REQS. Ante un 429
# espera Retry-After (como mucho 61 s) y reintenta UNA vez.
cfg_escape() { local s="${1//\\/\\\\}"; printf '%s' "${s//\"/\\\"}"; }
req_once() {
  local method="$1" path="$2" tok="${3:--}" body="${4:--}" ctype="${5:-json}" out rc
  REQS=$((REQS + 1))
  out="$({
    printf 'url = "%s"\n' "$BASE$path"
    printf 'request = "%s"\n' "$method"
    printf 'max-time = 20\n'
    [ "$tok" != "-" ] && printf 'header = "Authorization: Bearer %s"\n' "$(cfg_escape "$tok")"
    if [ "$body" != "-" ]; then
      if [ "$ctype" = "json" ]; then
        printf 'header = "Content-Type: application/json"\n'
      else
        printf 'header = "Content-Type:"\n'   # quita el Content-Type por defecto de curl
      fi
      printf 'data-binary = "%s"\n' "$(cfg_escape "$body")"
    fi
  } | "$CURL" -sS -K - -D - -w '\n%{http_code}' 2>&1)"
  rc=$?
  ST="${out##*$'\n'}"
  out="${out%$'\n'*}"
  if [ $rc -ne 0 ] || [ "$ST" = "000" ]; then
    ST="000"; HDRS=""; BODY="$out"; return 0
  fi
  # cabeceras hasta la primera linea vacia (CRLF CRLF); el cuerpo, sin el "\n" final que
  # anade el codificador JSON de Go.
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
    echo "  (429 en $1 $2: espero Retry-After=${ra}s y reintento una vez)"
    sleep "$ra"
    req_once "$@"
  fi
}
jstr() { # jstr <json> <campo> -> valor de una cadena JSON plana
  if [[ "$1" =~ \"$2\":\"([^\"]*)\" ]]; then printf '%s' "${BASH_REMATCH[1]}"; fi
}
jnum() {
  if [[ "$1" =~ \"$2\":([0-9]+) ]]; then printf '%s' "${BASH_REMATCH[1]}"; fi
}
show() { printf '%s %s' "$ST" "${BODY:0:120}"; }   # solo para respuestas SIN secretos

# --- limpieza (trap) ------------------------------------------------------------------------
cleanup() {
  local rc=$? out
  trap - EXIT
  if [ "$ATTEMPTED_REGISTER" = "1" ]; then
    # La cuenta a borrar se elige SOLO por el nombre de usuario de esta ejecucion (validado con
    # regex). El account_id que devolvio el gateway no decide que se borra: solo se compara con
    # el id de ese usuario en la base; si no coincide, la ejecucion FALLA y se borra por nombre.
    if ! [[ "$E2E_USER" =~ ^e2e_[0-9a-f]{16}$ && "$UNKNOWN_USER" =~ ^e2e_nx_[0-9a-f]{16}$ ]]; then
      fail cleanup "nombres de usuario de la ejecucion invalidos: no se borra nada"
    else
      local db_acc
      db_acc="$(psql_q "select id from accounts where lower(username) = lower(:'u');" "u=$E2E_USER")"
      if [ -n "$db_acc" ] && ! [[ "$db_acc" =~ $UUID_RE ]]; then
        fail cleanup "no se pudo leer el id del usuario $E2E_USER en la base: ${db_acc:0:200}"; db_acc=""
      fi
      if [ -n "$ACC_ID" ] && ! { [[ "$ACC_ID" =~ $UUID_RE ]] && [ "$ACC_ID" = "$db_acc" ]; }; then
        fail cleanup_account_id "el account_id del gateway (${ACC_ID:0:60}) no coincide con el id del usuario $E2E_USER en la base (${db_acc:-ninguno}): se borra SOLO por nombre de usuario"
      fi
      out="$(psql_q "begin;
create temp table e2e_acc on commit drop as
  select id from accounts where lower(username) = lower(:'u');
delete from sessions   where account_id in (select id from e2e_acc);
delete from characters where account_id in (select id from e2e_acc);
delete from audit_log  where actor in (:'u', :'nx') or actor in (select id::text from e2e_acc);
delete from accounts   where id in (select id from e2e_acc);
commit;
select (select count(*) from accounts where lower(username) = lower(:'u'))
     + (select count(*) from sessions s where s.account_id::text = :'dbacc')
     + (select count(*) from characters c where c.account_id::text = :'dbacc')
     + (select count(*) from audit_log where actor in (:'u', :'nx', :'dbacc'));" \
        "u=$E2E_USER" "nx=$UNKNOWN_USER" "dbacc=${db_acc:-00000000-0000-0000-0000-000000000000}")"
      if [ "$out" = "0" ]; then
        ok "cleanup (filas de esta ejecucion borradas por nombre de usuario; quedan 0)"
      else
        fail cleanup "no se pudieron borrar las filas de esta ejecucion: ${out:0:300}"
      fi
    fi
    local totals
    totals="$(psql_q "select 'accounts=' || (select count(*) from accounts) || ' sessions=' || (select count(*) from sessions) || ' characters=' || (select count(*) from characters) || ' audit_log=' || (select count(*) from audit_log);")"
    echo "  (estado global de la base tras la limpieza: $totals)"
  fi
  if [ "$FAILS" -eq 0 ] && [ $rc -eq 0 ]; then
    echo "E2E OK: todos los pasos pasaron; peticiones al gateway: $REQS (planificadas $PLANNED, limite global 60/min)"
    exit 0
  fi
  [ "$FAILS" -eq 0 ] && echo "FAIL script: el script termino con codigo $rc antes de completar los pasos (error inesperado)"
  echo "E2E FAIL: $FAILS paso(s) fallaron; peticiones al gateway: $REQS (planificadas $PLANNED, limite global 60/min)"
  exit 1
}
trap cleanup EXIT
trap 'exit 130' INT TERM

echo "e2e: gateway $BASE, usuario $E2E_USER (contrasena aleatoria, no se muestra)"

# --- 0. presupuesto global (lectura directa en Redis, sin gastar peticiones) ----------------
budget_probe() { # imprime "<max usado en la ventana actual por IPs != 127.0.0.1> <segundos que quedan>"
  "${COMPOSE[@]}" exec -T redis sh -c '
    export REDISCLI_AUTH="$REDIS_PASSWORD"
    now=$(date +%s); w=$((now / 60)); max=0
    for k in $(redis-cli --scan --pattern "rl:ip:*:$w"); do
      case "$k" in rl:ip:127.0.0.1:*) continue ;; esac
      v=$(redis-cli get "$k"); [ -n "$v" ] && [ "$v" -gt "$max" ] && max=$v
    done
    echo "$max $((60 - now % 60))"' 2>/dev/null | tr -d '\r'
}
probe="$(budget_probe)"
if [[ "$probe" =~ ^([0-9]+)\ ([0-9]+)$ ]]; then
  used="${BASH_REMATCH[1]}"; left="${BASH_REMATCH[2]}"
  if [ $((used + PLANNED)) -gt 60 ]; then
    echo "  presupuesto global casi agotado ($used/60 usadas en esta ventana): espero ${left}s a la siguiente"
    sleep $((left + 1))
    probe="$(budget_probe)"
    used="${probe%% *}"
    if ! [[ "$used" =~ ^[0-9]+$ ]] || [ $((used + PLANNED)) -gt 60 ]; then
      abort budget "sigue sin haber presupuesto (${used:-?}/60 usadas): otro proceso esta gastando el limite global; reintentar en un minuto"
    fi
  fi
  ok "budget (usadas $used/60 en la ventana actual; esta ejecucion planifica $PLANNED)"
else
  echo "  (aviso: no se pudo leer el contador global en Redis; se sigue y el paso health dira si Redis responde)"
fi

# --- 1. gateway accesible y sano ------------------------------------------------------------
req GET /healthz
case "$ST" in
  200) if [ "$BODY" = '{"status":"ok"}' ]; then ok "health (200 {\"status\":\"ok\"})"; else abort health "200 con cuerpo inesperado: ${BODY:0:120}"; fi ;;
  000) abort health "el gateway no responde en $BASE (curl: ${BODY:0:160}). Docker en marcha? make -C infra up" ;;
  503) abort health "/healthz 503 $BODY: PostgreSQL o Redis no responden (Redis caido => el limitador da 503 en todas las rutas). Revisar: make -C infra ps; make -C infra up" ;;
  429) abort health "/healthz 429 incluso tras esperar Retry-After: presupuesto global agotado por otro trafico" ;;
  *)   abort health "/healthz respondio $(show)" ;;
esac

# --- 2. registro ----------------------------------------------------------------------------
ATTEMPTED_REGISTER=1
req POST /v1/register - "{\"username\":\"$E2E_USER\",\"password\":\"$PW\"}" json
ACC_ID="$(jstr "$BODY" account_id)"
if [ "$ST" = "201" ] && [[ "$ACC_ID" =~ $UUID_RE ]] && [ "$BODY" = "{\"account_id\":\"$ACC_ID\"}" ]; then
  ok "register (201, account_id=$ACC_ID)"
  REG_DB_ID="$(psql_q "select id from accounts where lower(username) = lower(:'u');" "u=$E2E_USER")"
  if [ "$REG_DB_ID" = "$ACC_ID" ]; then ok "register_id_matches_db (el id del usuario $E2E_USER en la base es el devuelto)"
  else abort register_id_matches_db "el account_id devuelto no es el id de $E2E_USER en la base (${REG_DB_ID:0:80})"; fi
else
  abort register "esperado 201 {\"account_id\":<uuid>}, obtenido $(show)"
fi

# --- 3. registro duplicado ------------------------------------------------------------------
req POST /v1/register - "{\"username\":\"$E2E_USER\",\"password\":\"$PW\"}" json
if [ "$ST" = "409" ] && [ "$BODY" = '{"error":"username_taken"}' ]; then ok "register_duplicate (409 username_taken)"
else fail register_duplicate "esperado 409 {\"error\":\"username_taken\"}, obtenido $(show)"; fi

# --- 4. login con contrasena mala y con usuario inexistente: cuerpos identicos ---------------
req POST /v1/login - "{\"username\":\"$E2E_USER\",\"password\":\"${PW}-wrong\"}" json
WRONG_ST="$ST"; WRONG_BODY="$BODY"
if [ "$ST" = "401" ] && [ "$BODY" = '{"error":"invalid_credentials"}' ]; then ok "login_wrong_password (401 invalid_credentials)"
else fail login_wrong_password "esperado 401 {\"error\":\"invalid_credentials\"}, obtenido $(show)"; fi
req POST /v1/login - "{\"username\":\"$UNKNOWN_USER\",\"password\":\"$PW\"}" json
if [ "$ST" = "$WRONG_ST" ] && [ "$ST" = "401" ] && [ "$BODY" == "$WRONG_BODY" ]; then
  ok "login_unknown_user (401, cuerpo identico byte a byte al de contrasena mala: ${#BODY} bytes)"
else
  fail login_unknown_user "esperado 401 con el mismo cuerpo que la contrasena mala ($WRONG_ST ${WRONG_BODY:0:80}), obtenido $(show)"
fi

# --- 5. login correcto ----------------------------------------------------------------------
req POST /v1/login - "{\"username\":\"$E2E_USER\",\"password\":\"$PW\"}" json
AT1="$(jstr "$BODY" access_token)"; RT1="$(jstr "$BODY" refresh_token)"
if [ "$ST" = "200" ] && [ -n "$AT1" ] && [ -n "$RT1" ] && [ "$(jnum "$BODY" expires_in)" = "900" ] \
   && [ "$BODY" = "{\"access_token\":\"$AT1\",\"refresh_token\":\"$RT1\",\"expires_in\":900}" ]; then
  SECRETS+=("$AT1" "$RT1")
  ok "login (200, access y refresh presentes, expires_in=900)"
else
  abort login "esperado 200 con access_token, refresh_token y expires_in 900; obtenido codigo $ST"
fi

# --- 6. lista de mundos -----------------------------------------------------------------------
DB_ADDR="$(psql_q "select engine_address from worlds where slug = :'s' and status = 'active';" "s=$WORLD_SLUG")"
WORLD_ID="$(psql_q "select id from worlds where slug = :'s';" "s=$WORLD_SLUG")"
if ! [[ "$WORLD_ID" =~ $UUID_RE ]] || [ -z "$DB_ADDR" ]; then
  abort world_lookup "no se encontro el mundo activo '$WORLD_SLUG' en la base (make migrate): ${WORLD_ID:0:120}"
fi
req GET /v1/worlds "$AT1"
obj_re="\\{\"slug\":\"$WORLD_SLUG\",\"name\":\"[^\"]+\",\"pvp\":(true|false),\"max_players\":[0-9]+,\"engine_address\":\"([^\"]+)\"\\}"
if [ "$ST" = "200" ] && [ "${BODY:0:1}" = "[" ] && [[ "$BODY" =~ $obj_re ]] && [ "${BASH_REMATCH[2]}" = "$DB_ADDR" ]; then
  ok "worlds (200, contiene $WORLD_SLUG con slug/name/pvp/max_players/engine_address=$DB_ADDR)"
else
  fail worlds "esperado 200 [..{\"slug\":\"$WORLD_SLUG\",...,\"engine_address\":\"$DB_ADDR\"}..], obtenido $(show)"
fi
req GET /v1/worlds
if [ "$ST" = "401" ] && [ "$BODY" = '{"error":"unauthorized"}' ]; then ok "worlds_without_token (401 unauthorized)"
else fail worlds_without_token "esperado 401 {\"error\":\"unauthorized\"}, obtenido $(show)"; fi

# --- 7. ticket de entrada y verificacion con la CLI ------------------------------------------
verify() { # verify <uuid-mundo> ; el ticket por stdin (variable VT_IN)
  printf '%s\n' "$VT_IN" | "${COMPOSE[@]}" run --rm -T --no-deps gateway verify-ticket --world "$1" 2>/dev/null | tr -d '\r'
}
T_START="$(date +%s)"
req POST /v1/join "$AT1" "{\"world_slug\":\"$WORLD_SLUG\"}" json
T_END="$(date +%s)"   # tras la respuesta (y tras un posible reintento por 429)
TICKET="$(jstr "$BODY" ticket)"; T_EXP="$(jnum "$BODY" expires_at)"; T_ADDR="$(jstr "$BODY" engine_address)"
# exp = reloj del gateway + 60, y ese reloj esta entre T_START y T_END; 5 s de margen por si el
# reloj de la VM de Docker y el del equipo difieren un poco.
if [ "$ST" = "200" ] && [ -n "$TICKET" ] && [ -n "$T_EXP" ] && [ "$T_ADDR" = "$DB_ADDR" ] \
   && [ "$BODY" = "{\"ticket\":\"$TICKET\",\"expires_at\":$T_EXP,\"engine_address\":\"$T_ADDR\"}" ] \
   && [ "$T_EXP" -ge $((T_START + 55)) ] && [ "$T_EXP" -le $((T_END + 65)) ]; then
  SECRETS+=("$TICKET")
  ok "join (200, ticket de ${#TICKET} bytes, expires_at=ahora+$((T_EXP - T_END))s, engine_address=$T_ADDR)"
else
  abort join "esperado 200 {ticket, expires_at entre $((T_START + 55)) y $((T_END + 65)), engine_address=$DB_ADDR}; obtenido codigo $ST, expires_at=${T_EXP:-?}, engine_address=${T_ADDR:-?}"
fi
VT_IN="$TICKET"; out="$(verify "$WORLD_ID")"
if [ "$out" = "OK acc=$ACC_ID wld=$WORLD_ID chr=null exp=$T_EXP" ]; then ok "verify_ticket ($out)"
else fail verify_ticket "esperado 'OK acc=$ACC_ID wld=$WORLD_ID chr=null exp=$T_EXP', obtenido '${out:0:200}'"; fi
OTHER_WORLD="$(randhex 4)-$(randhex 2)-$(randhex 2)-$(randhex 2)-$(randhex 6)"
out="$(verify "$OTHER_WORLD")"
if [ "$out" = "FAIL wrong_world" ]; then ok "verify_ticket_other_world (FAIL wrong_world)"
else fail verify_ticket_other_world "esperado 'FAIL wrong_world', obtenido '${out:0:200}'"; fi
# Manipular UN caracter del payload (antes del '.'), sin tocar la firma.
p64="${TICKET%%.*}"; sig="${TICKET#*.}"
c="${p64:10:1}"; if [ "$c" = "A" ]; then r="B"; else r="A"; fi
VT_IN="${p64:0:10}$r${p64:11}.$sig"; out="$(verify "$WORLD_ID")"
if [ "$out" = "FAIL bad_signature" ]; then ok "verify_ticket_tampered (FAIL bad_signature)"
else fail verify_ticket_tampered "esperado 'FAIL bad_signature', obtenido '${out:0:200}'"; fi
VT_IN=""

# --- 8. join: mundo desconocido y sin Content-Type --------------------------------------------
req POST /v1/join "$AT1" "{\"world_slug\":\"no-existe-$(randhex 4)\"}" json
if [ "$ST" = "404" ] && [ "$BODY" = '{"error":"unknown_world"}' ]; then ok "join_unknown_world (404 unknown_world)"
else fail join_unknown_world "esperado 404 {\"error\":\"unknown_world\"}, obtenido $(show)"; fi
req POST /v1/join "$AT1" "{\"world_slug\":\"$WORLD_SLUG\"}" nojson
if [ "$ST" = "415" ] && [ "$BODY" = '{"error":"unsupported_media_type"}' ]; then ok "join_without_content_type (415 unsupported_media_type, con Bearer valido)"
else fail join_without_content_type "esperado 415 {\"error\":\"unsupported_media_type\"}, obtenido $(show)"; fi

# --- 9. refresh: rotacion y deteccion de reuso -----------------------------------------------
req POST /v1/refresh - "{\"refresh_token\":\"$RT1\"}" json
AT2="$(jstr "$BODY" access_token)"; RT2="$(jstr "$BODY" refresh_token)"
if [ "$ST" = "200" ] && [ -n "$AT2" ] && [ -n "$RT2" ] && [ "$RT2" != "$RT1" ] && [ "$(jnum "$BODY" expires_in)" = "900" ]; then
  SECRETS+=("$AT2" "$RT2")
  ok "refresh (200, refresh nuevo distinto del anterior)"
else
  fail refresh "esperado 200 con tokens nuevos; obtenido codigo $ST"
fi
req POST /v1/refresh - "{\"refresh_token\":\"$RT1\"}" json
if [ "$ST" = "401" ] && [ "$BODY" = '{"error":"invalid_token"}' ]; then ok "refresh_reuse_old (401 invalid_token)"
else fail refresh_reuse_old "esperado 401 {\"error\":\"invalid_token\"}, obtenido codigo $ST"; fi
if [ -n "$RT2" ]; then
  req POST /v1/refresh - "{\"refresh_token\":\"$RT2\"}" json
  if [ "$ST" = "401" ] && [ "$BODY" = '{"error":"invalid_token"}' ]; then ok "refresh_new_revoked_by_reuse (401: el reuso revoco tambien la sesion nueva)"
  else fail refresh_new_revoked_by_reuse "esperado 401 {\"error\":\"invalid_token\"}, obtenido codigo $ST"; fi
else
  fail refresh_new_revoked_by_reuse "no hay refresh nuevo que probar (fallo el paso refresh)"
fi

# --- 10. login de nuevo (3.er intento de este usuario) y logout ------------------------------
req POST /v1/login - "{\"username\":\"$E2E_USER\",\"password\":\"$PW\"}" json
AT3="$(jstr "$BODY" access_token)"; RT3="$(jstr "$BODY" refresh_token)"
if [ "$ST" = "200" ] && [ -n "$AT3" ] && [ -n "$RT3" ]; then
  SECRETS+=("$AT3" "$RT3")
  ok "login_after_revoke_all (200)"
  req POST /v1/logout "$AT3" "{\"refresh_token\":\"$RT3\"}" json
  if [ "$ST" = "204" ] && [ -z "$BODY" ]; then ok "logout (204 sin cuerpo)"
  else fail logout "esperado 204 sin cuerpo, obtenido $(show)"; fi
  req POST /v1/logout "$AT3" "{\"refresh_token\":\"$RT3\"}" json
  if [ "$ST" = "204" ] && [ -z "$BODY" ]; then ok "logout_idempotent (204)"
  else fail logout_idempotent "esperado 204 sin cuerpo, obtenido $(show)"; fi
  req POST /v1/refresh - "{\"refresh_token\":\"$RT3\"}" json
  if [ "$ST" = "401" ] && [ "$BODY" = '{"error":"invalid_token"}' ]; then ok "refresh_after_logout (401 invalid_token)"
  else fail refresh_after_logout "esperado 401 {\"error\":\"invalid_token\"}, obtenido codigo $ST"; fi
else
  fail login_after_revoke_all "esperado 200 con tokens, obtenido codigo $ST"
fi

# --- 11. sin texto en claro en la base ni en los registros -----------------------------------
# (count_in y check_dump estan definidos arriba; E2E_SELFCHECK=1 los prueba sin la pila)
DUMP="$("${COMPOSE[@]}" exec -T postgres sh -c 'pg_dump -U "$POSTGRES_USER" "$POSTGRES_DB"' 2>&1)"
dump_rc=$?
if check_dump "$DUMP" "$dump_rc"; then ok "no_plaintext_db ($DUMP_MSG)"; else fail no_plaintext_db "$DUMP_MSG"; fi
DUMP=""
LOGS="$("${COMPOSE[@]}" logs --no-color gateway 2>&1)"
n_acc="$(count_in "$LOGS" "$ACC_ID")"
if [ "$n_acc" -lt 1 ]; then sleep 2; LOGS="$("${COMPOSE[@]}" logs --no-color gateway 2>&1)"; n_acc="$(count_in "$LOGS" "$ACC_ID")"; fi
leaks=""
n="$(count_in "$LOGS" "$PW")"; [ "$n" -ne 0 ] && leaks="$leaks contrasena=$n"
i=0
for s in "${SECRETS[@]}"; do
  i=$((i + 1))
  n="$(count_in "$LOGS" "$s")"; [ "$n" -ne 0 ] && leaks="$leaks secreto#$i=$n"
done
if [ "$n_acc" -lt 1 ]; then
  fail no_plaintext_logs "control positivo fallido: el account_id de esta ejecucion (que el aviso de reuso de refresh registra) no aparece en los registros (${#LOGS} bytes)"
elif [ -n "$leaks" ]; then
  fail no_plaintext_logs "secretos en los registros del gateway:$leaks (secreto#1..: access/refresh/ticket por orden de aparicion)"
else
  ok "no_plaintext_logs (registros ${#LOGS} bytes: contrasena y ${#SECRETS[@]} tokens/ticket con 0 apariciones; control positivo: account_id $n_acc)"
fi
LOGS=""

# --- 12. limpieza: la hace el trap EXIT (cleanup) --------------------------------------------
exit 0
