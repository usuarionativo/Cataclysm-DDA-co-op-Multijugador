#!/usr/bin/env bash
# Roles con permisos minimos (I3, Task 2): "make roles". Lo usan tambien make up / migrate /
# migrate-test. NUNCA imprime las contrasenas.
#   bash db/roles.sh                     contrasenas en infra/.env (si faltan) + roles.sql en la base
#                                        de desarrollo (POSTGRES_DB) y en cdda_test (si existen)
#   bash db/roles.sh --env-only          solo garantiza GATEWAY_DB_PASSWORD y ENGINE_DB_PASSWORD en
#                                        infra/.env (compose las necesita para arrancar)
#   bash db/roles.sh --after-migrate DB  tras "make migrate": aplica roles.sql en DB si es la base de
#                                        desarrollo (DB vacio) o cdda_test; cualquier otra base (las
#                                        de usar y tirar de schema_test.sh) se deja sin roles
#
# Contrasenas: 32 caracteres [A-Za-z0-9] (sirven tal cual en una URL de PostgreSQL), generadas con
# /dev/urandom si la variable falta, esta vacia o vale CAMBIAME. Llegan a psql como variables por
# STDIN (\set), nunca en la linea de comandos (ni de docker ni de psql) ni en roles.sql. Si la
# contrasena de infra/.env ya funciona (se prueba un login por TCP con scram), el verificador del
# rol no se toca: una segunda ejecucion no cambia nada del catalogo.
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || exit 1   # infra/
TEST_DB="cdda_test"
DB_RE='^[a-z][a-z0-9_]{0,62}$'
PW_RE='^[A-Za-z0-9]{32,}$'

die() { echo "ERROR: make roles: $1" >&2; exit 1; }

env_get() {  # <VAR>: valor (ultima aparicion) en infra/.env, sin \r; vacio si no esta
  local line v=""
  while IFS= read -r line || [ -n "$line" ]; do
    line="${line%$'\r'}"
    case "$line" in "$1="*) v="${line#*=}" ;; esac
  done < .env
  printf '%s' "$v"
}
gen_pw() {
  local p=""
  while [ "${#p}" -lt 32 ]; do p="$p$(LC_ALL=C tr -dc 'A-Za-z0-9' < /dev/urandom 2>/dev/null | head -c 32)"; done
  printf '%s' "${p:0:32}"
}
# ensure_pw <VAR>: deja en infra/.env una contrasena valida para VAR (sin imprimirla)
ensure_pw() {
  local var="$1" cur new tmp line found=0
  cur="$(env_get "$var")"
  if [[ "$cur" =~ $PW_RE ]]; then return 0; fi
  if [ -n "$cur" ] && [ "$cur" != "CAMBIAME" ]; then
    die "$var en infra/.env no es valida (debe ser alfanumerica, de 32 caracteres o mas). Corrijala o borre la linea para que se genere una nueva. No se ha tocado nada."
  fi
  new="$(gen_pw)"
  [[ "$new" =~ $PW_RE ]] || die "no se pudo generar una contrasena aleatoria (/dev/urandom)."
  # Reescritura atomica: temporal en infra/ (git-ignorado: .env.tmp-*) con permisos 600 y mv.
  tmp="$(umask 077; mktemp .env.tmp-XXXXXX)" || die "no se pudo crear el temporal para infra/.env"
  trap 'rm -f "$tmp"' EXIT
  {
    while IFS= read -r line || [ -n "$line" ]; do
      case "${line%$'\r'}" in
        "$var="*) printf '%s=%s\n' "$var" "$new"; found=1 ;;
        *) printf '%s\n' "$line" ;;
      esac
    done < .env
    [ "$found" = 1 ] || printf '%s=%s\n' "$var" "$new"
  } > "$tmp" || die "no se pudo escribir el temporal de infra/.env"
  mv -f "$tmp" .env || die "no se pudo reemplazar infra/.env"
  trap - EXIT
  [ "$(env_get "$var")" = "$new" ] || die "$var no quedo escrita en infra/.env"
  echo "INFO: $var generada en infra/.env (aleatoria, 32 caracteres; no se muestra)"
}

[ -f .env ] || die "no existe infra/.env (copie .env.example y cambie los CAMBIAME)."
ensure_pw GATEWAY_DB_PASSWORD
ensure_pw ENGINE_DB_PASSWORD
[ "$1" = "--env-only" ] && exit 0

DEV_DB="$(env_get POSTGRES_DB)"
[[ "$DEV_DB" =~ $DB_RE ]] || die "POSTGRES_DB de infra/.env no es un nombre de base valido."
explicit=0
case "$1" in
  "") dbs=("$DEV_DB" "$TEST_DB") ;;
  --after-migrate)
    target="${2:-$DEV_DB}"
    if [ "$target" != "$DEV_DB" ] && [ "$target" != "$TEST_DB" ]; then
      echo "INFO: make roles no se aplica a $target (solo a $DEV_DB y $TEST_DB)."
      exit 0
    fi
    dbs=("$target"); explicit=1 ;;
  *) die "uso: roles.sh [--env-only | --after-migrate [base]]" ;;
esac

if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi
GW_PW="$(env_get GATEWAY_DB_PASSWORD)"
EN_PW="$(env_get ENGINE_DB_PASSWORD)"

db_exists() {  # <base> -> "1" si existe
  # SQL por stdin: psql no interpola variables (:'d') en -c
  printf '%s\n' "select count(*) from pg_database where datname = :'d';" \
    | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -tA -v ON_ERROR_STOP=1 -U "$POSTGRES_USER" -d postgres -v d="$1"' _ "$1" 2>/dev/null | tr -d '\r\n'
}
# need_password <rol> <contrasena> <base>: "false" si un login por TCP (scram) con esa contrasena
# autentica (aunque la base aun no le de CONNECT), "true" en otro caso
need_password() {
  local out
  out="$(printf '%s\n' "$2" | "${COMPOSE[@]}" exec -T postgres sh -c 'IFS= read -r PGPASSWORD; export PGPASSWORD; PGCONNECT_TIMEOUT=5 psql -X -q -tA -h postgres -U "$1" -d "$2" -c "select 1"' _ "$1" "$3" 2>&1 | tr -d '\r')"
  case "$out" in
    1|*"permission denied for database"*) echo false ;;
    *) echo true ;;
  esac
}

applied=()
pw_set=""
first=1
for db in "${dbs[@]}"; do
  [[ "$db" =~ $DB_RE ]] || die "nombre de base no valido: $db"
  ex="$(db_exists "$db")"
  case "$ex" in
    1) ;;
    0) if [ "$explicit" = 1 ] || [ "$db" = "$DEV_DB" ]; then die "la base $db no existe."; fi
       echo "INFO: la base $db no existe todavia (make migrate-test la crea): se omite."; continue ;;
    *) die "no se pudo consultar PostgreSQL (pila parada? make up)." ;;
  esac
  if [ "$first" = 1 ]; then
    set_gw="$(need_password cdda_gateway "$GW_PW" "$db")"
    set_en="$(need_password cdda_engine "$EN_PW" "$db")"
    first=0
  else
    set_gw=false; set_en=false   # ya fijadas en la primera base (los roles son del cluster)
  fi
  [ "$set_gw" = true ] && pw_set="$pw_set cdda_gateway"
  [ "$set_en" = true ] && pw_set="$pw_set cdda_engine"
  if ! {
      printf '\\set gateway_password %s\n\\set engine_password %s\n' "$GW_PW" "$EN_PW"
      printf '\\set set_gateway_password %s\n\\set set_engine_password %s\n' "$set_gw" "$set_en"
      cat db/roles.sql
    } | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -U "$POSTGRES_USER" -d "$1"' _ "$db"; then
    die "fallo roles.sql en la base $db (transaccion revertida: no ha cambiado nada en ella)."
  fi
  applied+=("$db")
done
[ "${#applied[@]}" -gt 0 ] || die "no se aplico a ninguna base."
echo "OK: roles cdda_gateway y cdda_engine aplicados en: ${applied[*]} (contrasenas actualizadas:${pw_set:- ninguna, ya coincidian con infra/.env})"
