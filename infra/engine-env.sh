#!/usr/bin/env bash
# Entorno del motor (I3, Task 5): ejecuta UN comando hijo con DATABASE_URL (rol cdda_engine) y
# TICKET_SECRET tomados de infra/.env. NUNCA imprime la cadena, la contrasena ni el secreto: solo
# existen en el entorno del proceso hijo (nunca en su linea de comandos).
#
#   bash infra/engine-env.sh --db cdda_test -- build-client/src/cataclysm-server.exe --db-selftest
#   bash infra/engine-env.sh --db cdda      -- build-client/src/cataclysm-server.exe --world ...
#
#   --db NOMBRE   base de datos (obligatorio; ^[a-z][a-z0-9_]{0,62}$): cdda_test para las pruebas
#   --port N      puerto de PostgreSQL en el anfitrion (por defecto PG_PORT de infra/.env, o 5433);
#                 sirve para probar el fallo rapido con un puerto cerrado (--port 1)
#
# DATABASE_URL = postgresql://cdda_engine:<ENGINE_DB_PASSWORD>@127.0.0.1:<puerto>/<base>?sslmode=disable
# (TCP al puerto que publica docker-compose solo en el bucle local; scram-sha-256). La contrasena
# la genera "make roles" (32 caracteres [A-Za-z0-9]: valida tal cual en una URL).
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ENV_FILE="$HERE/.env"
DB_RE='^[a-z][a-z0-9_]{0,62}$'
PW_RE='^[A-Za-z0-9]{16,}$'

die() { echo "ERROR: engine-env: $1" >&2; exit 2; }
usage() { die "uso: bash infra/engine-env.sh --db NOMBRE [--port N] -- comando [argumentos...]"; }

env_get() {  # <VAR>: valor (ultima aparicion) en infra/.env, sin \r; vacio si no esta
  local line v=""
  while IFS= read -r line || [ -n "$line" ]; do
    line="${line%$'\r'}"
    case "$line" in "$1="*) v="${line#*=}" ;; esac
  done < "$ENV_FILE"
  printf '%s' "$v"
}

db=""
port=""
while [ $# -gt 0 ]; do
  case "$1" in
    --db) [ $# -ge 2 ] || usage; db="$2"; shift 2 ;;
    --port) [ $# -ge 2 ] || usage; port="$2"; shift 2 ;;
    --) shift; break ;;
    *) usage ;;
  esac
done
[ $# -gt 0 ] || usage
[ -n "$db" ] || usage
[[ "$db" =~ $DB_RE ]] || die "nombre de base invalido (se espera ^[a-z][a-z0-9_]{0,62}\$)"
[ -f "$ENV_FILE" ] || die "no existe infra/.env (copia infra/.env.example y ejecuta make up)"

pw="$(env_get ENGINE_DB_PASSWORD)"
[[ "$pw" =~ $PW_RE ]] || die "ENGINE_DB_PASSWORD falta en infra/.env o no es alfanumerica (make roles la genera)"
[ -n "$port" ] || port="$(env_get PG_PORT)"
[ -n "$port" ] || port=5433
[[ "$port" =~ ^[0-9]{1,5}$ ]] && [ "$port" -ge 1 ] && [ "$port" -le 65535 ] || die "puerto invalido"

DATABASE_URL="postgresql://cdda_engine:${pw}@127.0.0.1:${port}/${db}?sslmode=disable"
export DATABASE_URL
ticket="$(env_get TICKET_SECRET)"
if [ -n "$ticket" ]; then
  TICKET_SECRET="$ticket"
  export TICKET_SECRET
fi
unset pw ticket

# El servidor DB=ON enlaza libpq como DLL (libpq.dll, libcrypto-3-x64.dll...): en MSYS2/Git Bash
# se antepone /c/msys64/ucrt64/bin al PATH del hijo si no esta ya, para que Windows las encuentre.
# Los scripts de prueba de las Tasks 7-11 deben lanzar el servidor a traves de este script (o
# anteponer ese directorio al PATH).
UCRT_BIN=/c/msys64/ucrt64/bin
if [ -d "$UCRT_BIN" ]; then
  case ":$PATH:" in
    *":$UCRT_BIN:"*|*":/ucrt64/bin:"*) ;;
    *) PATH="$UCRT_BIN:$PATH"; export PATH ;;
  esac
fi
exec "$@"
