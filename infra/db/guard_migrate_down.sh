#!/usr/bin/env bash
# Guarda de "make migrate-down" (I3). NO modifica nada: solo decide.
#   Uso: bash db/guard_migrate_down.sh [base] [force_with_backup] [dir_volcados]
#     base               base a revertir; vacio = la de infra/.env (POSTGRES_DB del contenedor)
#     force_with_backup  "yes" exacto para forzar con personajes (el Makefile solo lo pasa si
#                        FORCE_WITH_BACKUP=yes vino en la LINEA DE COMANDOS de make)
#     dir_volcados       ruta RELATIVA a infra/ (sin '..'); vacio = backups. El Makefile la pasa
#                        solo si BACKUP_DIR vino en la linea de comandos (las pruebas usan
#                        .test-backups-<hex> y nunca escriben en infra/backups)
#   Salida 0 = se puede seguir; distinta de 0 = negado (mensaje en espanol, nada tocado).
#
# Regla: si la tabla characters tiene filas, se niega SIEMPRE (CONFIRM=yes no basta), sea cual
# sea la migracion que se revertiria: el down de 000001 hace DROP TABLE characters (un
# "on delete restrict" no frena un DROP) y el de 000003 borra la columna saved_at. Solo se
# permite con force_with_backup=yes Y un volcado <dir>/cdda-*.dump VERIFICADO:
#   - de menos de 1 hora y que empiece por la cabecera "PGDMP" de pg_dump -Fc (el de make backup);
#   - con su manifiesto <dir>/cdda-<ts>.manifest (cabecera, linea "dump <nombre>", linea final "end",
#     "database" = la base que se revierte y "created" de la ultima hora);
#   - con <dir>/cdda-<ts>.dump.verified, que SOLO escribe un "make restore-test" terminado en
#     RESTORE OK, y cuyo contenido coincide con el sha256 del volcado y del manifiesto recalculados
#     AQUI en el anfitrion (sha256sum u openssl; no hace falta Docker para esta parte): un volcado
#     cambiado o truncado despues de verificarse, un .verified de otro volcado o un manifiesto
#     cambiado no valen.
# Falla cerrada: si no puede consultar la base o calcular un sha256, niega. Nombre de base:
# ^[a-z][a-z0-9_]{0,62}$ (la misma regla que MIGRATE_SH del Makefile y docs/infra.md).
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
db="$1"
force="$2"
bdir="${3:-backups}"
MAX_AGE=3600   # segundos
MANIFEST_HDR='# cdda-backup-manifest v1'

deny() {
  echo "ERROR: make migrate-down negado: $1" >&2
  echo "No se ha tocado nada." >&2
  exit 1
}

# directorio de volcados: relativo a infra/, solo [A-Za-z0-9._/-], sin componentes '..'
if ! [[ "$bdir" =~ ^[A-Za-z0-9._-][A-Za-z0-9._/-]*$ ]] || [[ "/$bdir/" == *"/../"* ]]; then
  deny "BACKUP_DIR no valido: debe ser una ruta relativa dentro de infra/ (letras, digitos, '.', '_', '-', '/'; sin '..')."
fi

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
  deny "$name tiene $n personaje(s) (tabla characters). Revertir migraciones los pondria en riesgo: el down de 000001 hace DROP TABLE characters y el de 000003 borra characters.saved_at. CONFIRM=yes no basta. Para forzarlo: haga antes make backup y make restore-test (RESTORE OK escribe infra/backups/cdda-<ts>.dump.verified; el volcado debe tener menos de 1 hora) y repita con FORCE_WITH_BACKUP=yes en la linea de comandos de make."
fi

# sha256 en el anfitrion; vacio si no se puede (la guarda niega)
sha256_of() {
  local h=""
  if command -v sha256sum >/dev/null 2>&1; then h="$(sha256sum < "$1" 2>/dev/null)"
  elif command -v openssl >/dev/null 2>&1; then h="$(openssl dgst -sha256 -r < "$1" 2>/dev/null)"; fi
  h="${h%% *}"; h="${h#\\}"
  [[ "$h" =~ ^[0-9a-f]{64}$ ]] && printf '%s' "$h"
}

curdb="$(q "select current_database()")"
[[ "$curdb" =~ ^[a-z][a-z0-9_]{0,62}$ ]] || deny "no se pudo leer el nombre de la base de $name."
now="$(date +%s)"
fresh=""
reasons=""
cands=()
for f in "$bdir"/cdda-*.dump; do cands+=("$f"); done
# del nombre mas nuevo al mas viejo (la marca UTC del nombre ordena)
for ((i = ${#cands[@]} - 1; i >= 0; i--)); do
  f="${cands[$i]}"
  [ -f "$f" ] && [ -s "$f" ] || continue
  # cabecera de pg_dump -Fc: un archivo cualquiera (o el de 1 byte de una prueba matada) no vale
  [ "$(head -c 5 "$f" 2>/dev/null)" = "PGDMP" ] || continue
  m="$(date -r "$f" +%s 2>/dev/null)" || continue
  age=$((now - m))
  # un archivo con fecha futura (reloj o touch) no cuenta: dejaria la guarda abierta para siempre
  if ! { [ "$age" -ge -60 ] && [ "$age" -lt "$MAX_AGE" ]; }; then continue; fi
  b="${f##*/}"; man="${f%.dump}.manifest"; ver="$f.verified"
  if [ ! -f "$man" ] || [ ! -s "$man" ]; then
    reasons="$reasons [$b: falta el manifiesto ${man##*/} (make backup lo escribe junto al volcado)]"; continue
  fi
  if [ "$(head -1 "$man" | tr -d '\r')" != "$MANIFEST_HDR" ] || [ "$(tail -n 1 "$man" | tr -d '\r')" != "end" ] \
     || ! tr -d '\r' < "$man" | grep -qxF "dump $b"; then
    reasons="$reasons [$b: el manifiesto ${man##*/} no es valido o es de otro volcado]"; continue
  fi
  # el manifiesto debe ser de ESTA base y haberse creado hace menos de 1 hora (la fecha de la copia,
  # no solo el mtime del volcado, que un cp o un touch cambian)
  mdb="$(tr -d '\r' < "$man" | sed -n 's/^database //p' | head -1)"
  if [ "$mdb" != "$curdb" ]; then
    reasons="$reasons [$b: el manifiesto es de la base ${mdb:-?}, no de $curdb]"; continue
  fi
  mcr="$(tr -d '\r' < "$man" | sed -n 's/^created //p' | head -1)"
  mce="$(date -u -d "$mcr" +%s 2>/dev/null)"
  if ! [[ "$mcr" =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z$ ]] || [ -z "$mce" ] \
     || [ $((now - mce)) -lt -60 ] || [ $((now - mce)) -ge "$MAX_AGE" ]; then
    reasons="$reasons [$b: la fecha de creacion del manifiesto ('${mcr:-?}') no es de la ultima hora]"; continue
  fi
  if [ ! -f "$ver" ]; then
    reasons="$reasons [$b: falta ${ver##*/}: haga make restore-test (solo un RESTORE OK lo escribe)]"; continue
  fi
  hd="$(sha256_of "$f")"; hm="$(sha256_of "$man")"
  if [ -z "$hd" ] || [ -z "$hm" ]; then
    reasons="$reasons [$b: no se pudo calcular el sha256 en el anfitrion (sha256sum u openssl)]"; continue
  fi
  l1="$(sed -n 1p "$ver" | tr -d '\r')"; l2="$(sed -n 2p "$ver" | tr -d '\r')"; l3="$(sed -n 3p "$ver")"
  if [ "${l1#*  }" != "$b" ] || [ "${l2#*  }" != "${man##*/}" ]; then
    reasons="$reasons [$b: ${ver##*/} es de otro volcado]"; continue
  fi
  if [ "$l1" != "$hd  $b" ]; then
    reasons="$reasons [$b: el sha256 del volcado no coincide con ${ver##*/}: el volcado cambio o se trunco despues de su RESTORE OK]"; continue
  fi
  if [ "$l2" != "$hm  ${man##*/}" ] || [ -n "$l3" ]; then
    reasons="$reasons [$b: el manifiesto cambio despues de su RESTORE OK (sha256 distinto del de ${ver##*/})]"; continue
  fi
  fresh="$f"; fresh_age="$age"; break
done
if [ -z "$fresh" ]; then
  if [ -z "$reasons" ]; then
    deny "$name tiene $n personaje(s) y FORCE_WITH_BACKUP=yes exige un volcado reciente y verificado: no hay ningun archivo $bdir/cdda-*.dump con cabecera PGDMP (pg_dump -Fc) de menos de 1 hora. Haga make backup y make restore-test."
  fi
  deny "$name tiene $n personaje(s) y FORCE_WITH_BACKUP=yes exige un volcado reciente y VERIFICADO por make restore-test; ninguno vale:$reasons"
fi
echo "AVISO: $name tiene $n personaje(s); se sigue por FORCE_WITH_BACKUP=yes con el volcado $fresh (hace ${fresh_age} s; manifiesto y sha256 verificados por restore-test)."
exit 0
