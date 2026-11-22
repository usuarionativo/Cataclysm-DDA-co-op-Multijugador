#!/usr/bin/env bash
# Guarda de "make migrate-down" (I3). NO modifica nada: solo decide.
#   Uso: bash db/guard_migrate_down.sh [base] [force_with_backup] [dir_volcados]
#     base               base a revertir; vacio = la de infra/.env (POSTGRES_DB del contenedor)
#     force_with_backup  "yes" exacto para forzar con personajes (el Makefile solo lo pasa si
#                        FORCE_WITH_BACKUP=yes vino en la LINEA DE COMANDOS de make)
#     dir_volcados       por defecto infra/backups (solo las pruebas lo cambian)
#   Salida 0 = se puede seguir; distinta de 0 = negado (mensaje en espanol, nada tocado).
#
# Regla: si la tabla characters tiene filas, se niega SIEMPRE (CONFIRM=yes no basta), sea cual
# sea la migracion que se revertiria: el down de 000001 hace DROP TABLE characters (un
# "on delete restrict" no frena un DROP) y el de 000003 borra la columna saved_at. Solo se
# permite con force_with_backup=yes Y un volcado infra/backups/cdda-*.dump no vacio con menos
# de 1 hora (el formato de "make backup"). Falla cerrada: si no puede consultar la base, niega.
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
db="$1"
force="$2"
bdir="${3:-backups}"
MAX_AGE=3600   # segundos

deny() {
  echo "ERROR: make migrate-down negado: $1" >&2
  echo "No se ha tocado nada." >&2
  exit 1
}

if [ -n "$db" ] && ! [[ "$db" =~ ^[a-z][a-z0-9_]{0,62}$ ]]; then
  deny "nombre de base no valido (use solo a-z, 0-9 y '_', empezando por letra)."
fi
if docker compose version >/dev/null 2>&1; then COMPOSE=(docker compose); else COMPOSE=(docker-compose); fi
q() {  # consulta escalar en la base elegida; vacio si falla
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "${1:-$POSTGRES_DB}" -c "$2"' _ "$db" "$1" 2>/dev/null | tr -d '\r\n'
}
name="${db:-la base de infra/.env}"

has_table="$(q "select (to_regclass('public.characters') is not null)::text")"
case "$has_table" in
  false) echo "guarda migrate-down: $name no tiene tabla characters: nada que proteger, se sigue."; exit 0;;
  true) ;;
  *) deny "no se pudo consultar $name (pila parada o base inexistente?)." ;;
esac
n="$(q "select count(*) from characters")"
[[ "$n" =~ ^[0-9]+$ ]] || deny "no se pudo contar los personajes de $name."
if [ "$n" -eq 0 ]; then
  echo "guarda migrate-down: $name sin personajes: se sigue."
  exit 0
fi

if [ "$force" != "yes" ]; then
  deny "$name tiene $n personaje(s) (tabla characters). Revertir migraciones los pondria en riesgo: el down de 000001 hace DROP TABLE characters y el de 000003 borra characters.saved_at. CONFIRM=yes no basta. Para forzarlo: haga antes un volcado (infra/backups/cdda-*.dump, de menos de 1 hora) y repita con FORCE_WITH_BACKUP=yes en la linea de comandos de make."
fi

now="$(date +%s)"
fresh=""
for f in "$bdir"/cdda-*.dump; do
  [ -f "$f" ] && [ -s "$f" ] || continue
  m="$(date -r "$f" +%s 2>/dev/null)" || continue
  age=$((now - m))
  # un archivo con fecha futura (reloj o touch) no cuenta: dejaria la guarda abierta para siempre
  if [ "$age" -ge -60 ] && [ "$age" -lt "$MAX_AGE" ]; then fresh="$f"; fresh_age="$age"; break; fi
done
if [ -z "$fresh" ]; then
  deny "$name tiene $n personaje(s) y FORCE_WITH_BACKUP=yes exige un volcado reciente: no hay ningun archivo $bdir/cdda-*.dump no vacio de menos de 1 hora."
fi
echo "AVISO: $name tiene $n personaje(s); se sigue por FORCE_WITH_BACKUP=yes con el volcado $fresh (hace ${fresh_age} s)."
exit 0
