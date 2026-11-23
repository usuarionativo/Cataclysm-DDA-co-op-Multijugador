#!/usr/bin/env bash
# Uso: bash db/seed.sh host:puerto [base]   (o ENGINE_ADDRESS=host:puerto bash db/seed.sh;
#      o: make seed ENGINE_ADDRESS=host:puerto [SEED_DB=base])
# Actualiza worlds.engine_address del mundo 'valle-muerto' en la base indicada (vacia = la de
# desarrollo, POSTGRES_DB de infra/.env; schema_test.sh pasa la de pruebas). La direccion y el
# nombre de base se validan ANTES de tocar nada (host [A-Za-z0-9._-]+ no vacio, puerto 1-65535;
# base ^[a-z][a-z0-9_]{0,62}$) y la direccion se pasa a psql como VARIABLE (-v addr=...)
# interpolada con :'addr' (literal escapado por psql): nunca se concatena en SQL.
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || exit 1
addr="${1-$ENGINE_ADDRESS}"   # el Makefile lo pasa como argumento (el make de MSYS2 no exporta la variable al entorno)
db="${2-}"
re='^[A-Za-z0-9._-]+:[0-9]{1,5}$'
if ! [[ "$addr" =~ $re ]]; then
  echo "ERROR: ENGINE_ADDRESS invalida: use host:puerto (host con letras, digitos, '.', '_' o '-'; puerto numerico). No se ha tocado nada." >&2
  exit 2
fi
port="${addr##*:}"
if [ $((10#$port)) -lt 1 ] || [ $((10#$port)) -gt 65535 ]; then
  echo "ERROR: puerto fuera de rango (1-65535) en ENGINE_ADDRESS. No se ha tocado nada." >&2
  exit 2
fi
if [ -n "$db" ] && ! [[ "$db" =~ ^[a-z][a-z0-9_]{0,62}$ ]]; then
  echo "ERROR: SEED_DB no valida (a-z, 0-9 y '_', empezando por letra, hasta 63). No se ha tocado nada." >&2
  exit 2
fi
if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi
out="$(printf '%s\n' "with u as (update worlds set engine_address = :'addr' where slug = 'valle-muerto' returning 1) select count(*) from u;" \
  | "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "${2:-$POSTGRES_DB}" -v addr="$1"' _ "$addr" "$db" 2>&1 | tr -d '\r')"
if [ "$out" != "1" ]; then
  echo "ERROR: no se actualizo el mundo 'valle-muerto' (existe? ejecute make migrate): $out" >&2
  exit 1
fi
echo "OK: engine_address de 'valle-muerto' = $addr${db:+ (base $db)}"
