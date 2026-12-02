# Infraestructura (fases I0-I3)

Entorno de contenedores del servidor co-op de Cataclysm-DDA. Todo vive en `infra/`.
Las fases I0-I2 levantan PostgreSQL 16 (I0), el esquema y el mundo por defecto (I1) y un gateway HTTP en Go con cuentas, sesiones, límite de peticiones, lista de mundos y tickets de entrada firmados (I2). En I3 el servidor del motor C++ se conecta a PostgreSQL (opción CMake `DB`, ver «El motor y PostgreSQL»). Resumen operativo al final: «Cómo levantar, probar y limpiar».

## Requisitos

- Docker Desktop en marcha (probado con Docker 27.4.0 y Compose v2.31.0). Comprobar con `docker info`.
- `make` de MSYS2 (GNU Make 4.4.1, en `C:\msys64\usr\bin`). No hacen falta Go, `psql` ni `redis-cli` en el equipo: se usan dentro de los contenedores.
- Puertos libres en `127.0.0.1`: `5433` (PostgreSQL), `6380` (Redis) y `8080` (gateway). Solo escuchan en el bucle local.

## Primer arranque

```sh
cp infra/.env.example infra/.env
# editar infra/.env y sustituir cada CAMBIAME por un valor aleatorio, p. ej.:
#   openssl rand -hex 24
```

`infra/.env` está en `.gitignore`: nunca se sube al repositorio. `infra/.env.example` no lleva secretos reales. Las contraseñas de los roles de PostgreSQL (`GATEWAY_DB_PASSWORD`, `ENGINE_DB_PASSWORD`) no hace falta escribirlas: `make up` / `make roles` las generan (ver «Base de pruebas y roles con permisos mínimos»).

## Comandos

En Git Bash / MSYS2 (añadir `make` al final del PATH; si se pone al principio, el `docker` de Windows puede perder sus plugins):

```sh
export PATH=$PATH:/c/msys64/usr/bin
make -C infra help     # lista los objetivos
make -C infra up       # levanta postgres, redis y gateway y espera a que estén healthy
make -C infra ps       # estado
make -C infra logs     # registros (Ctrl+C para salir)
make -C infra psql     # consola psql dentro del contenedor
make -C infra e2e      # recorrido de extremo a extremo con curl (ver «Recorrido de extremo a extremo»)
make -C infra e2e-engine         # gateway → ticket → cataclysm-probe → motor --db (ver «I3: el motor con base de datos…»)
make -C infra e2e-engine-faults  # lo mismo + postgres congelado/parado durante el juego, kill -9 y reconexión
make -C infra backup        # volcado pg_dump -Fc de cdda a infra/backups/ (ver «Copias de seguridad»)
make -C infra restore-test  # restaura el último volcado en una base temporal y lo compara con cdda
make -C infra down     # detiene, conserva los datos
make -C infra clean CONFIRM=yes   # down -v: BORRA los volúmenes pgdata y redisdata
```

`make clean` sin `CONFIRM=yes` (exacto, en la línea de comandos de make) no hace nada: imprime un aviso en español y termina con código 1. Un `CONFIRM=yes` exportado en el entorno (`export CONFIRM=yes`, o `CONFIRM=yes make clean`) **no** vale: el `Makefile` comprueba `$(origin CONFIRM)` además del valor, igual que en `make migrate-down`. `make psql` necesita una terminal interactiva (TTY); sin ella, usar `docker compose exec -T postgres ...` como en "Verificación manual".

En PowerShell, sin `make`, el equivalente directo:

```powershell
cd infra
docker compose up -d --wait --build
docker compose ps
docker compose down
```

Notas de MSYS2:

- El `Makefile` exporta `MSYS_NO_PATHCONV=1` para que MSYS no convierta rutas tipo `/migrations` en rutas de Windows al llamar a `docker`.
- El `make` de MSYS2 ejecuta las recetas con un entorno casi vacío (sin `USERPROFILE` ni `ProgramFiles`), y en ese entorno `docker compose` (plugin) no se encuentra. El `Makefile` detecta esto y usa el binario independiente `docker-compose` (mismo Compose v2) que está en el PATH de Docker Desktop.
- Por ese mismo entorno sin `HOME`, al construir imágenes (`make up`, `make test`) buildx guarda su estado en `infra/.docker/` en lugar de `~/.docker`. No contiene credenciales; está en `.gitignore` y se puede borrar.

## Migraciones y esquema

Las migraciones están en `infra/db/migrations` (formato `golang-migrate`: `NNNNNN_nombre.up.sql` / `.down.sql`) y las aplica el servicio `migrator` (`migrate/migrate:v4.17.1`, montaje de solo lectura, perfil `tools`: `make up` no lo arranca).

```sh
make -C infra migrate        # aplica las migraciones pendientes (up); "no change" si no hay nada
make -C infra migrate-down CONFIRM=yes   # revierte UNA migración (down 1): BORRA tablas y datos (guarda abajo)
make -C infra test-schema    # prueba del esquema sobre cdda_test (hace antes migrate-test): imprime OK/FAIL por comprobación
make -C infra migrate MIGRATE_DB=otra_base   # lo mismo sobre otra base del mismo PostgreSQL (vale también en migrate-down)
make -C infra migrate-test   # crea la base de pruebas cdda_test si falta y la migra (ver «Base de pruebas y roles»)
```

`make migrate-down` sin `CONFIRM=yes` (exacto, en la línea de comandos de make; un `CONFIRM` exportado en el entorno, `CONFIRM=YES` o `CONFIRM=yesno` no valen) no hace nada: explica qué borraría y sale con código 1, igual que `make clean`. `down 1` deshace solo la última migración: con `000004` aplicada quita la columna `characters.savegame_version` y su `CHECK`; la siguiente vez (`000003`) quita las restricciones, los índices y la columna `saved_at`; la siguiente (`000002`) borra el mundo por defecto; y la siguiente (`000001`) elimina todo el esquema y sus datos.

`MIGRATE_DB` (solo en la línea de comandos; un valor exportado en el entorno se ignora) elige otra base del mismo servidor; el nombre debe cumplir `^[a-z][a-z0-9_]{0,62}$` (empieza por letra minúscula, solo `a-z`, `0-9` y `_`, como mucho 63 caracteres: la misma regla en la guarda y en el `Makefile`); vacío = `POSTGRES_DB` de `infra/.env`. Existe para que `schema_test.sh` pruebe `migrate-down` sobre una base de usar y tirar sin tocar la de desarrollo.

### Guarda de `make migrate-down` (personajes)

Aunque venga `CONFIRM=yes`, `make migrate-down` pasa antes por `infra/db/guard_migrate_down.sh`, que **no modifica nada** y solo decide:

- Si la tabla `characters` tiene **alguna fila**, se niega (código distinto de 0, mensaje en español con el número de personajes, «No se ha tocado nada»), **sea cual sea la migración** que se revertiría: el `down` de `000001` hace `DROP TABLE characters` (un `on delete restrict` no frena un `DROP`), el de `000003` borra la columna `characters.saved_at` y el de `000004` la columna `characters.savegame_version`. No se intenta adivinar qué `down` es «seguro».
- Solo se permite con personajes si además se pasa `FORCE_WITH_BACKUP=yes` (exacto y en la **línea de comandos** de make, como `CONFIRM`) **y** existe un volcado reciente **y verificado** (Task 4b):
  - un archivo `infra/backups/cdda-*.dump` que **empiece por la cabecera `PGDMP`** de `pg_dump` en formato personalizado (`-Fc`, el que produce `make backup`) y cuya fecha de modificación tenga **menos de 1 hora**;
  - su **manifiesto** `cdda-<ts>.manifest`: cabecera `# cdda-backup-manifest v1`, línea `dump cdda-<ts>.dump`, línea final `end`, `database` igual a la base que se revierte (se lee con `current_database()`) y `created` de la **última hora**. Así no basta con que un `cp` o un `touch` hayan renovado el mtime de un volcado viejo;
  - su **verificación** `cdda-<ts>.dump.verified`, que **solo escribe un `make restore-test` terminado en `RESTORE OK`**, con el sha256 del volcado y del manifiesto. La guarda **recalcula ambos sha256 en el anfitrión** (`sha256sum`, o `openssl dgst -sha256` si falta; no necesita Docker ni la base para esta parte) y los compara.
  No cuentan: archivos sin esa cabecera (un archivo de 1 byte, texto cualquiera, una cabecera cortada), vacíos, más viejos, con fecha futura (más de 60 s), con otro nombre (`*.sql`, `x-cdda.dump`), un directorio inexistente, un volcado **sin manifiesto**, **sin `.verified`**, con un `.verified` **de otro volcado** o con un contenido que no coincide, un volcado **cambiado o truncado después** de su `RESTORE OK`, un manifiesto cambiado después, un manifiesto **de otra base** o con `created` de hace más de 1 hora (o futuro). La negativa dice el motivo de cada candidato reciente. Se prueban del más nuevo al más viejo. Así, lo que antes era un consejo («`make backup` y `make restore-test` antes de forzar») ahora lo exige la guarda. Las pruebas dan a cada caso negativo un conjunto (manifiesto + `.verified`) por lo demás válido, para que solo la regla que nombran pueda rechazarlo.
- `BACKUP_DIR=ruta` (solo en la línea de comandos, como `CONFIRM`; exportado en el entorno se ignora) cambia el directorio donde se buscan los volcados. Debe ser una ruta **relativa a `infra/`** con letras, dígitos, `.`, `_`, `-` y `/`, sin componentes `..` (una ruta absoluta o con `..` se niega). Por defecto, `backups`. Lo usan las pruebas para no escribir nunca en el `infra/backups/` real.
- La guarda y el `down 1` van en **una sola línea** de la receta unidas por `&&`: `make -i`, `make -k` o una `i` en `MAKEFLAGS` no pueden saltarse una negativa de la guarda.
- Sin personajes (o sin tabla `characters`, p. ej. una base vacía), sigue.
- Falla cerrada: si no puede consultar la base (pila parada, base inexistente, nombre no válido) se niega.

```sh
make -C infra migrate-down CONFIRM=yes                        # se niega si hay personajes
make -C infra backup && make -C infra restore-test              # RESTORE OK escribe cdda-<ts>.dump.verified
make -C infra migrate-down CONFIRM=yes FORCE_WITH_BACKUP=yes  # solo con un volcado de < 1 h, su manifiesto y su .verified
```

`infra/backups/` y los directorios de prueba `infra/.test-backups-*/` están en `.gitignore` (los volcados llevan hashes de contraseñas).

### Migración `000003_hardening`

| Objeto | Definición |
|---|---|
| `worlds_slug_format_chk` | `CHECK (slug ~ '^[a-z0-9-]{1,64}$')`: la misma gramática que `/v1/join` (solo `a-z`, `0-9` y `-`, de 1 a 64 bytes; mayúsculas, `_`, espacios, acentos, el signo Kelvin o un `\n` final se rechazan) |
| `worlds_status_chk` | `CHECK (status in ('active', 'inactive'))` (sensible a mayúsculas) |
| `worlds_time_scale_chk` | `CHECK (time_scale > 0)` |
| `accounts_role_chk` | `CHECK (role in ('player', 'admin'))` |
| `characters.saved_at` | `timestamptz`, admite `NULL` (nunca guardado), sin valor por defecto: momento del último guardado del motor |
| `sessions_expires_at_idx` | `btree (expires_at)`: purga de sesiones caducadas |
| `audit_log_created_at_idx` | `btree (created_at)`: auditoría por fecha |
| `characters_world_id_idx`, `characters_account_id_idx` | `btree (world_id)`, `btree (account_id)`: personajes por mundo y por cuenta, incluidos los muertos (el índice único parcial solo cubre los vivos) |

Una violación da SQLSTATE `23514` con el nombre de la restricción. Los `CHECK` se validan contra las filas existentes al aplicar la migración (no son `NOT VALID`): la semilla de `000002` los cumple y, si alguna fila no los cumpliera, la migración fallaría entera sin cambiar nada (golang-migrate envía cada archivo en una sola petición). El `down` usa `drop` sin `if exists` y deja el esquema **exactamente** como tras `000002` (`schema_test.sh` compara `pg_dump -s` con una base de referencia).

### Migración `000004_character_engine_version`

| Objeto | Definición |
|---|---|
| `characters.savegame_version` | `integer`, admite `NULL`, sin valor por defecto: el `savegame_version` del motor (`savegame.cpp`) con el que se escribió `characters.data` |
| `characters_savegame_version_chk` | `CHECK (savegame_version IS NULL OR savegame_version > 0)` (definición real según `pg_get_constraintdef`: `CHECK (((savegame_version IS NULL) OR (savegame_version > 0)))`) |

Es el sello de versión del personaje (Ruling 12): va en una **columna** y no dentro de `data` para poder consultarlo por SQL (p. ej. `select count(*) from characters where savegame_version < 39` tras actualizar el motor) sin contaminar el JSON que carga el motor. El motor (Task 8b) lo escribe al crear y al guardar, y la Task 10 fija `savegame_loading_version` con él al cargar y **niega la admisión** si es mayor que la versión del motor en marcha.

**Significado de `NULL`**: el gateway no puede insertar personajes (solo los lee), así que un `NULL` solo puede venir de una fila que escribió el motor **antes** de que existiera la columna, o de un personaje aún no creado. Regla segura (registrada en el ledger de I3, Task 7):

- `savegame_version IS NULL` y `data <> '{}'` → el motor **NIEGA** la admisión (versión desconocida: las migraciones de carga podrían aplicarse mal en silencio); la fila se conserva intacta.
- `savegame_version IS NULL` y `data = '{}'` → personaje todavía no creado.

Un `0` o un negativo da `23514` con `characters_savegame_version_chk`. Añadir la columna sin valor por defecto no reescribe la tabla; las filas existentes quedan en `NULL`. El `down` (sin `if exists`) quita la restricción y la columna y deja el esquema **exactamente** como tras `000003` (`schema_test.sh` lo compara con `pg_dump -s` contra una referencia `000001`-`000003` aplicada con `psql`); la guarda de `migrate-down` lo impide si hay personajes, igual que antes.

**Regla de slugs**: todo mundo, también los de usar y tirar de las pruebas, necesita un slug `^[a-z0-9-]{1,64}$`; las pruebas usan `st-<hex>-…` (`schema_test.sh`, pruebas del store) y `tw-<hex>-…` (pruebas de la API). Los nombres de cuenta y de personaje no tienen esa restricción. `GET /v1/worlds` ordena por `slug collate "C"` (orden de bytes, igual que Go: `a-c` antes que `ab`); la imagen `postgres:16-alpine` usa musl, cuyo `en_US.utf8` ya compara por bytes, pero con glibc (imagen Debian) `en_US.utf8` ignora el `-` y el orden cambiaría: `TestListWorldsByteOrderIgnoresColumnCollation` lo fija con una tabla (en un esquema de usar y tirar creado por la conexión de fixtures) cuya columna usa una intercalación ICU que ignora la puntuación.

`infra/db/tests/schema_test.sh` también se puede ejecutar directamente con `bash` (`bash infra/db/tests/schema_test.sh [--selfcheck] [--db base]`). Corre sobre la base de **pruebas** `cdda_test` (o la de `--db` / `make test-schema TEST_DB=base`, validada con `^[a-z][a-z0-9_]{0,62}$`) como propietario. Usa `psql` dentro del contenedor, nombres únicos por ejecución y borra sus filas al salir (prefijo literal con `starts_with`, también si termina a mitad o con Ctrl+C; si la limpieza falla, da `FAIL`), así que se puede repetir. No depende de la `engine_address` configurada de `valle-muerto` (`make seed`): exige que el mundo exista (si no, `FAIL` sin tocar nada), guarda su dirección al empezar, la cambia temporalmente para probar `make seed` y la **restaura exactamente** al salir (comprobación `engine_address_restored_after_run`). Las comprobaciones negativas exigen el SQLSTATE y el nombre de restricción concretos (por ejemplo `23505` `characters_one_alive_uidx`): cualquier otro error (typo, conexión caída) da `FAIL` con el error real. `SCHEMA_TEST_SELFCHECK=1 bash infra/db/tests/schema_test.sh` (o `make -C infra test-schema SCHEMA_TEST_SELFCHECK=1`, con la variable en la línea de comandos de make, que se la pasa al script como `--selfcheck`: bajo el `make` de MSYS2 las variables de entorno no llegan al `bash` de las recetas, así que `SCHEMA_TEST_SELFCHECK=1 make test-schema` NO la activa) añade una autoverificación que prueba, para cada comprobación negativa, tres variantes erróneas (SQLSTATE falso, restricción falsa, SQL con typo) y exige que se rechacen. Las comprobaciones negativas de `000003` van dentro de `begin; …; rollback;`: aunque una restricción faltara, no dejan filas.

La sección de `migrate-down` del script **nunca revierte la base de desarrollo**: crea tres bases de usar y tirar (`cdda_scratch_<hex>`, `cdda_scratch_<hex>_ref` y `cdda_scratch_<hex>_ref2`), migra la primera con `make migrate MIGRATE_DB=…` (versión 4), prueba la guarda directamente y a través de `make migrate-down CONFIRM=yes MIGRATE_DB=… BACKUP_DIR=…` (negado con un personaje, en la versión 4 y otra vez en la 3; `FORCE_WITH_BACKUP` y `BACKUP_DIR` exportados en el entorno ignorados; `FORCE_WITH_BACKUP=yes` con un volcado `PGDMP` reciente sí baja; sin personajes baja), compara el esquema tras el `down` de `000004` con la referencia `_ref` (`000001`-`000003` aplicados con `psql`; control: en la versión 4 el esquema **no** coincide con esa referencia) y tras el `down` de `000003` con `_ref2` (`000001` + `000002`), vuelve a subir hasta la 4 y borra las tres bases al salir (también si termina a mitad). Los volcados falsos van **solo** a un directorio propio `infra/.test-backups-<hex>/` (ignorado por git, borrado en el `trap`): archivo de 1 byte, texto cualquiera, cabecera cortada, vacío, `PGDMP` de hace 2 h, `PGDMP` con fecha futura, otros nombres, y por último un `PGDMP` reciente (el único permitido); además, rutas de `BACKUP_DIR` absolutas, con `..` o con espacios se niegan. **Nunca escribe en `infra/backups/`**: un `SIGKILL` (p. ej. por falta de memoria) no se puede atrapar, y un volcado falso olvidado allí abriría la guarda durante una hora. Al empezar borra los `infra/backups/cdda-st-*.dump` que dejara una versión anterior de la prueba e informa (`INFO`, sin borrar) de las bases `cdda_scratch_%` y de los directorios `infra/.test-backups-*` de otras ejecuciones, para que una ejecución matada no pase desapercibida (se borran a mano: `drop database … with (force)` y `rm -r`). Antes de lanzar ningún `make migrate-down` comprueba con `make -n` y con `make -n -i` que la guarda y el `down 1` están en la misma línea unidos por `&&` y reciben `MIGRATE_DB`; si no, se salta la sección con `FAIL`. Al final exige que la base de la prueba siga en la versión 4 sin cambios (las comprobaciones se llaman `dev_db_version_*` por historia: hasta I3 la prueba corría sobre la base de desarrollo) y que la `engine_address` de `valle-muerto` en la base de desarrollo no haya cambiado (`dev_db_engine_address_untouched`).

La URL de conexión del `migrator` lleva la contraseña y es visible con `docker inspect` (limitación aceptada en local). Si la contraseña contiene `@`, `/` o `:` la URL se rompe: la contraseña generada en `infra/.env` debe ser alfanumérica (p. ej. `openssl rand -hex 24`).

Reglas de borrado:

- `characters.account_id` y `characters.world_id`: `on delete restrict`. Borrar una cuenta o un mundo que tenga personajes **falla** (no se pierden personajes por accidente).
- `sessions.account_id` y `world_clock.world_id`: `on delete cascade` (datos derivados).
- Un solo personaje vivo por cuenta y mundo (índice único parcial `where status='alive'`); puede haber varios muertos. `username` es único sin distinguir mayúsculas (`lower(username)`).
- `gen_random_uuid()` es nativo de PostgreSQL 13+: no hace falta `pgcrypto`.

## Base de pruebas y roles con permisos mínimos (I3)

### Base de pruebas `cdda_test`

Las pruebas ya no tocan la base de desarrollo `cdda`: usan `cdda_test`, en el mismo PostgreSQL, con **la misma estructura** porque recibe las mismas migraciones. Su propietario es el superusuario `POSTGRES_USER` de `infra/.env` (no hay otro rol propietario).

```sh
make -C infra test-db        # crea cdda_test si no existe (idempotente)
make -C infra migrate-test   # test-db + las migraciones (mismo mecanismo que MIGRATE_DB) + make roles en cdda_test
```

`make test`, `make test-schema` y `make test-roles` dependen de `migrate-test`: funcionan desde un estado limpio (crean y migran `cdda_test` si hace falta).

### Roles

Dos roles de PostgreSQL (`infra/db/roles.sql`, aplicado por `infra/db/roles.sh`), ambos `LOGIN` **sin** superusuario, `CREATEDB`, `CREATEROLE`, `REPLICATION` ni `BYPASSRLS`, sin pertenecer a ningún otro rol y sin parámetros propios:

- `cdda_gateway`: el gateway HTTP (`DATABASE_URL` del servicio `gateway`) y el sistema bajo prueba de `make test`.
- `cdda_engine`: el motor C++ (`--db-selftest` desde la Task 5; el repositorio de personajes en la Task 8b).

**El superusuario se usa solo para migrar, sembrar (`make seed`), crear la base de pruebas, aplicar los roles y limpiar** (las pruebas y el e2e borran sus filas con él). Nada de lo que atiende peticiones entra con él.

Permisos exactos (los comprueba `roles_test.sh`, también en la base de desarrollo; justificados por las consultas reales de `infra/gateway/internal/store/store.go`):

| Tabla | `cdda_gateway` | Por qué | `cdda_engine` | Por qué |
|---|---|---|---|---|
| `accounts` | `SELECT`, `INSERT (username, password_hash)`, `UPDATE (last_login)` | registro (`insert into accounts (username, password_hash) … returning id`: el código no inserta nada más), login y join leen la cuenta (con `password_hash`), el login anota `last_login`. **No** puede fijar `role`, `banned`, `id`, `email` ni `created_at` al insertar (toman su valor por defecto: `player`, `false`, …). **Sin** `DELETE` (el gateway no borra cuentas) y **sin** `UPDATE` de `banned`, `password_hash` o `role` | `SELECT (id, banned)` | re-comprobar el baneo en cada admisión; **nunca** `password_hash`, `username` ni el resto (un `select *` da `42501`) |
| `sessions` | `SELECT`, `INSERT`, `UPDATE (revoked)`, `DELETE` | crear, buscar, rotar y revocar sesiones; `DELETE` para la purga de sesiones caducadas (Task 3) | — | nada |
| `audit_log` | `INSERT` + `USAGE, SELECT` en `audit_log_id_seq` | solo añade eventos; no la lee ni la corrige (auditoría de solo añadir). El `bigserial` necesita la secuencia (Ruling 8) | `INSERT` + secuencia | eventos del motor |
| `worlds` | `SELECT` | lista de mundos y join | `SELECT` | configuración del mundo |
| `world_clock` | `SELECT` | solo lectura | `SELECT`, `UPDATE (current_turn, updated_at)` | avanzar el reloj del mundo; no puede mover el reloj a otro mundo (`world_id`) |
| `characters` | `SELECT` | join busca el personaje vivo; **el gateway solo lee personajes** | `SELECT`; `INSERT (account_id, world_id, name, data, pos_x, pos_y, pos_z, saved_at, savegame_version)`; `UPDATE (data, pos_x, pos_y, pos_z, status, died_at, death_cause, version, saved_at, savegame_version)` | crear, cargar, guardar y marcar muertos; un motor con fallos **no** puede mover un personaje de cuenta (`account_id`) ni de mundo (`world_id`), renombrarlo (`name`), cambiar su `id` o su `created_at`; al crear no elige `id`, `status`, `version`, `created_at`, `died_at` ni `death_cause` (valores por defecto: `alive`, `0`, …) |

Los privilegios de `INSERT`/`UPDATE` marcados con columnas son **por columna** (Task 8a, decidido en las revisiones de la Task 2): no hay `INSERT` ni `UPDATE` a nivel de tabla en esas tablas. Una sentencia que toque una sola columna no concedida falla entera con `42501 permission denied for table …` (no hay actualización parcial). `SELECT … FOR UPDATE` sobre `characters` y `world_clock` sigue funcionando (PostgreSQL exige `UPDATE` en al menos una columna). El `INSERT` del motor es por columnas (y no de tabla) porque al crear un personaje solo necesita esas nueve: el estado nace `alive`, la versión `0` y la fecha de creación la pone la base.

Verificación (como propietario, en `cdda` o `cdda_test`):

```sql
-- columnas con UPDATE efectivo del motor en characters (debe dar las 10 de la tabla)
select string_agg(attname, ' ' order by attname) from pg_attribute
 where attrelid = 'public.characters'::regclass and attnum > 0 and not attisdropped
   and has_column_privilege('cdda_engine', attrelid, attnum, 'UPDATE');
select has_column_privilege('cdda_engine', 'public.characters', 'account_id', 'UPDATE');  -- f
select has_column_privilege('cdda_gateway', 'public.accounts', 'role', 'INSERT');          -- f
select has_table_privilege('cdda_engine', 'public.characters', 'UPDATE');                  -- f (solo por columnas)
select has_database_privilege('cdda_gateway', 'template1', 'CONNECT');                     -- f
```

Ningún rol tiene `DELETE` salvo el gateway en `sessions`; ninguno puede `TRUNCATE`, crear tablas, esquemas o tablas temporales, ni alterar o borrar tablas (no son propietarios). Además:

- **Conexión**: se revoca a `PUBLIC` todo privilegio sobre `cdda`, `cdda_test`, la base de mantenimiento `postgres` y la plantilla `template1` (por defecto toda base nueva da `CONNECT` y `TEMP` a `PUBLIC`; `template1` también); los dos roles reciben solo `CONNECT` en `cdda` y `cdda_test` (sin `TEMP`), que son las **únicas** bases a las que pueden conectar (`template0` no admite conexiones). Conectarse a `postgres` o a `template1` da `FATAL: permission denied for database "…"` (42501). Quitar el `CONNECT` de `template1` no afecta al superusuario (salta los permisos) ni a `CREATE DATABASE` (copia la plantilla sin conectarse a ella; la base nueva no hereda el ACL de la plantilla). Limitación: una base creada después a mano (p. ej. las de usar y tirar `cdda_scratch_*` de `schema_test.sh`) vuelve a dar `CONNECT` a `PUBLIC` por defecto de PostgreSQL; allí los roles no tienen permisos sobre ninguna tabla.
- **Esquema `public`**: `PUBLIC` pierde `CREATE` (PostgreSQL 16 ya no lo daba) y también `USAGE`; los dos roles solo tienen `USAGE`.
- **Convergente**: `roles.sql` revoca todo lo de los dos roles sobre tablas, secuencias y funciones y concede exactamente la tabla de arriba, en una sola transacción. Un `GRANT` puesto a mano desaparece en el siguiente `make roles`.
- **Tablas futuras**: si una migración añade una tabla, hay que añadir sus permisos a `roles.sql`; `make migrate` y `make migrate-test` vuelven a aplicar `roles.sql` al terminar (solo en `cdda` y `cdda_test`; nunca en otras bases como las de usar y tirar).

### `make roles` y las contraseñas

```sh
make -C infra roles        # contraseñas en infra/.env si faltan + roles.sql en cdda y cdda_test (si existe)
make -C infra test-roles   # prueba de permisos contra cdda_test; ROLES_TEST_SELFCHECK=1 para la autoverificación
```

- `GATEWAY_DB_PASSWORD` y `ENGINE_DB_PASSWORD` viven **solo** en `infra/.env` (git-ignorado; `.env.example` lleva `CAMBIAME`). Si faltan, están vacías o valen `CAMBIAME`, `roles.sh` las genera: 32 caracteres `[A-Za-z0-9]` de `/dev/urandom` (sirven tal cual en una URL), escritas con un temporal `infra/.env.tmp-*` y `mv`. Un valor existente que no sea alfanumérico de 32 o más se rechaza sin tocar nada. Nunca se imprimen.
- `roles.sql` **no contiene** contraseñas: llegan a `psql` como variables (`\set`) por la **entrada estándar**, nunca en la línea de comandos de `docker` ni de `psql`. Se guardan como verificador SCRAM-SHA-256.
- **Idempotente**: antes de cambiar una contraseña, `roles.sh` prueba un login por TCP (scram) con la de `infra/.env`; si funciona, no toca el verificador. Una segunda ejecución no cambia nada del catálogo (atributos, verificador, ACL de bases, esquema, tablas y columnas: lo comprueba `roles_test.sh`) ni de `infra/.env`. Si cambia el valor de `infra/.env`, el siguiente `make roles` actualiza el rol.
- `make up` aplica `make roles` antes de levantar el gateway (que ya entra como `cdda_gateway`); en una pila recién creada solo crea los roles y la conexión (sin tablas aún) y `make migrate` concede luego los permisos de tablas. Todos los objetivos que usan compose necesitan `GATEWAY_DB_PASSWORD` en `infra/.env` (compose la exige al leer el archivo): `make up`, `migrate`, `test-db`, `roles` y los que dependen de ellos la generan antes si falta.
- Variables nuevas: `GATEWAY_DB_PASSWORD`, `ENGINE_DB_PASSWORD` (en `infra/.env`) y `TEST_FIXTURE_DATABASE_URL` (solo en el servicio `gateway-test`, ver abajo).

### `roles_test.sh`

`infra/db/tests/roles_test.sh` (o `make test-roles`) corre contra `cdda_test`: como **propietario** (socket local) para fixtures, controles y catálogo, y como **cada rol** por TCP al host `postgres` (regla `scram-sha-256` de `pg_hba`, no `trust`; la contraseña llega a `psql` por stdin). Comprueba:

- `make roles` dos veces: las dos terminan bien, ninguna salida contiene una contraseña, la instantánea del catálogo (lo que muestran `\du` y `\dp`, más el verificador de contraseña comparado por hash, sin imprimirlo) y `infra/.env` quedan idénticos;
- atributos (`rolsuper=f`, `rolcreatedb=f`, `rolcreaterole=f`, …), sin pertenencias, la sesión es de verdad el rol, una contraseña errónea no entra;
- conexión: a `cdda` y `cdda_test` sí, a `postgres` y `template1` no (y son las únicas bases conectables para los roles, sin contar las efímeras `cdda_scratch_*`/`cdda_restore_check_*` de las pruebas); `PUBLIC` sin `CONNECT` ni `TEMP`; esquema `public` solo con `USAGE` de los dos roles;
- la **matriz exacta** de privilegios de tabla y columna de cada rol, en `cdda_test` y en `cdda` (cualquier privilegio de más o de menos da `FAIL` con la lista), y además el privilegio **efectivo** por columna con `has_column_privilege` (`UPDATE`/`INSERT` del motor en `characters`, `UPDATE` en `world_clock`, `INSERT` del gateway en `accounts`: exactamente las columnas de la tabla de arriba) y que no queda `INSERT`/`UPDATE` de tabla (`has_table_privilege` = `f`);
- columnas (Task 8a): como el motor, `update characters set name/account_id/world_id/id/created_at = …` (y una mezcla de `data` con `account_id`) da `42501`, igual que insertar con `id`, `status`, `version` o `created_at`, y `update world_clock set world_id = …`; en positivo, **un solo** `UPDATE` con todas las columnas del guardado (`data, version, saved_at, savegame_version, pos_*, status, died_at, death_cause`) sobre el personaje del propietario, un `INSERT` con las nueve columnas permitidas y `SELECT … FOR UPDATE` funcionan; como el gateway, `insert into accounts (username, password_hash, role|banned|id|email|created_at)` da `42501` y con solo `(username, password_hash)` funciona y deja `role = player`, `banned = false`;
- positivos reales de cada rol (insertar cuenta, sesión y auditoría —la secuencia—, actualizar `last_login` y `revoked`, borrar sesiones; el motor inserta y actualiza personajes y el reloj sobre filas creadas por el propietario);
- negativos con **SQLSTATE exacto `42501` y el mensaje** (`permission denied for table …`, `… for schema public`, `must be owner of table …`, `… temporary tables …`): para cada uno, la misma sentencia **como propietario debe funcionar** (control: la sentencia es válida y solo cambia el privilegio). Todo va en `begin … rollback`. Las conexiones rechazadas no traen SQLSTATE en `psql` (el `FATAL` llega antes de la sesión): se comprueba el mensaje exacto de PostgreSQL para 42501. `--selfcheck` exige además que el comprobador rechace un SQLSTATE y un mensaje falsos y, en las conexiones rechazadas, un mensaje con otra base y una base a la que el rol sí conecta.

Sabotajes comprobados: conceder `INSERT` sobre `characters` al gateway en `roles.sql` → fallan `gw_insert_characters_denied` y la matriz; quitar el `UPDATE` del motor sobre `characters` → falla `en_update_characters`; quitar la secuencia al gateway → falla `gw_insert_audit_log_uses_sequence`; imprimir una contraseña en `roles.sh` → fallan `make_roles_output_has_no_password_*`. Task 8a: volver a dar `UPDATE` de tabla al motor sobre `characters` → fallan la matriz, `en_characters_update_columns_*` y `en_update_characters_name_denied`/`…_account_id_denied`; quitar `savegame_version` de su lista de columnas → falla `en_update_characters`; dar al gateway `INSERT (role)` en `accounts` → fallan la matriz y `gw_insert_accounts_role_denied`; quitar el `revoke` de `template1` → fallan `*_connect_template1_denied` y `public_no_connect_no_temp`.

### Pruebas Go: dos conexiones

El servicio `gateway-test` apunta **solo** a `cdda_test` con dos URL:

| Variable | Rol | Para qué |
|---|---|---|
| `DATABASE_URL` | `cdda_gateway` | el **sistema bajo prueba**: el store y la API corren con el mismo rol que el gateway real; si el código necesitara un privilegio que el rol no tiene, la prueba falla |
| `TEST_FIXTURE_DATABASE_URL` | propietario (`POSTGRES_USER`) | **solo fixtures**: crear y borrar mundos, personajes y cuentas de usar y tirar, marcar baneos, leer `audit_log` y comprobar filas. Solo existe en este servicio |

Los ayudantes (`realDB` en `internal/api/register_test.go`, `testStore`/`fixtures` en `internal/store/store_test.go`) abren las dos; la de fixtures falla (no se omite) si falta o si no apunta a una base `*_test`. `TestStoreTestsRunAsRestrictedRole` comprueba que `DATABASE_URL` es un rol sin superusuario en la misma base `*_test` y que recibe `42501` al leer `audit_log` o crear una tabla. `TestListWorldsByteOrderIgnoresColumnCollation` ya no usa tablas temporales (el rol no tiene `TEMP`): la conexión de fixtures crea un esquema de usar y tirar `icu_<hex>` con una tabla `worlds` de intercalación ICU, da al rol solo `USAGE`/`SELECT` sobre él, y `ListWorlds` corre por el rol restringido con ese esquema primero en el `search_path`; sigue fallando si se quita `collate "C"`.

### Quién usa qué

- `make test-schema` (`schema_test.sh`) corre como propietario sobre `cdda_test` (necesita DML libre y crear bases de usar y tirar). `TEST_DB=base` en la línea de comandos de make (o `--db base` al script) elige otra base; el nombre se valida con `^[a-z][a-z0-9_]{0,62}$`. Las comprobaciones de `make seed` siembran la base de la prueba (`make seed SEED_DB=…`) y al final se comprueba que la `engine_address` de la base de desarrollo no cambió.
- `make test-roles` (`roles_test.sh`): propietario y los dos roles sobre `cdda_test`.
- `make backup` / `make restore-test`: `pg_dump` / `pg_restore` como propietario dentro del contenedor (nunca los roles); `make test-backup` igual, sobre `cdda_test`.
- `make test`: `cdda_gateway` (sistema bajo prueba) + propietario (fixtures) sobre `cdda_test`.
- `make e2e`: el gateway real (rol `cdda_gateway`) por HTTP sobre la base de desarrollo `cdda`; `psql` como propietario solo para leer ids, el volcado de comprobación y la limpieza.

## Copias de seguridad y restauración (I3)

Una copia que no se puede restaurar no vale nada: por eso `make backup` va acompañado de `make restore-test`, que restaura de verdad el volcado y lo compara con el **manifiesto** que `make backup` calculó en la **misma instantánea** que el volcado (Task 4b). Así la comparación es válida aunque el gateway o el motor escriban en `cdda` mientras tanto.

Cada copia son hasta tres archivos con la misma marca UTC:

| Archivo | Lo escribe | Contenido |
|---|---|---|
| `cdda-<ts>.dump` | `make backup` | `pg_dump -Fc --snapshot=<id>` |
| `cdda-<ts>.manifest` | `make backup` | recuentos y hashes por tabla, hashes del catálogo, valores de las secuencias y sha256 del volcado (ver «Formato del manifiesto») |
| `cdda-<ts>.dump.verified` | `make restore-test`, **solo** con `RESTORE OK` | `<sha256 del volcado>  cdda-<ts>.dump` y `<sha256 del manifiesto>  cdda-<ts>.manifest` (formato de `sha256sum`); lo exige la guarda de `migrate-down` |

```sh
make -C infra backup                          # volcado de cdda + rotación (conserva 7)
make -C infra restore-test                    # restaura el más reciente en una base temporal, compara y la borra
make -C infra backup BACKUP_KEEP=14           # conserva 14 en lugar de 7
make -C infra restore-test BACKUP_FILE=backups/cdda-20261122T101500Z.dump   # un volcado concreto
make -C infra test-backup                     # prueba automática (contra cdda_test); BACKUP_TEST_SELFCHECK=1 para la autoverificación
```

### `make backup`

- **Qué**: `pg_dump -Fc` (formato personalizado de PostgreSQL, comprimido) de la base de desarrollo `cdda`: esquema, datos, la versión de `schema_migrations` y los `GRANT` a `cdda_gateway` y `cdda_engine`. No incluye los roles ni sus contraseñas (son globales del clúster: los recrea `make roles` desde `infra/.env`), ni Redis (solo caché y límites), ni el mundo del motor (ver abajo).
- **Dónde**: `infra/backups/cdda-<AAAAMMDDTHHMMSSZ>.dump`, marca de tiempo en **UTC** (p. ej. `cdda-20261122T101500Z.dump`). `infra/backups/` está en `.gitignore`: los volcados contienen los hashes de las contraseñas de las cuentas y nunca se suben al repositorio.
- **Cómo (instantánea)**: el script abre **una sola sesión `psql`** como el **propietario** (`POSTGRES_USER`) por el socket local del contenedor: un coproceso de bash sobre un único `docker compose exec -T postgres sh -c 'psql …'`, sin credenciales en la línea de comandos (`application_name = cdda_backup`). En ella hace `BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY` y `SELECT pg_export_snapshot()`, calcula el manifiesto **dentro de esa transacción** y, **con la sesión todavía abierta**, ejecuta `pg_dump -Fc --snapshot=<id>` (otro `docker compose exec`, también como propietario). Volcado y manifiesto describen así **el mismo estado**. Después relee las secuencias, hace `COMMIT` y cierra la sesión. Cada consulta se sigue de un `\echo` de un centinela para saber dónde acaba su respuesta; el stderr de `psql` va unido a su salida dentro del contenedor, así un error se muestra. Cada consulta se envía terminada en `;`: sin él, `psql` deja la consulta en su búfer y ejecuta antes el `\echo`. Los avisos del servidor (`WARNING:`, `NOTICE:`…) de una consulta que sí termina van a stderr y no se mezclan con los datos. Nada de `$$` en el SQL ni sustituciones de procesos en el camino de la sesión (probado en Git Bash/MSYS2).
- **Esperas de bloqueo acotadas**: la sesión de la instantánea conserva sus `ACCESS SHARE` hasta el `COMMIT`. Si un DDL (`ACCESS EXCLUSIVE`: `ALTER TABLE`, una migración) llega después de la sesión y antes que `pg_dump`, el DDL espera a la sesión, `pg_dump` espera detrás del DDL y la sesión espera al script. PostgreSQL no lo detecta como interbloqueo, y las consultas del gateway y del motor se encolarían detrás del DDL. Por eso `pg_dump` lleva `--lock-wait-timeout` y la sesión `SET LOCAL lock_timeout`, los dos con **60 s** por defecto (4.º argumento de `backup.sh`, entre 1000 y 600000 ms; las pruebas usan 3000). Al vencer, `pg_dump` falla («pg_dump falló … si un DDL esperaba un bloqueo …»), el `trap` cierra la sesión (`ROLLBACK`), el DDL sigue y no queda ningún archivo. Hay que repetir la copia. `test-backup` lo prueba con un `LOCK TABLE … ACCESS EXCLUSIVE` encolado en una base de usar y tirar. Ojo: esto acota los bloqueos de **tablas**; un DDL directo sobre una **secuencia** aún puede dejar la copia esperando sin cota (ver «Riesgos conocidos» (4)).
- **Escritura atómica**: el volcado va a un temporal oculto **en el mismo directorio** (`.cdda-<ts>.dump.tmp-<pid>`) y el manifiesto a `.cdda-<ts>.manifest.tmp-<pid>`. Solo se publican si `pg_dump` terminó con código 0, el archivo no está vacío y empieza por la cabecera `PGDMP` y el manifiesto está completo. Se publican con `mv -n` (nunca pisa nada) y se comprueba después que el temporal ya no está. Primero se publica el manifiesto y luego el volcado: **el volcado es el punto de confirmación**. Si algo falla (también con Ctrl+C o `kill`), el `trap` borra los temporales y un manifiesto ya publicado cuyo volcado no llegó a publicarse. Si la señal llega justo después de publicar el volcado, el manifiesto se conserva. El comando sale entonces con código 1 («…: no se ha creado ningún volcado»). Un volcado a medias nunca tiene el nombre `cdda-*.dump`: ni abre la guarda de `migrate-down` ni lo elige `restore-test`.
- **Temporales huérfanos** (un `SIGKILL` no pasa por el `trap`): al empezar, `make backup` busca en el directorio los nombres **exactos** `.cdda-<ts>.{dump,manifest,dump.verified}.tmp-<pid>`. Los de **más de 60 min** los borra con un `AVISO`; los recientes solo los avisa (puede haber otra copia en curso). Cualquier otro nombre parecido no se toca. Para medir la edad se usan un glob de bash y `date -r` en lugar de `find`: bajo el `make` de MSYS2 el `find.exe` de Windows puede ir delante en el `PATH`.
- **Permisos**: el script hace `umask 077` **antes** de crear el directorio (`700` en Linux) y los archivos, y `chmod 600` sobre el volcado, el manifiesto y el `.verified` (solo el usuario). En Linux o en un sistema de archivos con modos POSIX se aplica tal cual y `test-backup` exige `600`. **En Git Bash sobre NTFS (montaje `noacl`) `chmod` no tiene efecto** y `stat` muestra `644`: la protección real allí es la ACL heredada del directorio del proyecto, que en esta máquina solo da acceso al usuario, a `SYSTEM` y a `Administradores`. `test-backup` lo detecta con una sonda (`INFO backup_mode_600_not_enforceable`) y entonces solo comprueba que el script pide `umask 077` y `chmod 600`.
- **Rotación**: tras cada volcado correcto se conservan los **7 más recientes** (por la marca UTC del nombre) y se borran los demás. Solo cuentan archivos regulares con el nombre **exacto** `cdda-AAAAMMDDTHHMMSSZ.dump`: cualquier otro archivo del directorio (`notas.txt`, `cdda-keep.dump.bak`, `cdda-viejo.dump`, `aaa.dump`, temporales) **nunca** se borra. `BACKUP_KEEP=N` (entero de 1 a 365) cambia cuántos se conservan. Además:
  - la **copia recién creada nunca se borra**, aunque otras tengan marcas posteriores (reloj atrasado o copias traídas de otro equipo). Ocupa una de las `N` plazas y las otras `N-1` son las más recientes de las demás;
  - la **copia verificada más reciente** (la que tiene `.dump.verified`, la única que abre la guarda de `migrate-down`) tampoco sale nunca. Si está entre las `N`, ocupa su plaza; si no, se conserva además de las `N` (con `BACKUP_KEEP=1` pueden quedar 2);
  - cada volcado borrado se lleva sus **compañeros** `cdda-<ts>.manifest` y `cdda-<ts>.dump.verified`;
  - los compañeros **huérfanos** con nombre exacto (sin su volcado, p. ej. si alguien borró el volcado a mano) se borran si tienen más de 2 min. Los más recientes solo se avisan: el manifiesto de otra copia en curso se publica unos microsegundos antes que su volcado.
- Dos volcados en el mismo segundo: el segundo se niega (no sobrescribe al primero). Si los dos pasan la comprobación inicial a la vez, `mv -n` y la comprobación posterior hacen que el segundo falle sin pisar nada.
- Variables (todas **solo en la línea de comandos de make**; exportadas en el entorno se ignoran, como `CONFIRM`): `BACKUP_DIR` (ruta **relativa a `infra/`**, letras, dígitos, `.`, `_`, `-`, `/`, sin `..` ni ruta absoluta; por defecto `backups`; la misma regla y el mismo directorio que usa la guarda de `migrate-down`), `BACKUP_KEEP` (1-365, por defecto 7), `BACKUP_FILE` (solo `restore-test`; ruta relativa a `infra/` terminada en `.dump`, mismas reglas). Un valor no válido se rechaza con código 2 y «No se ha tocado nada». `make backup` y `make restore-test` tienen el prerrequisito `env-passwords` (compose exige `GATEWAY_DB_PASSWORD` en `infra/.env`).
- Directamente: `bash infra/db/backup.sh backup [base] [dir] [keep] [espera_bloqueos_ms]`, `rotate [dir] [keep]`, `restore-test [base] [dir] [archivo]` (base por defecto `cdda`, validada con `^[a-z][a-z0-9_]{0,62}$`).

### `make restore-test`

Restaura el volcado más reciente de `BACKUP_DIR` (o `BACKUP_FILE`) en una base **temporal** `cdda_restore_check_<hex>` y la compara con **el manifiesto del volcado**, no con la base viva. La base temporal se crea sin acceso para `PUBLIC` y se **borra siempre** al terminar (`trap` de salida: también si la restauración o la comparación fallan o con Ctrl+C); si no se pudiera borrar, el comando falla y dice cómo borrarla a mano. Nunca escribe en `cdda` ni en `cdda_test` (ni siquiera los lee: todo lo que compara viene del manifiesto).

1. Lo primero, se **anula** un `.verified` anterior del mismo volcado: solo cuenta el resultado de esta ejecución, aunque falle enseguida.
2. El archivo debe existir, no estar vacío y empezar por `PGDMP` (si no, se niega sin crear la base).
3. Debe existir su manifiesto `<nombre>.manifest` (para `x.dump`, `x.manifest`), con cabecera, línea final `end`, `dump <nombre del volcado>` igual al volcado y `database` igual a la base indicada (por defecto `cdda`). **Un volcado anterior a la Task 4b, sin manifiesto, falla con un mensaje claro** («falta el manifiesto …: haga make backup de nuevo»). No hay vuelta a la comparación con la base viva: con escrituras concurrentes daría diferencias falsas. El sha256 del manifiesto se calcula **antes** de cargarlo y se vuelve a comprobar antes de escribir el `.verified`: el `.verified` certifica exactamente el manifiesto comparado.
4. El sha256 del volcado (calculado en el anfitrión) debe ser igual al `dump_sha256` del manifiesto. Si no, el volcado cambió o se truncó después de la copia (o el manifiesto es de otro volcado), y se niega **sin restaurar**.
5. `pg_restore --exit-on-error --single-transaction` como propietario: un volcado truncado o corrupto hace fallar la restauración (código ≠ 0, «pg_restore falló … NO se puede restaurar»).
6. Calcula sobre la copia restaurada lo mismo que el manifiesto, con **el mismo SQL**, y compara:
   - el **mismo conjunto de tablas** de `public` (y que estén las 7 del esquema: `accounts`, `sessions`, `worlds`, `world_clock`, `characters`, `audit_log`, `schema_migrations`);
   - de **cada tabla**: número de filas y un **hash del contenido**: `md5` de cada fila como texto (`(t.*)::text`) y `md5` de esa lista ordenada por bytes. La lista intermedia ocupa unos 33 bytes por fila. El tope de PostgreSQL de 1 GB por valor no desaparece, pero se desplaza a unos **32 millones de filas por tabla**, frente a una tabla de 1 GB de texto con el método anterior. Si se supera, la consulta da error y `make backup` falla cerrado, sin publicar nada. Una fila cambiada con el mismo número de filas se detecta («filas iguales, contenido distinto»);
   - la versión de `schema_migrations`;
   - restricciones (número de `CHECK` y hash de las definiciones de todas las restricciones), índices (número y hash de las definiciones) y columnas (nombres, tipos, nulabilidad, valores por defecto);
   - los roles `cdda_gateway` y `cdda_engine` deben existir en los dos clústeres; si falta alguno, los permisos no se pueden comprobar y eso cuenta como **DIFERENCIA**: no se escribe `.verified`. Con los dos roles se comparan las ACL efectivas de tablas, columnas y esquema `public`, y `has_table_privilege`/`has_column_privilege` (`cdda_gateway` lee pero no inserta personajes, `cdda_engine` actualiza `characters.data` pero no `characters.account_id` y no lee `password_hash`);
   - **secuencias** (`last_value`, `is_called` de cada secuencia de `public`, hoy `audit_log_id_seq`): el valor restaurado debe caer dentro del intervalo `[antes, después]` del manifiesto (ver abajo). Un volcado que perdiera `SEQUENCE SET` restauraría las mismas filas, pero la secuencia volvería a empezar y los siguientes `INSERT` colisionarían: da «DIFERENCIA secuencia …».
7. Imprime `RESTORE OK` solo si todo coincide, y entonces escribe `cdda-<ts>.dump.verified` (temporal + `mv`, modo 600) con el sha256 del volcado (recalculado: si cambió durante la prueba, falla) y del manifiesto. Si algo no coincide, imprime `DIFERENCIA …` por cada discrepancia, sale con código 1 y **no** escribe `.verified`.

**Escrituras concurrentes**: como volcado y manifiesto salen de la misma instantánea, `make backup` y `make restore-test` dan `RESTORE OK` aunque el gateway o el motor escriban durante la copia y entre la copia y la prueba. `test-backup` lo comprueba con un escritor que inserta en `audit_log` cada 20 ms durante las dos operaciones. Con la comparación antigua contra la base viva, esa misma prueba fallaría: la prueba demuestra que la base viva ya no coincide con el manifiesto.

**Secuencias y la instantánea**: las secuencias **no son transaccionales**: `pg_dump` lee su valor actual, no el de la instantánea. Por eso `make backup` las lee **antes** y **después** de `pg_dump` y el manifiesto guarda ese intervalo. Con la base en reposo, los dos extremos son iguales y la comparación es exacta.

Qué **no** prueba: la restauración en **otro** clúster o con otra versión de PostgreSQL; Redis ni el mundo del motor; el rendimiento de una restauración grande; que el manifiesto no se haya **fabricado** a la vez que el volcado (el manifiesto no va firmado: protege contra errores y truncados, no contra alguien con acceso de escritura al directorio de copias).

#### Formato del manifiesto

Texto, una clave por línea (LF), modo 600:

```
# cdda-backup-manifest v1
dump cdda-20261125T101500Z.dump
database cdda
created 2026-11-25T10:15:00Z
snapshot 00000004-0000005F-1
tables accounts audit_log characters schema_migrations sessions world_clock worlds
table accounts <filas> <md5>
…                                   (una línea "table" por tabla de public)
migrations 4/false
constraints <num. CHECK> <md5>
indexes <num.> <md5>
columns <md5>
roles 2
acl <md5>                           (solo si existen cdda_gateway y cdda_engine)
privs true,false,true,false,false
seqs audit_log_id_seq
seq public.audit_log_id_seq <last_value antes> <is_called antes> <last_value después> <is_called después>
dump_sha256 <sha256 del volcado>
end
```

La línea final `end` marca un manifiesto completo. `restore-test` ignora las líneas informativas (`created`, `snapshot`).

**Restaurar en otro clúster (roles y ACL)**: el volcado contiene `GRANT … TO cdda_gateway / cdda_engine`. En el mismo clúster (lo que hace `restore-test`) los roles existen y todo va bien. En un clúster nuevo esos `GRANT` fallan si los roles no existen: crear antes los roles (`make roles`, con las contraseñas de `infra/.env`) o restaurar sin permisos y aplicarlos después:

```sh
# en un clúster nuevo, con la base de destino ya creada (vacía) y como el propietario:
docker compose exec -T postgres sh -c 'pg_restore --exit-on-error --single-transaction --no-acl -U "$POSTGRES_USER" -d cdda' < infra/backups/cdda-20261122T101500Z.dump
make -C infra roles     # vuelve a conceder los permisos de roles.sql
```

`--no-owner` hace falta además si el propietario del clúster nuevo no se llama igual que `POSTGRES_USER`.

### Guarda de `migrate-down` y volcados reales

Solo un volcado de `make backup` **seguido de un `make restore-test` con `RESTORE OK`** cumple lo que exige la guarda de `make migrate-down … FORCE_WITH_BACKUP=yes`: nombre `cdda-*.dump`, cabecera `PGDMP`, no vacío, menos de 1 hora, su manifiesto y su `.verified` con los sha256 que la guarda recalcula. `test-backup` lo comprueba con un volcado real contra una base de usar y tirar `cdda_scratch_<hex>` con un personaje (nunca un `migrate-down` real). La guarda acepta el volcado verificado. Lo rechaza, con el motivo, sin `.verified`, con el `.verified` de otro volcado o con un contenido falso, con el volcado truncado después de verificarlo, sin manifiesto, con el manifiesto cambiado y cuando la fecha del volcado se pone 2 h atrás. El volcado truncado después de verificarlo es justo el caso que antes abría la guarda: `pg_restore -l` no lo detectaría, porque el formato personalizado escrito a stdout pone el índice primero y sin desplazamientos.

### Mundo del motor (pendiente de I4)

Hoy el único estado persistente del servidor es PostgreSQL. Cuando en I4 el motor tenga un volumen de mundo, la copia completa será el volcado **más** un `tar` del volumen tomado a la vez (con el motor parado o en pausa de guardado, para que mundo y personajes sean coherentes). Referencia, **no implementado todavía**:

```sh
# I4: <volumen> = el volumen del mundo del motor; <dir> = directorio de destino en el host
docker run --rm -v <volumen>:/data:ro -v <dir>:/out alpine tar czf /out/world-<AAAAMMDDTHHMMSSZ>.tar.gz -C /data .
```

### `backup_test.sh`

`infra/db/tests/backup_test.sh` (o `make test-backup`, que antes hace `migrate-test`) corre contra `cdda_test`: crea como propietario una cuenta, un mundo (`bt-<hex>-w`), su reloj, un personaje y una línea de auditoría de usar y tirar, y usa un directorio propio `infra/.test-backups-<hex>/` (git-ignorado, borrado en el `trap` también con Ctrl+C). **Nunca escribe en `infra/backups/`** (al final comprueba que su contenido no cambió). Comprueba:

1. `backup`: un volcado y un manifiesto con nombre exacto y la misma marca, cabecera `PGDMP`, sin temporales, sin `.verified` todavía, sin la contraseña del propietario en la salida (y el script nunca usa `POSTGRES_PASSWORD`), permisos `600` (o la sonda en Git Bash), `umask 077` antes de `mkdir`. Contenido del manifiesto, con la base en reposo: cabecera, `end`, `dump`, `database`, `snapshot`, `dump_sha256` igual al sha256 del anfitrión. Recuento **y hash** de las 7 tablas iguales a los de la base viva (misma fórmula), migraciones, catálogo, `roles 2`, y el valor de `audit_log_id_seq` igual al vivo en los dos extremos;
2. `restore-test`: `RESTORE OK` «comparado con su manifiesto», las 7 tablas, el personaje de la prueba, migraciones, restricciones e índices, permisos, secuencia; ninguna base `cdda_restore_check_*` queda; `.verified` escrito con el sha256 exacto del volcado y del manifiesto (modo 600); también con `BACKUP_FILE`;
3. **escrituras concurrentes**: un escritor inserta en `audit_log` cada 20 ms (una sola sesión con `COMMIT` en cada vuelta, `application_name` propio, parado con `pg_terminate_backend`). Se comprueba que hubo escrituras durante el `backup` y durante el `restore-test`, y que `restore-test` da `RESTORE OK` y escribe `.verified`. El manifiesto es un **prefijo coherente** de `audit_log`: las primeras `n` filas por id dan exactamente su recuento y su hash. Control negativo: la base viva **ya no** coincide con el manifiesto, así que la comparación antigua habría fallado. Además, max(id) de la instantánea ≤ valor «antes» ≤ valor «después» de la secuencia;
4. volcado truncado: con su manifiesto se niega por sha256 **sin crear la base**; con el sha ajustado, `pg_restore` falla y la base temporal se borra; en ningún caso hay `.verified`. Un archivo sin cabecera, un volcado sin manifiesto («falta el manifiesto»), un manifiesto sin `end`, de otro volcado o de otra base: se niegan con su mensaje;
5. manifiesto **alterado**, un caso por cada comparación: recuento, hash con el mismo recuento, cota inferior y cota **superior** de la secuencia, migraciones, restricciones, índices, columnas, ACL, privilegios, conjunto de tablas, conjunto de secuencias y `roles 0` (permisos no comprobables). Cada uno da su `DIFERENCIA` concreta, sin `RESTORE OK`, sin `.verified` y con la base temporal borrada. Un fallo **anula** el `.verified` de un `RESTORE OK` anterior del mismo volcado, también cuando falla enseguida por un manifiesto inválido;
6. **pérdida de secuencias**: un volcado hecho con `--exclude-table-data=public.audit_log_id_seq` (comprobado: sin `SEQUENCE SET`), con su sha en el manifiesto, restaura las mismas filas pero da «DIFERENCIA secuencia public.audit_log_id_seq» y no escribe `.verified`; el volcado auténtico de la misma copia da `RESTORE OK`;
7. rotación: 9 volcados con sus compañeros + archivos ajenos + compañeros huérfanos (uno viejo, uno reciente) → quedan los 7 más nuevos con sus compañeros, los de los borrados desaparecen, el huérfano viejo se borra y el reciente se avisa, y los ajenos no se tocan. Un `backup` en ese directorio también rota. **Reloj atrasado**: 3 copias con marca de 2099 y `BACKUP_KEEP=3` → la copia nueva y su manifiesto se conservan y sale la más vieja con el suyo. **Copia verificada**: con `BACKUP_KEEP=1`, la verificada más vieja se conserva junto a la más nueva, también tras un `backup`;
8. argumentos no válidos (base `x;drop` o con mayúsculas, `BACKUP_DIR` con `..`, absoluto o con espacios, `BACKUP_KEEP` 0, texto o 366, `BACKUP_FILE` con `..` o absoluto, espera de bloqueos de texto o demasiado corta, modo desconocido): código 2, mensaje concreto y nada escrito;
9. fallos: base inexistente; **`docker` falso** delante en el `PATH` que deja pasar todo salvo `pg_dump`, para el que imprime una cabecera `PGDMP` válida y sale con 1 → «pg_dump falló (código 1)» y nada en el directorio. Copia **matada** a medias con `TERM` (sin archivos finales, temporales borrados por el `trap`) y con `KILL` (sin archivos finales; la siguiente copia avisa de sus temporales). En los dos casos se exige que no quede ninguna sesión `cdda_backup`/`pg_dump` en la base. Temporales huérfanos: los exactos de más de 60 min se borran con aviso, los recientes se avisan y los parecidos no se tocan. **DDL encolado**: en una base de usar y tirar con el esquema de `cdda_test`, una sesión espera (sondeo de 10 ms en `pg_locks`) a que la sesión de la copia tenga su `ACCESS SHARE` sobre `characters` y pide `LOCK TABLE … ACCESS EXCLUSIVE`. Con una espera de 3 s, la copia **falla** («pg_dump falló … bloqueo») en unos segundos, el DDL termina, no queda ninguna sesión de la copia ni ningún archivo. La prueba espera como mucho 45 s: si la copia sigue esperando, da FAIL y la desbloquea terminando el DDL (nunca se cuelga);
10. guarda (base de usar y tirar con un personaje): parte de un conjunto válido (volcado real, manifiesto con `database` de la base de la guarda y `created` de ahora, `.verified` recalculado con el formato de `restore-test`) y rompe una sola regla por caso. Acepta el volcado verificado. Niega sin `.verified`, con el de otro volcado, con contenido falso, truncado después de verificar, sin manifiesto, con el manifiesto cambiado, con el volcado 2 h atrás o 2 h en el futuro, con contenido sin `PGDMP` pero firmado, con el manifiesto de otra base, con `created` de hace 2 h o futuro, y sin `FORCE_WITH_BACKUP`; cada negativa con su motivo. En `schema_test.sh`, cada volcado falso de la guarda (1 byte, texto, cabecera cortada, vacío, viejo, futuro, nombre erróneo) lleva también un manifiesto y un `.verified` válidos.

Al empezar informa (`INFO`, sin borrar) de bases `cdda_restore_check_%` y `cdda_scratch_%` y de directorios `.test-backups-*` de ejecuciones anteriores (un `SIGKILL` no pasa por el `trap`; se borran a mano). Cada negativa exige el código de salida y el mensaje concretos y tiene su control positivo. `make test-backup BACKUP_TEST_SELFCHECK=1` (en la línea de comandos de make: bajo el `make` de MSYS2 la variable de entorno no llega al script) exige además que el comprobador rechace un mensaje falso y el código de salida invertido en cada caso, y que los comprobadores de cabecera, nombre, restos y rotación rechacen entradas malas.

Sabotajes comprobados en la Task 4 (cada uno hacía fallar la comprobación indicada): comparar solo el número de filas y no el hash; renombrar sin validar el código de salida y la cabecera; rotar por `*.dump` en lugar del nombre exacto; quitar el `DROP` de la base temporal del `trap`; excluir `characters` del volcado.

Sabotajes de la Task 4b (cada uno aplicado sobre una copia limpia y revertido con `cmp` y sha256 idénticos):

| Sabotaje | Grupo que falla |
|---|---|
| `restore-test` compara otra vez con la base **viva** en lugar del manifiesto | `restore_ok_with_concurrent_writes`, `concurrent_verified_written` (y los de manifiesto alterado) |
| `pg_dump` **sin** `--snapshot` (volcado y manifiesto de instantáneas distintas) | `restore_ok_with_concurrent_writes`, `concurrent_verified_written` |
| `.verified` escrito aunque haya `DIFERENCIA` | `manifest_*_tampered_no_verified`, `restore_failure_invalidates_previous_verified`, `restore_sequence_loss_no_verified` |
| la guarda ignora manifiesto y `.verified` | `guard_refuses_missing_verified`, `…_verified_of_other_dump`, `…_wrong_verified_content`, `…_truncated_after_verify`, `…_missing_manifest`, `…_modified_manifest` |
| la rotación no protege la copia nueva | `rotate_never_deletes_new_copy`, `rotate_clock_back_keeps_3_and_drops_oldest_with_manifest` |

**Riesgos conocidos**: (1) entre la publicación del manifiesto y la del volcado hay una ventana de microsegundos. Un `SIGKILL` justo ahí deja un manifiesto sin volcado: no abre nada (`restore-test` y la guarda parten del volcado) y la siguiente rotación lo borra pasados 2 min. (2) Los modos `600`/`700` no se aplican en Git Bash sobre NTFS (montaje `noacl`); allí protege la ACL heredada del directorio. (3) El intervalo de las secuencias supone secuencias **ascendentes** (las de `serial`/`bigserial`). (4) **DDL concurrente**: un DDL que pida `ACCESS EXCLUSIVE` mientras la sesión de la instantánea está abierta espera a que termine la copia. Si además llega antes de que `pg_dump` tome sus bloqueos, la copia **falla** a los 60 s (`--lock-wait-timeout` / `lock_timeout`) en lugar de colgarse, y el DDL sigue. **Excepción (no se promete que nunca se cuelgue)**: `--lock-wait-timeout` solo acota los bloqueos **iniciales de tablas** que toma `pg_dump`; un DDL **directo sobre una secuencia** (p. ej. `ALTER SEQUENCE audit_log_id_seq …`) en ese momento puede dejar la copia esperando **sin cota**. Si una copia no termina, cancelarla (Ctrl+C o `pg_terminate_backend` de la sesión `cdda_backup`/`pg_dump`) y repetirla. Durante esa espera el DDL, y las consultas encoladas detrás de él, se retrasan hasta 60 s: conviene no hacer copias durante una migración. Un cambio del conjunto de secuencias durante la copia también la hace fallar. Los hashes del catálogo usan funciones (`pg_get_constraintdef`) que leen el catálogo actual, no la instantánea. (5) Un `SIGKILL` deja temporales: se avisan y se borran pasados 60 min. (6) El tope de 1 GB por valor se alcanza hacia los 32 millones de filas en una tabla; entonces la copia falla cerrada. (7) Mientras `pg_dump` está en primer plano, bash aplaza el `trap` de un `TERM` hasta que `pg_dump` termina (normalmente, la espera de bloqueos más el tiempo del volcado; sin cota en el caso de la secuencia de (4)).

## El motor y PostgreSQL (I3)

El servidor dedicado (`cataclysm-server`) habla con PostgreSQL por `libpq` desde el módulo `src/server_db.h/.cpp`. Todo va detrás de la opción CMake `DB`: sin ella el servidor y el juego son exactamente los de antes.

### Opción CMake `DB`

- `DB` está **apagada por defecto**. `-DDB=ON` exige `-DNET=ON` (si no, CMake se para con «DB=ON requires NET=ON»).
- Afecta **solo** al objetivo `cataclysm-server`: añade los archivos de `SERVER_DB_SOURCES` (`src/server_db.cpp`, `src/server_ticket.cpp`, `src/server_character_spike.cpp`, `src/server_characters.cpp`, `src/server_characters_selftest.cpp`, `src/server_db_writer.cpp`) a sus fuentes, la definición `CATA_SERVER_DB` y las bibliotecas `libpq` y `OpenSSL::Crypto`, todo `PRIVATE`. No hay ninguna definición global: la biblioteca de objetos del motor (`cataclysm-common`) y el cliente (`cataclysm`) no se recompilan ni enlazan `libpq`. `server_db.cpp` y `server_ticket.cpp` están excluidos de las fuentes del motor aunque el `GLOB` de `src/*.cpp` los encuentre.
- `libpq` se busca con `pkg-config libpq` (el paquete de MSYS2 trae `libpq.pc`) y `find_path`/`find_library`, también en `$MSYSTEM_PREFIX` y `C:/msys64/ucrt64`. El motor se enlaza en estático (`DYNAMIC_LINKING=OFF`, `-static`), pero `libpq` se enlaza con su **biblioteca de importación** (`libpq.dll.a`), así que **`cataclysm-server.exe` con `DB=ON` necesita `libpq.dll`** (y las DLL de las que depende: OpenSSL, libintl…) al ejecutarse: están en `C:\msys64\ucrt64\bin`, que debe estar en el `PATH` (en la shell de MSYS2 UCRT64 ya lo está). Motivo: la `libpq.a` estática de MSYS2 trae su propia emulación de pthreads (`pthread-win32.c`), que choca con winpthread (`std::thread`) al enlazar («multiple definition of `pthread_mutex_lock`»); además su lista estática de `libpq.pc` está incompleta (faltan `pgcommon_shlib` y `libiconv`) y pondría un `-lzstd` del sistema delante del `zstd` propio del motor (`src/third-party`). `OpenSSL::Crypto` sí va en estático (`libcrypto.a`); lo usa la verificación del ticket (`server_ticket`). `libpq.dll` lleva su propia copia de OpenSSL: nunca se pasan objetos de OpenSSL a través de esa frontera.
- Con `DB=OFF`, `--db-selftest`, `--ticket-selftest` y `--characters-selftest` no existen (el servidor los rechaza como argumentos desconocidos, código 2) y el binario no contiene `libpq` ni OpenSSL.

Paquetes (MSYS2 UCRT64), una vez:

```sh
export PATH=/c/msys64/usr/bin:/c/msys64/ucrt64/bin:$PATH MSYSTEM=UCRT64
pacman -S --needed mingw-w64-ucrt-x86_64-postgresql    # libpq (cabeceras, libpq.dll, libpq.pc); probado con 18.6
# OpenSSL 3 (mingw-w64-ucrt-x86_64-openssl) ya viene con la cadena de herramientas; probado con 3.6.2
```

Compilar (solo `-j1` en esta máquina; medir antes la memoria libre, con menos de ~3 GB el sistema mata la compilación):

```sh
export PATH=/c/msys64/ucrt64/bin:$PATH MSYSTEM=UCRT64 MSYSTEM_PREFIX=C:/msys64/ucrt64
cmake -S . -B build-client -DNET=ON -DDB=ON        # conserva el resto de opciones de la caché
cmake --build build-client --target cataclysm-server -j1
```

Activar `DB` en un directorio ya compilado solo recompila los objetos propios del servidor (`server_main`, `messages`, `server_db`; más `version.cpp`, que se regenera siempre) y vuelve a enlazar; `ninja -C build-client -n cataclysm-server` lo muestra antes de compilar. Volver a `-DDB=OFF` quita `server_db.cpp`, la definición y las bibliotecas del objetivo.

### `server_db`

- `server_db::connect(conninfo, err)`: cadena `postgresql://…` o `clave=valor`. Siempre añade (y prevalecen sobre la cadena; `server_db::fixed_connection_options()`) `connect_timeout=5` (segundos por host), `application_name=cataclysm-server`, `options=-c statement_timeout=5000` (toda consulta se cancela a los 5 s con SQLSTATE `57014`), `client_encoding=UTF8` y keepalives TCP `keepalives=1`, `keepalives_idle=5`, `keepalives_interval=2`, `keepalives_count=3` (en Linux además `tcp_user_timeout=10000`). `statement_timeout` lo aplica el **servidor**; los keepalives solo detectan un par TCP que deja de responder (≈ 11 s teóricos) y **no** cubren el caso real de I3: con `docker pause` detrás del proxy de puertos de Docker Desktop el par TCP sigue vivo y PostgreSQL no contesta. Eso lo cubre el **plazo del cliente** (I4, Task 3, abajo).
- **Plazos en el cliente (I4, Task 3)**: la conexión es **no bloqueante** y `server_db` espera sobre el socket con plazo (`poll` en Linux, `select` de Winsock en Windows: `WSAPoll` no avisa de un `connect` fallido):
  - `connect`/`ensure_connected`: `PQconnectStartParams` + `PQconnectPoll` con un plazo **total** de `connect_timeout_s` = 5 s (todos los hosts juntos; la clave `connect_timeout` de `libpq` solo la usa `PQconnectdb` y es por host). Solo la resolución del nombre (`getaddrinfo`, dentro de `libpq`) queda fuera del plazo: la acota el resolvedor del sistema.
  - `query`/`ping`: `PQsendQueryParams` + `PQflush`/`PQconsumeInput`/`PQisBusy`/`PQgetResult` (hasta `NULL`) con un plazo **total** por consulta `query_deadline()` = **8 s** por defecto (`set_query_deadline`, opción `query_deadline_ms`; mayor que `statement_timeout` = 5 s, así una sentencia lenta sigue acabando en `57014` del servidor y la conexión sigue). Al vencer: error **sin SQLSTATE** (transitorio para `classify`; los consumidores no cambian), mensaje «plazo de consulta vencido: la base de datos no respondió en 8000 ms (envío|respuesta); conexión cerrada», y la conexión se **cierra** (`PQfinish`, que en modo no bloqueante nunca espera en el socket): **nunca se reutiliza**; la siguiente `ensure_connected` abre otra (con su intervalo mínimo). Cualquier otro fallo del lado del cliente a mitad de consulta también la cierra.
  - **Sin `PQcancel`** (decisión): cancelar abre otra conexión al mismo servidor congelado y `PQcancel` bloquea sin plazo propio (antes de `libpq` 17); además no deshace una sentencia ya ejecutada. Cerrar la conexión basta.
  - **Resultado desconocido**: una sentencia **enviada entera** antes de la congelación puede ejecutarse al descongelar (el servidor lee el mensaje, ejecuta y confirma, y solo después ve el cierre). Para los guardados y `mark_dead` (UPDATE versionado) lo resuelven `save_was_applied`/`death_was_applied`; el reintento y la sentencia tardía nunca se aplican los dos (la versión lo impide). Una auditoría puede quedar duplicada (como con una conexión perdida); `update_clock` es monótono; `create_character` resuelve su `23505`. Una sentencia **cortada al enviarse** nunca se ejecuta (sin `Sync` el servidor no confirma la transacción implícita y la deshace al ver el cierre). Probado en `--characters-selftest` paso 17 con una fila bloqueada: el save abandonado **se aplica** al liberar el bloqueo y el reintento lo resuelve con `save_was_applied`.
- **Regla de hilos y bloqueo**: `server_db` **no es seguro entre hilos** (una instancia por hilo) y todas sus llamadas bloquean, ahora con cota **aunque la base esté congelada**: `connect`/`ensure_connected` ≤ 5 s, `query`/`ping` ≤ 8 s. **Nunca** se llaman desde el hilo del tick. Relación con los keepalives: para una consulta en curso el plazo de 8 s llega antes que los keepalives (≈ 11 s en Linux) o `tcp_user_timeout` (10 s, Linux); estos siguen como segunda red para conexiones ociosas.
- Los `NOTICE`/`WARNING` del servidor no se vuelcan a stderr con su texto (podría llevar datos): una línea `[server_db] aviso de PostgreSQL: <severidad> <SQLSTATE> (texto omitido)`.
- Solo consultas parametrizadas: `query(sql, params)` usa `PQsendQueryParams` (valores como `$1…$n`, `std::nullopt` = `NULL`) y devuelve `db_result` con `ok`, `sqlstate` (`PG_DIAG_SQLSTATE`), `error` (mensaje principal), columnas y filas en texto; el `PGresult` se libera siempre (RAII). Ninguna excepción sale del módulo: `bool` + `err` o `db_result`.
- **Nunca** imprime ni devuelve la cadena de conexión ni la contraseña: la cadena se analiza primero con `PQconninfoParse` y, si no es válida, el error es genérico («cadena de conexión inválida (no se muestra)», porque los mensajes de análisis de `libpq` citan trozos de la cadena); en los errores de conexión se borra la contraseña si apareciera y se deja solo la primera línea (`libpq` sí puede nombrar el host y el puerto).
- `ensure_connected(err)`: sin coste si la conexión está viva; si no, **un** intento de conexión **nueva** (misma cadena y claves, con el plazo total de 5 s; ya no `PQreset`, cuya reconexión bloqueante solo la acotaba `libpq` por host y que no sirve si la conexión ya se cerró por un plazo vencido), y nunca dos intentos con menos de `reconnect_interval()` de separación (2 s por defecto): una base caída no se martillea en cada tick. Para poder reconectar, `server_db` guarda su copia de la cadena de conexión (como hacía `libpq`; nunca se imprime y se pone a cero en el destructor). Ojo: un servidor muerto solo se nota cuando falla una consulta.
- `--db-deadline-selftest` (binario `DB=ON`; **sin base de datos** ni `DATABASE_URL`, sin arrancar el motor; ≈ 45 s): servidores PostgreSQL **de juguete** en `127.0.0.1` (protocolo 3.0 mínimo, autenticación `trust`) que se congelan en el punto elegido, con temporizador por paso y `RESULT: PASS|FAIL`. Pasos: (1) control positivo: respuesta a 1 s con plazo de 1,5 s → ok; (2) servidor mudo con el plazo **por defecto**: vuelve a los ≈ 8 s (ni antes ni después de 8 s + 2 s), sin SQLSTATE, `classify` transitorio, conexión cerrada (el servidor ve el cierre) y no reutilizada; (3) `ensure_connected` abre otra conexión respetando el intervalo mínimo; (4) respuesta a medias y silencio; (5) servidor que deja de leer + parámetro de 32 MiB: el **envío** se abandona en el plazo (sin `Sync` en el servidor); (6) `connect` acotado (backlog sin `accept`, acepta y calla, `AuthenticationOk` a medias) a los ≈ 5 s; (7) reconexión acotada; (8) 5 rondas sin fugas de descriptores/handles ni hilos; (9) el **`db_writer` real** contra un servidor congelado: aviso transitorio a los ≈ 8 s, al descongelar escribe lo encolado (evento `recovered`), `stop(true, 1000)` con un trabajo en curso vuelve en ≈ 8 s con `lost=1`; (10) opcional (`DEADLINE_LIVE=1` + `DATABASE_URL`): PostgreSQL **real** congelado, lo maneja `infra/engine-deadline-freeze.sh` (`make -C infra engine-deadline-freeze VIA=red|anfitrion|windows`: `docker pause` del postgres de `cdda-infra` con `unpause` en el `trap`, solo `select 1` en `cdda_test`). Forma parte de `make -C infra engine-linux-selftests`.
- Sin estado global: cada `server_db` es dueño de su conexión.

### `--db-selftest` y `infra/engine-env.sh`

El servidor lee `DATABASE_URL` (y `TICKET_SECRET`, con `read_ticket_secret_from_env`; el servidor con `--db` lo usará desde la Task 10) **del entorno**, nunca de la línea de comandos. `infra/engine-env.sh` construye la cadena del rol del motor desde `infra/.env` y ejecuta **un** comando hijo con ella en su entorno, sin imprimirla:

```sh
bash infra/engine-env.sh --db cdda_test -- ./build-client/src/cataclysm-server.exe --db-selftest
bash infra/engine-env.sh --db cdda_test --port 1 -- ./build-client/src/cataclysm-server.exe --db-selftest   # fallo rápido
```

- `DATABASE_URL = postgresql://cdda_engine:<ENGINE_DB_PASSWORD>@127.0.0.1:<PG_PORT>/<base>?sslmode=disable`: TCP al puerto que compose publica solo en el bucle local (5433), autenticación scram. `--db` es obligatorio (`^[a-z][a-z0-9_]{0,62}$`; `cdda_test` para las pruebas, `cdda` para el servidor real); `--port` cambia el puerto (por defecto `PG_PORT` de `infra/.env`, o 5433).
- Exige que `ENGINE_DB_PASSWORD` exista y sea alfanumérica (la genera `make roles`; si no, «ENGINE_DB_PASSWORD falta …», código 2). `TICKET_SECRET` se exporta si está en `infra/.env`.
- El script no usa `set -x`, no imprime nada en una ejecución correcta y la contraseña no aparece en ninguna línea de comandos (`exec` del comando hijo con las variables exportadas).
- Antepone `/c/msys64/ucrt64/bin` al `PATH` del hijo si no está ya (el servidor `DB=ON` necesita `libpq.dll`, `libcrypto-3-x64.dll`…). Los scripts de prueba que lancen el servidor `DB=ON` (Tasks 7-11) deben pasar por `infra/engine-env.sh` o anteponer ese directorio al `PATH`.

`--db-selftest` **no arranca el motor** (tarda unos 15-25 s; 5 del paso 7, 2 del paso 8 y 5 del paso 9), solo existe en un binario `DB=ON`, tiene un temporizador de seguridad por paso (si un paso se cuelga: `FAIL step N: WATCHDOG …`, código 3) y termina con `RESULT: PASS` (código 0) o `FAIL step N: <motivo>` + `RESULT: FAIL` (código 1). Sin `DATABASE_URL`: `FAIL step 0` con un mensaje que remite aquí. Pasos (contra `cdda_test` con el rol `cdda_engine`):

1. conecta y `select 1` devuelve `1`;
2. `current_user` es `cdda_engine` (falla si la cadena usa otro rol, p. ej. el propietario); `application_name` = `cataclysm-server` y `statement_timeout` = `5s` (los aplica `server_db`);
3. el rol no es superusuario ni puede crear roles o bases ni saltarse RLS (`pg_roles`);
4. `select … from sessions` falla con `42501` y la conexión sigue viva;
5. `select id, banned from accounts` funciona y `select password_hash from accounts` falla con `42501`;
6. `select $1::text` con `x'; drop table accounts; --` como **parámetro** devuelve el mismo texto (nada se ejecuta; `accounts` sigue legible) y `std::nullopt` llega como `NULL`;
7. `pg_sleep(8)` se cancela con `57014` a los ~5 s y la conexión sigue viva;
8. conectar a `127.0.0.1:1` (puerto cerrado, misma cadena) falla en menos de 10 s con un mensaje que no contiene ni la cadena ni la contraseña; una cadena con un escape `%` inválido junto a la contraseña da el error genérico sin repetirla;
9. límites del cliente: las claves `connect_timeout`, `client_encoding`, `keepalives*` (y `tcp_user_timeout` en Linux) están en la lista que `connect` pasa a `libpq` **y** son las efectivas de la conexión (`PQconninfo`); el servidor ve `client_encoding` `UTF8`; contra un servidor TCP de juguete en `127.0.0.1` que acepta la conexión y nunca responde (sin PostgreSQL), `connect` abandona a los ~5 s (debe ser < 7 s) en lugar de colgarse;
10. reconexión: una **segunda** conexión del mismo rol termina el backend de la primera (`pg_terminate_backend`, permitido sobre los backends del propio rol); `ping` falla, `ensure_connected` reconecta con otro backend y conserva `statement_timeout`; una segunda caída inmediata con un intervalo de 60 s se niega al instante («reconexión aplazada …», sin intentarlo) y con intervalo 0 vuelve a conectar.

Con la base inalcanzable (por ejemplo `--port 1`) el paso 1 falla en unos 2 s (Windows reintenta la conexión rechazada antes de rendirse) con «no conecta: connection to server at "127.0.0.1", port 1 failed: …» y `RESULT: FAIL`, sin la cadena ni la contraseña.

### Verificación del ticket en el motor (`server_ticket`)

`src/server_ticket.h/.cpp` (solo en `cataclysm-server` con `DB=ON`; excluido del `GLOB` del motor como `server_db.cpp`) es la réplica en C++ de `ticket.Verify` del gateway. **Imita el contrato de Go** (sección «Ticket de entrada» de arriba) y su oráculo es `infra/gateway/testdata/ticket_vectors.json`, que el motor **consume sin cambios** (nunca se edita a mano: lo genera Go).

- `ticket_error verify_ticket(secret, ticket, now_unix, want_world, ticket_payload &out)` devuelve `ticket_error::ok`, `malformed`, `bad_signature`, `expired` o `wrong_world` (`ticket_error_name()` da los mismos nombres cortos que `ticket.Reason` y que el campo `expect` de los vectores). `ticket_payload` = `acc`, `wld`, `chr` (`std::optional`, vacío si es `null`) y `exp` (`int64_t`). Con cualquier error `out` queda vacío.
- Orden y estrictitud, idénticos a Go: (1) longitud 1..1024 bytes (lo primero, antes de recorrer la cadena), exactamente un `.`, ambas partes no vacías y solo `[A-Za-z0-9_-]` → `malformed`; (2) secreto vacío, firma que no decodifica en base64url estricto o que no da 32 bytes, o distinta (`CRYPTO_memcmp`, tiempo constante) de `HMAC-SHA256(secret, payload_b64)` calculado con `HMAC()`/`EVP_sha256()` de OpenSSL **sobre el texto `payload_b64` recibido** → `bad_signature`; (3) solo entonces se decodifica el payload (base64url estricto) y se comprueba la gramática exacta con un analizador escrito a mano (equivalente a la expresión anclada de arriba; `exp` se acumula en `uint64_t` con 19 dígitos como máximo y se compara con `INT64_MAX`: nunca pasa por `double`) → `malformed`; (4) `now_unix >= exp` → `expired`; (5) `wld != want_world` (bytes exactos) → `wrong_world`.
- Base64url estricto propio: rechaza `=`, espacios, saltos de línea, `+` y `/`, longitud `% 4 == 1` y bits sobrantes del último carácter distintos de cero (como `base64.RawURLEncoding.Strict()` de Go).
- **El motor no debe añadir un `exp` máximo propio** (ni un margen): un `exp` lejano con firma válida se acepta por diseño (`valid_exp_int64_max`); la vida de 60 s es la política con la que el gateway emite. Un tope en el motor rompería la conformidad con los vectores.
- `read_ticket_secret_from_env(&err)`: lee `TICKET_SECRET` del entorno (los bytes tal cual, como el gateway) y lo devuelve si tiene al menos 32 bytes; si falta o es más corta devuelve una cadena vacía y un mensaje que nombra la variable **sin mostrar su valor**. **`TICKET_SECRET` debe ser ASCII**: en Windows `getenv` devuelve la variable en la página de códigos ANSI, así que un secreto con caracteres no ASCII no tendría los mismos bytes que en el gateway y **todo** ticket fallaría (cerrado, con `bad_signature`). El secreto nunca se registra ni aparece en un error. Lo usará el servidor con `--db` (Task 10); el autotest no lo usa (usa el secreto **solo de prueba** del archivo de vectores).
- Sin estado global compartido (solo un contador `thread_local` de recorridos que usa el autotest, sin efecto en el resultado); seguro para llamarlo desde varios hilos a la vez.

Autotest (no arranca el motor, no necesita base de datos ni red; menos de un segundo):

```sh
export PATH=/c/msys64/ucrt64/bin:$PATH    # DLL de libpq/OpenSSL del binario DB=ON
./build-client/src/cataclysm-server.exe --ticket-selftest                       # desde la raíz del repo (rutas relativas al directorio actual)
./build-client/src/cataclysm-server.exe --ticket-selftest --vectors /ruta/absoluta/ticket_vectors.json
```

- Carga el archivo con el lector JSON del motor (`TextJsonIn`/`TextJsonObject`; `exp` y `now` se leen como `int64_t` exactos), comprueba `format` = `cdda-join-ticket-v1`, `max_ticket_bytes` = 1024 y que `expect_values` solo trae nombres conocidos, ejecuta **todos** los casos con el `now` y el `secret` del archivo y exige el `expect` exacto y, en los casos `ok`, el `payload` exacto (incluido `exp` = `9223372036854775807`). Imprime `OK <caso>` o `FAIL <caso>: esperado X, obtenido Y` por caso y un recuento final.
- Falla si el archivo no se puede leer, trae menos de 55 casos, un nombre repetido o un `expect` desconocido.
- Casos propios del motor (57, prefijo `extra_`): el firmador de prueba coincide con el verificador (`ok` con `chr` y con `chr` null + `exp` int64 máximo), ticket válido rellenado hasta 1025 bytes, **rechazo por longitud sin recorrer la entrada** (prueba determinista: un contador interno de recorridos, `thread_local` y solo para el autotest, debe quedar en 0 con 1 MiB sin punto y con 1025 bytes, y moverse con un ticket normal como control; además una línea `INFO` con el tiempo de 1000 llamadas de 1 MiB, solo informativa y sin efecto en `RESULT`: es una prueba de humo del rechazo de entradas enormes), NUL incrustado (dentro del payload y justo detrás de un ticket válido: no se trunca como una cadena C), `exp` negativo (`malformed`), `exp` = 0 y `exp` = `now` (`expired`), `exp` = `now` + 1 (`ok`), secreto vacío (`bad_signature` con un ticket bien formado, como Go; `malformed` si la estructura ya falla), ticket vacío, `.` y `..`, firma válida sobre un payload fuera de la gramática (`malformed`: firma antes que gramática), firma mala sobre basura o sobre un payload indecodificable (`bad_signature`: el payload no se mira antes de la firma), firma de 31/33 bytes, caducado y de otro mundo (`expired`), solo de otro mundo, clave `exp` repetida y un byte tras la llave final. Y casos contra mutaciones de una línea que los 55 vectores no atrapan: `+` y `/` en cada parte (`malformed`); bits sobrantes no nulos con `len % 4 == 2` (4 bits) en un payload firmado (`malformed`, con su control canónico `ok`) y en una firma de 42 caracteres (`bad_signature`); `g` en un uuid y `0` en cada posición de guion (8, 13, 18, 23) de `acc` y de `wld` (`malformed`); `chr` en minúsculas con letras (`ok`), en MAYÚSCULAS y vacío (`malformed`); un bit cambiado en los bytes 0, 16 y 31 de la firma (`bad_signature`); maleabilidad de longitud de la firma: el MAC **válido** de 32 bytes recodificado da `ok` (control) y el mismo MAC con 1 o 3 bytes añadidos (codificación canónica) o con uno menos da `bad_signature` (solo la regla «exactamente 32 bytes» rechaza los más largos; sin ella habría varias cadenas válidas para el mismo payload firmado, lo que importa si se indexan tickets por su texto); `exp` = 2^64 + (`now` + 60) (`malformed`: un analizador `uint64` que diera la vuelta leería un `exp` válido); y una guarda de código fuente que lee `src/server_ticket.cpp` (relativo al directorio actual) y falla si aparece `memcmp(` sin `CRYPTO_`, `strcmp(`, `std::equal(` o `==` sobre `sig`/`mac`, o si la llamada `CRYPTO_memcmp( sig.data(), mac, sig_len )` no está exactamente una vez (limitación: es una búsqueda textual sobre el fuente en disco, no sobre el binario; el tiempo constante no se puede observar desde fuera). En todos los errores se comprueba además que `out` quedó vacío.
- Termina con `RESULT: PASS` (código 0) o `RESULT: FAIL` (código 1); un temporizador de seguridad de 60 s aborta con `RESULT: FAIL` (código 3) si algo se cuelga.

### Prueba de `jsonb` con un personaje real (`--character-jsonb-spike`, `make engine-spike`)

Puerta de la Task 7 de I3: decide cómo se guarda `characters.data` (resultado: **`jsonb`**, con condiciones: sanear NUL/UTF-8 del texto del jugador, sello `savegame_version` en columna propia, carga en el hilo del tick). Hallazgos completos, cifras, alcance y lo que deben hacer las Tasks 8-10 en [`docs/superpowers/specs/2026-11-22-infra-i3-jsonb-spike.md`](superpowers/specs/2026-11-22-infra-i3-jsonb-spike.md).

```sh
export PATH=$PATH:/c/msys64/usr/bin                 # make de MSYS2 al final del PATH
make -C infra engine-spike                          # 3-5 min (arranca el motor); RESULT: PASS
make -C infra engine-spike SPIKE_SABOTAGE=truncate  # sabotaje: debe terminar en RESULT: FAIL (también drop-skills)
```

- Necesita `build-client/src/cataclysm-server.exe` compilado con `DB=ON`, la pila arriba y `cdda_test` migrada (`make migrate-test`). Se ejecuta desde la raíz del repo (el motor necesita `data/`).
- `infra/engine-spike.sh` crea como propietario (psql dentro del contenedor) una cuenta desechable `spike_<hex>`, pasa su id y el de `valle-muerto` al servidor solo por el entorno del hijo (`SPIKE_ACCOUNT_ID`, `SPIKE_WORLD_ID`), lanza el servidor con `infra/engine-env.sh --db cdda_test` (rol `cdda_engine`) y un `--user-dir` nuevo `.spike-user-<hex>/`, y al salir (también con Ctrl+C) borra los personajes de la cuenta, la cuenta y el directorio y comprueba que no queda nada (`limpieza OK: characters=0/0 accounts=0`).
- Al empezar barre las cuentas obsoletas de ejecuciones matadas (`username like 'spike\_%' escape '\'`) y sus personajes, **solo en `cdda_test`**, e informa de cuántas filas borró. `bash infra/engine-spike.sh --sweep-only` hace solo ese barrido (sin arrancar el motor).
- Escribe en la tabla **real** `characters` de `cdda_test` (Ruling 11), nunca en `cdda`. No imprime secretos.

### Repositorio de personajes (`server_characters`) y escritor asíncrono (`server_db_writer`)

Task 8b de I3. Dos módulos nuevos, solo en `cataclysm-server` con `DB=ON` (en `SERVER_DB_SOURCES`, fuera del `GLOB` del motor, como `server_db.cpp`): `src/server_characters.h/.cpp` (repositorio: funciones SQL bloqueantes) y `src/server_db_writer.h/.cpp` (escritor asíncrono con su propio hilo). El autotest está en `src/server_characters_selftest.cpp`.

**Regla de hilos.** Las funciones del repositorio reciben el `server_db` **del llamador** (que pertenece a su hilo: un `server_db` por hilo) y **bloquean** (plazos de `server_db`). **El hilo del tick nunca toca la base**: solo encola en el escritor (`enqueue_*`, `register_character`) y recoge sus eventos (`poll_events()`, `stats()`), todo O(1) bajo un cerrojo corto y sin E/S. Las lecturas (admisión: `check_account`, `alive_character`, `create_character`) correrán en un hilo de BD propio de las Tasks 9/10, nunca en el tick; la deserialización del avatar sí va en el tick (Task 7).

#### API del repositorio

```cpp
bool world_id_by_slug( server_db &, const std::string &slug, std::string &world_id, std::string &err );
enum class account_state { ok, banned, missing, unavailable };
account_state check_account( server_db &, const std::string &acc, std::string &err );
struct stored_character { std::string id, name, data, status; int version;
                          std::optional<int> savegame_version; bool pos_known; int x, y, z; };
enum class repo_status { ok, not_found, conflict, transient_error, permanent_error };
struct repo_result { repo_status status; std::string sqlstate, error; bool unknown_class; };
repo_result alive_character( server_db &, acc, world, stored_character &out );
repo_result create_character( server_db &, acc, world, name, data, x, y, z,
                              std::optional<int> savegame_version,   // vacío = NULL (Task 9)
                              stored_character &out, bool &created );
repo_result save_character( server_db &, id, expected_version, data, x, y, z, savegame_version, int &new_version );
repo_result mark_dead( server_db &, id, expected_version, cause, int &new_version );
repo_result append_audit( server_db &, world, actor, event_type, payload_json );
repo_result update_clock( server_db &, world, int64_t turn, bool &applied );
error_class classify( const db_result &, bool *unknown = nullptr );   // transient | permanent
```

SQL exacto y por qué respeta los permisos del rol `cdda_engine` (Task 8a):

| Función | Sentencia | Permiso que usa |
|---|---|---|
| `world_id_by_slug` | `select id::text from worlds where slug = $1` (slug validado `^[a-z0-9-]{1,64}$`) | SELECT en `worlds` |
| `check_account` | `select id, banned from accounts where id = $1::uuid` (nunca `select *` ni `FOR SHARE/UPDATE`) | SELECT solo de `(id, banned)` |
| `alive_character` | `select id::text, name, data::text, status, version, savegame_version, pos_x, pos_y, pos_z from characters where account_id = $1::uuid and world_id = $2::uuid and status = 'alive'` | SELECT de tabla |
| `create_character` | `insert into characters (account_id, world_id, name, data, pos_x, pos_y, pos_z, saved_at, savegame_version) values ($1::uuid, $2::uuid, $3, $4::jsonb, $5::int, $6::int, $7::int, now(), $8::int) returning id::text, version` | INSERT solo de esas 9 columnas (`id`, `status`, `version`, `created_at` salen de sus valores por defecto); RETURNING por el SELECT |
| `save_character` | `update characters set data=$1::jsonb, pos_x=$2::int, pos_y=$3::int, pos_z=$4::int, savegame_version=$5::int, version=version+1, saved_at=now() where id=$6::uuid and version=$7::int and status='alive' returning version` | UPDATE de columnas permitidas; el WHERE solo lee |
| `mark_dead` | `update characters set status='dead', died_at=now(), death_cause=$2, version=version+1, saved_at=now() where id=$1::uuid and version=$3::int and status='alive' returning version` | ídem |
| `append_audit` | `insert into audit_log (world_id, actor, event_type, payload) values ($1::uuid, $2, $3, $4::jsonb)` | INSERT + secuencia (el rol **no** puede leer `audit_log`) |
| `update_clock` | `update world_clock set current_turn=$2::bigint, updated_at=now() where world_id=$1::uuid and current_turn <= $2::bigint` (+ `select 1 from world_clock where world_id = $1::uuid` solo si no tocó filas) | UPDATE de `(current_turn, updated_at)`; sin INSERT |

Reglas comunes: todo valor va como parámetro de `PQexecParams`; los UUID se validan como texto canónico en minúsculas **antes** de enviarlos; `data` y los `payload` van como `$n::jsonb`; un parámetro con un byte NUL se rechaza antes de enviar (`permanent_error` sin SQLSTATE: `libpq` lo cortaría en silencio); el nombre se valida (1-128 bytes, sin caracteres de control); `death_cause` y `actor` se sanean (controles → espacio; como mucho 256/128 bytes cortados en una frontera UTF-8); `event_type` debe cumplir `^[a-z0-9_.:-]{1,64}$`; `savegame_version > 0` (en `create_character` también puede ir vacío = NULL: el personaje nuevo de la admisión, Ruling 14). Cada escritura es **una** sentencia (su propia transacción).

Semántica:

- `create_character` con `23505` sobre `characters_one_alive_uidx` (otra llamada ganó la carrera, o la cuenta ya tiene un personaje vivo) **relee** el vivo y lo devuelve con `created=false`: los dos llamadores reciben el mismo `id`. Si al releer ya no hay vivo (el ganador murió entre medias) → `transient_error`. Cualquier otro `23505`/`23503` → `permanent_error`. La restricción se reconoce por `db_result.constraint` (`PG_DIAG_CONSTRAINT_NAME`, campo añadido a `server_db` en esta tarea), no por el texto del mensaje.
- `save_character` y `mark_dead` con cero filas (versión distinta, personaje muerto o inexistente) → `conflict`: **nunca** se sobrescribe; decide el llamador. Un guardado tardío de un muerto (con su versión actual) también es `conflict` gracias a `and status='alive'`.
- `update_clock`: el reloj nunca retrocede. `ok` + `applied=true` si avanzó (o era el mismo turno); `ok` + `applied=false` si la fila tiene un turno posterior (inofensivo; se distingue con el segundo SELECT); `permanent_error` si el mundo no tiene fila de reloj (el rol no puede crearla).
- `check_account`: `missing` si no existe (o el id no es un UUID canónico); `unavailable` si la consulta no se pudo ejecutar (base caída o cualquier error SQL, con el SQLSTATE en `err`). La admisión **falla cerrada** con todo lo que no sea `ok`.
- `alive_character`: `pos_known=false` (y `x/y/z` a 0) si alguna `pos_*` es NULL; `savegame_version` vacío si la fila es anterior a la migración 000004 (reglas de la Task 7 para NULL: las aplica la Task 10).

#### Clasificación de errores (`classify`)

| SQLSTATE | Clase | Ejemplos |
|---|---|---|
| vacío con `ok=false` (fallo del cliente) | transitorio | conexión perdida, sin conexión, «reconexión aplazada», memoria de `libpq` |
| `08` excepción de conexión | transitorio | `08006`, `08001` |
| `57` intervención del operador | transitorio | `57014` (statement_timeout), `57P01` (backend terminado) |
| `53` recursos insuficientes | transitorio | `53300` |
| `40` rollback de transacción | transitorio | `40001`, `40P01` |
| `55` objeto en estado no válido | transitorio | `55P03` (lock no disponible) |
| `58` error del sistema | transitorio | `58030` |
| `25006` transacción de solo lectura | transitorio | conectado a una réplica tras un failover |
| `22` excepción de datos | **permanente** | `22P02`, `22P05` (`\u0000` en jsonb), `22021` (UTF-8 inválido) |
| `23` violación de integridad | **permanente** | `23505` (salvo la carrera manejada antes), `23503`, `23514` |
| `42` sintaxis o acceso | **permanente** | `42501`, `42P01` |
| cualquier otra (`0A`, `25`, `28`, `XX`, `P0`…) | **permanente** y marcada como **desconocida** | el escritor lo dice a gritos en su línea de error |

Los errores permanentes **nunca** se reintentan.

#### Escritor asíncrono (`db_writer`)

- **Regla de hilos (vinculante para las Tasks 9/10)**: el **tick solo encola y sondea** (`enqueue_*`, `register_character`, `forget_character`, `poll_events()`, `stats()`: O(1) bajo un cerrojo corto, sin E/S ni `libpq`); las **lecturas de admisión** (`check_account`, `alive_character`, `create_character`) corren en un **hilo de BD** propio con su `server_db`; el resultado vuelve al tick, que hace la **`deserialize`** del avatar **en el hilo del tick** (toca globales del motor sin sincronizar; Task 7).
- **Hilos**: un hilo trabajador por escritor, que crea **su propio** `server_db` dentro de ese hilo (conecta nada más arrancar y pone `application_name` = `options.application_name`, por defecto `cataclysm-server-writer`, tras cada (re)conexión, para encontrarlo en `pg_stat_activity`). En cuanto conecta, sobrescribe **su** copia de la cadena de conexión (mejor esfuerzo: quedan la del llamador, la copia del argumento de `std::thread` y la de `libpq`, que `PQreset` necesita). Una cola FIFO protegida por un mutex y una variable de condición.
- **API** (todas no bloqueantes): `start(conninfo, options, err)`, `register_character(id, version)` (versión esperada leída de la fila; llamarlo con el escritor ocioso para ese personaje: un re-registro con un guardado en vuelo descarta el incremento de ese guardado y el siguiente da conflicto, seguro pero ruidoso), `forget_character(id)` (libera la entrada; `false` si el personaje tiene trabajos pendientes o en vuelo), `enqueue_save(id, data, x, y, z, savegame_version)`, `enqueue_mark_dead(id, cause)`, `enqueue_audit(world, actor, event, payload)`, `enqueue_clock(world, turn)`, `poll_events()`, `stats()` (cola, en curso, completados, autorresueltos, fusionados, `dropped_overflow`, reintentos, atascados, fallos permanentes, conflictos, omitidos, errores del hilo, descartados por excepción (`lost_worker_error`), perdidos al parar (`lost_on_stop`), `events_dropped`, avisos, clase y SQLSTATE del último error, conectado y pid del backend; sin secretos), `pending()` (vista de la cola, para pruebas) y `stop(drain, timeout_ms)`.
- **Fusión**: mientras el trabajo pendiente más nuevo de un personaje sea un guardado, otro guardado sustituye su contenido en el sitio: solo se escribe la instantánea más nueva. Nunca se salta un `mark_dead` intermedio; tras encolar un `mark_dead` se rechazan más guardados de ese personaje. El reloj se fusiona por mundo (turno mayor).
- **Tope** (`max_queue`, 1000 por defecto): con la cola llena se descarta la auditoría/reloj **más antigua** (`dropped_overflow`); si no queda ninguna, se descarta la auditoría/reloj entrante. Los guardados y `mark_dead` **nunca** se descartan por el tope (por personaje hay pendientes, como mucho, un guardado más y un `mark_dead`).
- **Orden**: los trabajos de un mismo personaje se escriben en el orden en que se encolaron (también cuando un trabajo atascado pasa al final: se mueve con los posteriores de su personaje). Las auditorías conservan su orden salvo que una se atasque.
- **Fallo transitorio sin SQLSTATE** (sin conexión: nada puede avanzar): el trabajo se queda en la **cabeza** y se reintenta con espera exponencial (`retry_min`..`retry_max`, 500 ms..10 s por defecto); la reconexión usa la limitación de `ensure_connected` (intervalo = `retry_min`) y «reconexión aplazada» es un fallo transitorio más (la espera evita el bucle en vacío). Si mientras tanto llegó un guardado más nuevo del mismo personaje, el fallido se descarta por superado (guardando sus datos por si llegó a aplicarse: ver «resultado desconocido»).
- **Fallo transitorio con SQLSTATE** (el servidor responde: `57014`, `55P03`, `53xxx`, `40001`…): igual, pero tras `stall_after` (5) fallos **seguidos del mismo trabajo** se emite **una vez** el evento `stalled` (trabajo, personaje, SQLSTATE) y el trabajo pasa **detrás** del resto de la cola (con los posteriores de su personaje, en orden) con su propia espera: los demás personajes, auditorías y relojes siguen avanzando. Un crecimiento sostenido de `retries`/`stalled` en `stats()` es una señal de salud.
- **Superado en vuelo**: si el tick vuelve a guardar a un personaje mientras su trabajo está en vuelo y ese trabajo falla de forma transitoria, el guardado nuevo hereda su estado de fallo (racha, `stalled` ya emitido, espera propia y «falló de forma transitoria»): un personaje que se guarda en cada ventana de vuelo sigue atascándose UNA vez y quedándose detrás, en vez de reiniciar la racha y bloquear la cabeza de la cola. Mientras haya un trabajo atascado, el éxito de los demás no emite `recovered` (los fallos eran suyos).
- **Fallo permanente**: el trabajo se descarta, se encola un evento `permanent_failure` y la cola sigue (el personaje **no** se bloquea). Un `mark_dead` que falla de forma permanente deja que el tick lo vuelva a encolar (el personaje no queda «ni guardable ni muerto»).
- **Conflicto de versión**: evento `conflict` y el escritor **deja de guardar** ese personaje hasta que se vuelva a registrar; **cada trabajo de ese personaje que se salte después** produce un evento `skipped` (trabajo + personaje) para que el tick relea la fila, registre y **reencole** (sobre todo una muerte: un `mark_dead` saltado se puede volver a encolar tras registrar).
- **Resultado desconocido (autorresuelto)**: si la conexión cae después de que el servidor aplicara un guardado pero antes de la respuesta, el reintento encuentra la versión ya incrementada. Entonces el escritor lee `select version, (data = $1::jsonb) from characters where id = $2::uuid and status = 'alive'` (el rol `cdda_engine` tiene SELECT de las columnas `id`, `version`, `data` y `status` que usa): si la fila está en la versión esperada + 1 con **esos** datos, el intento anterior sí se aplicó y cuenta como escrito (`stats().auto_resolved`, sin conflicto); si un guardado más nuevo había sustituido al fallido, se comprueban los datos del fallido y, si se aplicó, el nuevo se escribe encima (versión + 2). Para `mark_dead`: versión esperada + 1 y `status='dead'`. Si no coincide, es un conflicto real.
- **Excepciones en el hilo trabajador** (falta de memoria, un callback de log que lanza): **nunca** terminan el proceso. Una excepción mientras corre un trabajo descarta **ese** trabajo (se cuenta en `stats().lost_worker_error`; `lost_on_stop` y el `lost` de `stop()` solo cuentan lo que quedaba pendiente al parar) con un evento `worker_error` (trabajo, personaje, mensaje sin secretos) y el escritor **sigue** con el siguiente; un callback de log que lanza produce un evento `worker_error` y no afecta a nada más; como red de seguridad, una excepción con el cerrojo tomado detiene el hilo limpiamente con un evento (y el resto se cuenta como perdido).
- **Eventos** (`poll_events()`, para el tick; los produce el hilo trabajador; sondearlos cada pocos ticks): `{kind, job, character_id, sqlstate, message}` con `kind` = `conflict`, `permanent_failure`, `recovered` (la base volvió tras fallos transitorios), `skipped`, `stalled` o `worker_error`. Se guardan como mucho `max_events` (1000); los más antiguos se descartan y se cuentan en `events_dropped`.
- **Avisos**: como mucho una línea cada `warn_interval` (10 s) para fallos transitorios y otra para permanentes, con contadores, SQLSTATE y el mensaje principal (sin datos, sin la cadena de conexión ni la contraseña; `libpq` puede nombrar host y puerto), una línea **sin límite** la primera vez que aparece cada SQLSTATE desconocido (conjunto acotado a 64), una por cada trabajo atascado y una al recuperarse. Por defecto a stderr con el prefijo `[db-writer]` (o a `options.log`, llamado en el hilo trabajador sin el cerrojo).
- **Apagado**: `stop(false, …)` termina tras el trabajo en curso y todo lo pendiente se pierde; `stop(true, T)` sigue escribiendo hasta vaciar la cola o agotar el plazo: con la base arriba lo escribe todo; con la base caída vuelve al agotarse el plazo y devuelve cuántos trabajos se **perdieron** (y lo registra). El plazo se comprueba **solo entre trabajos**: hay que presupuestar **T + ≈ 16 s** en el peor caso (el trabajo en curso puede estar conectando, `connect_timeout` = 5 s **por dirección**, y `localhost` puede probar `::1` y `127.0.0.1`; o ejecutando hasta dos sentencias, como `update_clock`, cada una acotada por `statement_timeout` + la ventana de keepalive). Ese presupuesto vale si la base contesta o la conexión da error; con una base **congelada** (I4, Task 3) el trabajo en curso acaba en su primera consulta (plazo del cliente de 8 s) o en una reconexión fallida (5 s): **T + 8 s** (techo T + 13 s; ver «Apagado y cota de pérdida»). La conexión (5 s) es ahora un plazo **total**, no por dirección. `stop` se llama desde un solo hilo (el dueño); el destructor hace `stop(false)`. Orden de apagado para la Task 10: dejar de admitir, encolar los guardados finales y luego `stop(true, T)` fuera del tick, registrando `lost`.
- **Riesgos conocidos (para la Task 10)**:
  - `stop()` (y el destructor) **puede esperar la llamada a la base en curso** (cota de arriba, también con la base congelada desde la I4). No llamarlo desde el tick salvo en el apagado.
  - Una **contraseña errónea** (o cualquier fallo de autenticación) en `DATABASE_URL` cuenta como **transitoria** (la conexión falla sin SQLSTATE): el escritor reintenta para siempre con espera y un aviso cada 10 s, sin escribir nada. Distinguirla exige diseño en `server_db::connect` (`PQconnectionNeedsPassword`/`PQconnectionUsedPassword` o el texto del error): queda como riesgo; el aviso periódico la hace visible.
  - Una **auditoría reintentada tras un resultado desconocido puede DUPLICARSE**: si la conexión cae después de que el servidor insertara la fila, el reintento inserta otra (no hay clave de idempotencia). Es aceptable para un registro de auditoría; la verificación «sin duplicados» de `make engine-characters` solo cubre el camino feliz.
  - La autorresolución recuerda **un solo** intento anterior: con S1 fallado y fusionado en S2, si S2 vuelve a fallar y llega S3, el reintento ya no comprueba los datos de S1; y si el guardado escrito «encima» pierde a su vez la respuesta, el siguiente reintento encuentra la versión esperada + 2 y no coincide ninguna comprobación. Ambos casos **fallan seguros** como un conflicto espurio (evento `conflict`: el tick relee la fila y vuelve a registrar); no se sobrescribe nada.
  - Excepciones no ligadas a un trabajo (red de seguridad externa): el escritor se detiene limpiamente con un evento; lo pendiente se cuenta como perdido.
  - No hay tope de tamaño para `data` (un guardado enorme puede dar `57014` y atascarse: lo cubre `stalled`).
  - Un `make engine-characters` matado con SIGKILL deja el reloj de `valle-muerto` adelantado en `cdda_test` (el barrido inicial no lo restaura y la siguiente ejecución lo toma como valor de partida).
- **Gancho de pruebas** `options.fault_injector` (vacío en producción): inyecta en un trabajo un fallo transitorio antes, un «resultado desconocido» después de aplicarlo o una excepción; solo lo usa `--characters-selftest`.


#### `--characters-selftest` y `make engine-characters`

```sh
export PATH=$PATH:/c/msys64/usr/bin           # make de MSYS2 al final del PATH
make -C infra engine-characters               # ~1 min; no arranca el motor
bash infra/engine-characters.sh --sweep-only  # solo el barrido de obsoletas
```

- Necesita `build-client/src/cataclysm-server.exe` con `DB=ON`, la pila arriba y `cdda_test` migrada (versión 4). Se ejecuta desde la raíz del repo; pasa por `infra/engine-env.sh` (rol `cdda_engine`).
- (I4) `ENGINE_LINUX_IMAGE=cdda-engine:selftest` (también en `engine-admission.sh` y `engine-persistence.sh`) ejecuta el autotest en la imagen Linux (stage `selftest` de `docker/engine.Dockerfile`) dentro de la red de compose (`postgres:5432`) en lugar del `.exe`; la cadena de conexión y las variables `*TEST_*` pasan solo por el entorno (`docker run -e NOMBRE`). En `engine-persistence.sh` el `--user-dir` queda dentro del contenedor.
- `infra/engine-characters.sh`, como propietario (psql dentro del contenedor), barre al empezar las cuentas `chartest\_%` (LIKE con `_` escapado), sus personajes y las filas de auditoría `chartest-%` de ejecuciones matadas, **solo en `cdda_test`**; crea 4 cuentas desechables y una baneada, anota el `current_turn` de `valle-muerto` y exporta **solo al hijo** `CHARTEST_ACCOUNT_IDS` (las 4 normales, separadas por comas), `CHARTEST_BANNED_ACCOUNT_ID`, `CHARTEST_WORLD_ID` y `CHARTEST_TOKEN`. Si el autotest da `RESULT: PASS`, **verifica** las filas de `audit_log` del actor `chartest-<token>` contra la línea `AUDIT-EXPECT` (mismos `event_type`, en orden de `id`, sin duplicados ni pérdidas: el rol del motor no puede leer `audit_log`). Al salir (también con Ctrl+C) borra personajes, auditoría y cuentas, restaura `world_clock` y comprueba que no queda nada (`limpieza OK: characters=0 accounts=0 audit_log=0 …`). No imprime secretos. El autotest no borra nada por sí mismo.
- El autotest se niega a correr salvo con `current_database() = 'cdda_test'` y el rol `cdda_engine` sin superusuario; tiene un temporizador de seguridad por paso y termina con `RESULT: PASS|FAIL`. Pasos: (1) crear y releer igual; (2) carrera: 20 rondas de dos hilos (cada uno con su `server_db`) creando a la vez para la misma cuenta → una fila, el mismo `id`, exactamente un `created=true` (la cuenta se reutiliza marcando muerto el personaje de cada ronda); (3) guardado con versión correcta (+1, `saved_at`, datos), con versión vieja (`conflict`, fila intacta), de un id inexistente y de un muerto con su versión actual (`conflict`); (4) `mark_dead` (versión vieja → `conflict`; correcta → muerto con `died_at`/`death_cause` saneada; luego `not_found` y se crea otro con otro `id`); (5) `check_account` ok/banned/missing y `world_id_by_slug`; (6) `\u0000` → `22P05` permanente y fila intacta, NUL crudo rechazado antes de enviar, y por el escritor: ese trabajo se descarta con evento y los siguientes se escriben; (7) permisos reales (un INSERT que nombra `status` y un UPDATE de `name` dan `42501`; `audit_log` no legible), `update_clock` no retrocede y sin fila de reloj → permanente, `append_audit`; (8) base caída (puerto cerrado `127.0.0.1:1`): 2000 guardados de 3 personajes + 500 auditorías con `max_queue=100` → cola ≤ 100, solo el guardado más nuevo de cada uno, desbordamiento contado, ≤ 2 líneas de aviso en ~12 s, `check_account` → `unavailable`, `stop(false)` rápido y `stop(true, 2000)` ≈ 2 s con los perdidos; (9) recuperación: se termina el backend del escritor (encontrado por su `application_name` en `pg_stat_activity`) desde otra conexión del mismo rol y se encolan trabajos al instante → reconecta con espera, todo llega en orden y una sola vez (guardado y luego `mark_dead`); (10) `stop(true)` con la base arriba lo escribe todo; (11) tabla de `classify`; (12) 300 guardados seguidos y `stop(true)`: queda el último; (13) excepciones en el hilo trabajador (una inyectada en un trabajo y un callback de log que siempre lanza): eventos `worker_error`, el proceso sigue y los trabajos siguientes se escriben; (14) resultado desconocido: un UPDATE aplicado con la respuesta «perdida» se autorresuelve sin conflicto (+1 exacto), también si un guardado más nuevo lo sustituyó (+2), mientras que un conflicto real (otro escritor cambió la fila) sigue siendo `conflict`, y el `mark_dead` saltado tras él da un evento `skipped` y se puede reencolar tras registrar; (15) un fallo transitorio persistente con SQLSTATE (`57014` inyectado) en un personaje: evento `stalled` una vez, los demás trabajos avanzan y, al retirar el fallo, se aplica; también con un guardado nuevo de ese personaje encolado desde dentro de CADA vuelo (la racha se conserva: un solo `stalled`, y al final se aplica el último guardado), y la fusión por reinserción con autorresolución (guardado aplicado con la respuesta perdida y superado en vuelo: +2 con el nuevo, sin conflicto); (16) `events_dropped`, `forget_character`, `sanitize_text` y una causa de muerte con UTF-8 inválido; (17) (I4) plazo de consulta: con la fila bloqueada por otra sesión (`select … for update` en una transacción abierta) y un plazo de 1 s, el save vence (transitorio, sin SQLSTATE, conexión cerrada); al liberar el bloqueo el servidor **aplica** el save abandonado (versión 0 → 1) y el reintento reconecta, da `conflict` y `save_was_applied` lo resuelve como aplicado (con otros datos: no aplicado); (18) limpieza y verificación de auditoría por el envoltorio. En el paso 8 se comprueba además que las auditorías que quedan en cola son **exactamente** las 97 más recientes (`{"k":404}`..`{"k":500}`) y que `forget_character` se niega con trabajos pendientes; la tabla del paso 11 incluye `25006` (transitorio).

### Admisión por ticket: protocolo, `NetServer` en modo ticket y puerta de admisión (Task 9)

Archivos (todos solo del servidor; ninguna cabecera del motor cambia): `src/net_protocol_ticket.h` (mensajes nuevos; `src/net_protocol.h`, que incluye el `main.cpp` del juego, **no se toca**), `src/net_server.h/.cpp` (modo ticket), `src/server_admission.h/.cpp` (puerta de admisión), `src/net_ticket_client.h/.cpp` (cliente de prueba; base del `cataclysm-probe` de la Task 11; `net_client.*` no se toca) y `src/server_admission_selftest.cpp`. Los `.cpp` nuevos van en `SERVER_DB_SOURCES` (solo `DB=ON`).

#### Protocolo en el cable

Estructuras empaquetadas (`#pragma pack(1)`), orden de bytes nativo (little endian), como los mensajes de siempre. El receptor comprueba que la longitud del paquete es **exactamente** `sizeof` de la estructura antes de leerla.

| Mensaje | Tipo | Sentido | Tamaño | Campos |
|---|---|---|---|---|
| `NetHandshakeTicket` | 6 (`NET_MSG_HANDSHAKE_TICKET`) | cliente → servidor | 1034 bytes | `NetHeader` (5) + `protocol_version` (u32, = `NET_PROTOCOL_VERSION_TICKET` = 2) + `ticket[1025]` (terminado en NUL, 1024 bytes como mucho) |
| `NetHandshakeTicketAck` | 7 (`NET_MSG_HANDSHAKE_TICKET_ACK`) | servidor → cliente | 75 bytes | `NetHeader` + `accepted` (u8) + `reject_code` (`NetReject`, u8) + `player_id` (u32, el id de cliente si se admite) + `reject_reason[64]` (texto fijo del código) |

- El ack propio no modifica el `NetHandshakeAck` legacy (74 bytes, Ruling 5).
- El campo `ticket` **nunca** se trata como cadena C: el servidor busca el NUL con `memchr` dentro de los 1025 bytes y, si no lo hay, rechaza `ticket_malformed`.
- El mismo ack sirve de **aviso antes de desconectar**: con `reject_code = replaced` cuando entra una conexión más nueva de la misma cuenta (el mensaje legacy `DISCONNECT` = 4 no tiene estructura ni motivo). La desconexión ENet que sigue lleva el código como dato.
- `reject_reason` sale siempre de una tabla de textos fijos (`net_reject_reason_text`, todos < 64 bytes): ningún dato de ejecución (SQL, cadena de conexión, ticket) llega al cliente. El detalle va **solo** al log del servidor.

| `NetReject` | Valor | Significado |
|---|---|---|
| `none` | 0 | admitido |
| `version` | 1 | `protocol_version` ≠ 2 (el handshake legacy en modo ticket recibe un ack **legacy** con `accepted=0`) |
| `ticket_malformed` | 2 | tamaño de marco distinto de 1034, campo sin NUL, estructura o payload del ticket inválidos |
| `ticket_signature` | 3 | firma inválida, **o** ticket bien firmado de una cuenta que la base no conoce (elección: el cliente ve «ticket no válido»; el log dice «cuenta inexistente») |
| `ticket_expired` | 4 | `now >= exp` |
| `ticket_world` | 5 | el ticket es de otro mundo |
| `banned` | 6 | `accounts.banned = true` (se re-comprueba en **cada** admisión) |
| `unavailable` | 7 | BD caída o fallando (falla **cerrada**), hilo de admisión caído, servidor parando, plazo de admisión agotado |
| `server_full` | 8 | cola de admisión llena |
| `replaced` | 9 | aviso: otra conexión más nueva de la misma cuenta fue admitida |

#### `NetServer` en modo ticket

- `set_ticket_mode(true)` (lo llama `admission_gate::start`). **Por defecto está apagado y el camino legacy no cambia**: en `handle_event` el modo ticket es una rama nueva al principio de `RECEIVE` (`if( ticket_mode_ ) { … break; }`); el código legacy de debajo es el mismo texto de antes y solo corre con el modo apagado. `start()` gana un tercer parámetro opcional `bind_ip` (por defecto `nullptr` = todas las interfaces, como siempre; las pruebas usan `127.0.0.1` y el puerto 0 = efímero, con `bound_port()`).
- Con el modo ticket: un `HANDSHAKE` legacy se contesta **una vez** con un `NetHandshakeAck` legacy (`accepted=0`, «ticket handshake required (protocol 2)»), **nunca** autentica, no se entrega a `on_message` y la conexión se cierra (`disconnect_client`, dato 1); los mensajes de un cliente no autenticado (o que se está cerrando) **no** se entregan a `on_message`, salvo `NET_MSG_HANDSHAKE_TICKET` y `PING` (el `PING` se sigue contestando con `PONG`); se cuentan en `ticket_mode_stats()` (`legacy_handshakes_rejected`, `unauthenticated_dropped`).
- Nuevos: `set_client_authenticated(id, bool)`, `is_client_authenticated(id)`, `has_client(id)` y `disconnect_client(id, motivo)`: desconexión **ordenada** con `enet_peer_disconnect_later` (los paquetes ya en cola, como el ack o el aviso `replaced`, salen antes; `enet_peer_disconnect` los descartaría porque vacía las colas); el cliente queda como `closing` (sin autenticar, sin entregar nada) hasta el evento de desconexión, que llama a `on_disconnect` como siempre.
- `drop_client(id, motivo)`: cierre **inmediato** (`enet_peer_disconnect_now`; nada en cola se entrega): quita la entrada y llama a `on_disconnect` desde la propia llamada (ENet no emite evento). `set_peer_reserve(n)`: el host se crea con `max_clients + n` pares (por defecto 0, igual que antes). `active_peer_count()`: pares ENet en uso.
- `NetClientInfo` gana `closing`; solo `net_server.cpp` y `server_main.cpp` incluyen `net_server.h` (por eso editarla solo recompila `net_server.cpp` de la biblioteca del motor y `server_main.cpp`).

#### Flujo de admisión (`admission_gate`)

1. **Hilo del tick** (`on_net_message`, desde el callback de `NetServer`): tamaño de marco exacto → copia acotada del ticket (NUL obligatorio dentro del campo) → versión → `verify_ticket` (pura, sin BD, con `now` = reloj de pared `std::time`, inyectable) → un ticket que falla se **rechaza al momento** con su código exacto, **sin encolar y sin tocar la base** (un atacante sin ticket válido no puede costar consultas). Se registra el margen `exp - now`: con un ticket expirado se recupera el `exp` firmado (re-verificación pura con reloj ilimitado) y el log dice `exp - now = -N s`; un ticket aceptado con margen < 5 s o > 65 s produce un `AVISO desfase de reloj` (host frente a la VM de Docker). El texto del ticket nunca se registra ni entra en la cola (el hilo de trabajo recibe solo el payload verificado) y su copia se borra tras verificarlo.
2. **Cola acotada**: 64 peticiones esperando (sin contar la que está en curso); con la cola llena, `server_full` al instante.
3. **Hilo de admisión** (uno por puerta, con **su propia** `server_db` creada dentro del hilo; regla de hilos de la Task 5): `admit_db_part` = `check_account` (baneada → `banned`; inexistente → `ticket_signature`; fallo → `unavailable`) → `alive_character` (la fila manda: si el `chr` del ticket difiere se admite la fila y se audita `admission_chr_mismatch`; si el `chr` apunta a un personaje que ya no está vivo se trata como cuenta sin personaje) → si no hay ninguno, `create_character` con nombre `Superviviente-<8 primeros hex de la cuenta>`, `data = '{}'`, posición 0,0,0 y `savegame_version` NULL (Ruling 14; `create_character` acepta ahora un `std::optional<int>` vacío = NULL, solo con las 9 columnas permitidas) → auditoría `admission_ok` / `admission_rejected` (actor = id de la cuenta; payload solo con ids, enteros y palabras fijas: `character`, `created`, `client`, `margin_s`, `chr_mismatch`, `reason`, `ticket_chr`). La carrera `23505 characters_one_alive_uidx` devuelve la fila existente con `created=false`. Un fallo de auditoría no niega la admisión (se registra). Tras un fallo de conexión no se reintenta durante `connect_retry` (2 s): se contesta `unavailable` al momento.
4. **Hilo del tick** (`tick()`): aplica los resultados **en orden** (un solo hilo: el registro queda serializado), envía los acks, `set_client_authenticated`, y mantiene el **registro de conexiones** (`cuenta → cliente`): **la más reciente gana**: el cliente anterior recibe el aviso `replaced`, deja de estar autenticado y se desconecta, y se emite el evento `replaced`; la desconexión posterior del reemplazado **no** quita al nuevo (solo se borra la entrada si sigue apuntando a ese cliente). También aplica los plazos (reloj monótono): **5 s** sin handshake con ticket → desconexión (`timed_out`); 30 s sin respuesta del hilo → `unavailable` y desconexión (el resultado tardío se descarta).
5. Un segundo handshake en una conexión admitida (o pendiente) se **ignora** y se cuenta; no hay readmisión en la misma conexión. Un mensaje de un cliente no admitido se ignora y se cuenta (además del filtro de `NetServer`).

Fallos: BD caída → `unavailable` (nunca `malformed`) sin bloquear el tick (la espera de la BD es del hilo de admisión); contraseña errónea → `unavailable` con una línea distinta («PostgreSQL rechazó las credenciales…»); error permanente de SQL → `unavailable` con línea «ERROR PERMANENTE de BD»; las líneas de BD (y los rechazos `unavailable` por BD) se limitan a una por tipo cada 10 s con el recuento de suprimidas. Una excepción en la parte de BD se captura (`unavailable`, `worker_errors`) y el hilo sigue; como último recurso, si el hilo muere, todo handshake recibe `unavailable` al momento. `stop()`: deja de admitir, espera al hilo (termina la petición en curso: ≈ 16 s en el peor caso si la base contesta o la conexión da error; sin cota con la base congelada) y contesta `unavailable` (y desconecta) a **todo** lo no aplicado: en cola, en curso o terminado sin aplicar; los ya admitidos siguen admitidos (la Task 10 los guarda); los handshakes posteriores reciben `unavailable`.

#### Lo que la Task 10 recibe y debe hacer

- Crear la puerta con `gate_options{conninfo = DATABASE_URL, secret = read_ticket_secret_from_env() (una vez, antes de crear hilos), world_id = world_id_by_slug(--world-slug)}`, llamar a `NetServer::set_peer_reserve(n)` (p. ej. 16) y a `start(err)` antes de `NetServer::start`, reenviar desde los callbacks de `NetServer` `on_net_connect`, `on_net_disconnect` y `on_net_message` (si devuelve `true` el mensaje no es del juego) y llamar a `tick()` en cada vuelta del bucle principal.
- `on_net_message` devuelve `false` también para un `PING` de un par **no admitido** (`NetServer` ya lo contesta): antes de tratar un mensaje como de un jugador, comprobar `gate.is_admitted(id)`.
- `gate.deny(client_id, código)`: negar a un cliente **ya admitido** (p. ej. regla de `savegame_version`): le envía el ack de rechazo con ese código, lo desautentica, lo quita del registro, lo desconecta y emite el evento `denied` (no le seguirá un `disconnected`).
- Los acks repiten el `header.sequence` del handshake del cliente.
- **Reentrada**: `NetServer::drop_client` llama a `on_disconnect` **sincrónicamente**, y la puerta lo usa dentro de `gate.tick()` (plazos, pares `closing` vencidos) y dentro de `gate.on_net_connect()` (topes, o sea, dentro del callback `on_connect`). El manejador de `on_disconnect` de la Task 10 debe limitarse a reenviar a `gate.on_net_disconnect()` y a anotar trabajo propio: **no** debe volver a llamar a `tick()` ni modificar contenedores que el llamador esté recorriendo.
- `max_admitted` **debe** fijarse a `--players`; tras `unavailable` el cliente debe pedir un ticket nuevo (ver «Ticket quemado»).
- Las conexiones reemplazadas o negadas que aún se están cerrando (hasta `admitted_close_grace` = 5 s) **no cuentan en ningún tope**: la reserva de pares (`set_peer_reserve`) debe cubrirlas **además** de `max_unadmitted` (p. ej. reserva ≥ `max_unadmitted` + `--players`).
- Eventos de `tick()`: `admitted` (cliente, cuenta, `result.character` = la fila autoritativa, `created`, margen) → construir o cargar el avatar **en el hilo del tick**; `replaced` (el cliente **viejo**) y `disconnected` (un admitido que se fue) → guardar y quitar su avatar; `rejected`/`timed_out` → nada que hacer en el motor.
- Regla de `savegame_version` NULL (Ruling 12/Task 7): NULL con `data = '{}'` = personaje **no creado todavía** (crear avatar nuevo con `pick_start_tile` y el primer guardado escribe `data` y `savegame_version`); NULL con `data <> '{}'` → **negar** la admisión; mayor que la versión del motor → negar. Dos admisiones de la misma cuenta pueden devolver la misma fila `'{}'` (una con `created=true`): la Task 10 decide por el estado de la fila, no por `created`.
- Escritor (`db_writer`): `register_character(id, version leída de la fila)` al admitir (con el escritor ocioso para ese personaje) y `forget_character(id)` cuando se quita el avatar y ya no tiene trabajos pendientes.
- Orden de apagado: `admission_gate::stop()` → guardados finales → `db_writer::stop(true, T)` fuera del tick → `NetServer::stop`.

#### `--admission-selftest` y `make engine-admission`

```sh
export PATH=$PATH:/c/msys64/usr/bin           # make de MSYS2 al final del PATH
make -C infra engine-admission                # ~1-2 min; no arranca el motor
bash infra/engine-admission.sh --sweep-only   # solo el barrido de obsoletas
```

- Necesita `build-client/src/cataclysm-server.exe` con `DB=ON`, la pila arriba y `cdda_test` migrada (versión 4); pasa por `infra/engine-env.sh` (rol `cdda_engine`) y **sustituye** el `TICKET_SECRET` de `infra/.env` por el secreto **público** de prueba del archivo de vectores (por entorno, nunca en la línea de comandos).
- `infra/engine-admission.sh`, como propietario, barre al empezar las cuentas `admtest\_%` (LIKE con `_` escapado), sus personajes, sus filas de auditoría y las de la cuenta inexistente de prueba (`ad000000-0000-4000-8000-*`), **solo en `cdda_test`**; crea 10 cuentas desechables y una baneada, elige un uuid de cuenta inexistente y exporta **solo al hijo** `ADMTEST_ACCOUNT_IDS`, `ADMTEST_BANNED_ACCOUNT_ID`, `ADMTEST_MISSING_ACCOUNT_ID`, `ADMTEST_WORLD_ID` y `ADMTEST_TOKEN`. Con `RESULT: PASS` verifica los recuentos de `audit_log` por `event_type` contra la línea `AUDIT-EXPECT`, que los payload solo tengan las claves permitidas y el mundo correcto. Al salir (también con Ctrl+C) borra personajes, auditoría y cuentas, restaura `world_clock` si cambió y comprueba que no queda nada.
- Pasos (cada negativo exige el código exacto y tiene control positivo): (1) ticket válido sin personaje → admitido por la red, fila `Superviviente-…` con `data='{}'`, `savegame_version` NULL, `created=true`; (2) segundo ticket de la misma cuenta → misma fila `created=false`, el primero recibe `replaced` y se desconecta, una sola conexión registrada y la desconexión tardía del viejo no quita al nuevo; (3) expirado, justo en `exp`, otro mundo, firma manipulada, malformado, marcos de 1035 y 100 bytes, campo sin NUL y versión 1 → códigos exactos y **cero** peticiones/llamadas a la BD (contadores de la puerta); (4) baneada → `banned`, inexistente → `ticket_signature`; (5) BD caída (`127.0.0.1:1`) → `unavailable` con el tick < 1 s, la segunda petición se aplaza sin reconectar, los tickets malos siguen con su código; contraseña errónea → una sola línea «credenciales» para 3 intentos; (6) `chr` distinto → se admite la fila y se audita, la fila no cambia; `chr` de un muerto → se crea otro; (7) dos admisiones simultáneas por la red → un personaje, una conexión; 5 rondas de `admit_db_part` en dos hilos → misma id y un solo `created=true`; (8) handshake legacy en modo ticket → rechazado, sin autenticar, su `PLAYER_STATE` no llega a `on_message`; ticket contra un servidor legacy → ignorado sin caída y el handshake legacy se acepta como siempre; (9) basura de un no autenticado ignorada y contada, `PING`→`PONG`, timeout de 5 s, segundo handshake ignorado; (10) hilo bloqueado: 64 en cola y el resto `server_full`; (11) margen de 3 s → un aviso; expirado → `-7 s` en el log; ninguna línea de log contiene el secreto ni un ticket; (12) excepción en la parte de BD → `unavailable` y el hilo sigue; `stop()` con pendientes → todos `unavailable`; (13) el mismo ticket dos veces → el segundo `ticket_signature` sin BD, otro ticket de la misma cuenta entra, la caché se purga tras `exp` (reloj inyectado); (14) topes de plazas: 6 conexiones sin ticket con tope 4 → las 2 más nuevas cerradas al instante (4 clientes y 4 pares ENet), un cliente con ticket entra, las ociosas vencen y liberan su par ENet al momento; tope por IP; (15) resultado tardío de un cliente que se fue estando pendiente → descartado sin tocar la conexión viva de la cuenta; `admission_timeout` de 300 ms; (16) `admit_db_part` con uuid no canónico → `ticket_malformed` sin consultas ni auditoría; hilo de admisión muerto → `unavailable` inmediato; (17) `deny()`, handshake de un id desconocido ignorado, `max_admitted`; (18) con un `NetServer` real, una IP repite «conectar + saludo erróneo + silencio» por encima del tope por IP: los `closing` cuentan, tras `closing_grace` las plazas ENet quedan libres y un cliente con ticket entra; (19) con un `NetServer` real, el `ok` tardío de una conexión que sigue `closing` se descarta sin expulsar a la viva, y `deny()` en el cable (ack, desconexión, sin `disconnected`); (20) ningún 42501 y los `reject_reason` son los textos fijos; los pasos 10 y 13 comprueban además que un `server_full` no quema el ticket y que la caché conserva la entrada hasta `exp`; el paso 8 comprueba además que dos handshakes legados seguidos reciben **una** respuesta y la conexión se cierra, y el paso 1 que el ack repite la secuencia. El envoltorio limpia también las filas de auditoría cuyo actor **empieza** por el uuid inexistente y comprueba que no queda ninguna fila con actor vacío.

#### Riesgos conocidos

- **Repetición del ticket (decidido, Ruling 17)**: el ticket es un token portador de 60 s y viaja en claro por UDP. Se aplica una **caché de un solo uso** en el hilo del tick: SHA-256 de la cadena exacta del ticket → `exp`, consultada tras `verify_ticket == ok` y antes de encolar; un segundo uso se rechaza con `ticket_signature` (el log dice «ticket ya usado», sin el ticket) **sin ningún trabajo de BD**; la entrada se guarda al encolar (un rechazo `server_full` no gasta el ticket) y se purga al pasar su `exp` (como mucho una vez por segundo en `tick()`); tope `max_used_tickets` = 65536 entradas vivas (con la caché llena tras purgar → `server_full`). **Cierra**: la repetición **posterior** al uso legítimo (echar al jugador con su propio ticket capturado) y la rotación sin límite de auditoría y de `replaced` con un mismo ticket. **No cierra**: la carrera de quien capture el ticket en la ruta y lo repita **antes** de que llegue el paquete legítimo (solo lo cierra cifrar el transporte —DTLS/TLS, pospuesto— o un ticket ligado a una clave del cliente). **Salvedad (jti)**: el payload no lleva `iat` ni `jti`, así que dos `/v1/join` de la misma cuenta en el **mismo segundo** producen tickets **idénticos** y el segundo se rechazaría: el cliente debe esperar ≥ 1 s antes de volver a unirse. Seguimiento: añadir `jti`/`iat` al ticket del gateway y a los vectores (cambio entre Go y C++), junto con la etapa de cifrado.
- **Plazas (Ruling 18)**: el host ENet se crea con `max_players + reserva` pares (`NetServer::set_peer_reserve`, la Task 10 lo fija en modo ticket; por defecto 0 = como antes) y la puerta limita las conexiones **no admitidas** simultáneas (`max_unadmitted` = 16 en total y `max_unadmitted_per_ip` = 4 por dirección, configurables): una conexión que pasa un tope se cierra **al instante** (la más nueva, con dato ENet 8 = `server_full`). Una conexión que no envía un handshake con ticket en 5 s se cierra **al instante** con `NetServer::drop_client` (`enet_peer_disconnect_now`: la plaza ENet se libera ya, sin esperar el timeout de ENet de ≈ 30 s; ENet no emite evento en ese caso, así que `NetServer` quita la entrada y llama a `on_disconnect` él mismo). Un par que recibe un rechazo **después** de su handshake (ticket inválido, baneado…) se cierra de forma ordenada para que le llegue el ack, pero **sigue contando en ambos topes** mientras se cierra y, si no completa la desconexión en `closing_grace` (**3 s** por defecto), `tick()` lo cierra **al instante** con `drop_client`, enviando como dato de la desconexión el **código de rechazo original** (guardado al cerrar; un cierre por tiempo de saludo vencido lleva 0 = `none` porque no hubo saludo, y uno por tope lleva 8 = `server_full`): una IP que repita «conectar → saludo erróneo → ignorar la respuesta» no puede llenar los pares. El ack salió con el `flush` de la desconexión ordenada; **si ese primer datagrama se pierde**, ENet lo retransmite solo mientras dure la gracia (por eso 3 s: con RTT ≈ 300 ms y un plazo de retransmisión de ENet ≈ 0,5-1 s caben una o dos retransmisiones); pasada la gracia el par solo recibe el código por la desconexión. Borde: el tope **por IP** cuenta también a los rechazados que se están cerrando, así que en una LAN tras un mismo NAT los rechazos de un vecino ocupan sitio durante la gracia (subir `max_unadmitted_per_ip` para «LAN parties»). Un cliente que **fue admitido** y se cierra (reemplazado o negado) se cierra de forma ordenada para que le llegue el aviso, con un límite `admitted_close_grace` (5 s por defecto) tras el que también se cierra al instante.
- **Tope de admitidos** (`max_admitted`, por defecto 8 = `NET_MAX_CLIENTS`; la Task 10 lo fija a `--players`): con ese número de conexiones admitidas, un ticket válido de una cuenta **sin** conexión activa recibe `server_full` en el hilo del tick, **antes** de cualquier trabajo de BD (y sin quemar el ticket); se vuelve a comprobar al aplicar el resultado del hilo (varias peticiones de cuentas distintas pendientes a la vez: ahí la parte de BD ya corrió, así que el cliente que recibe `server_full` **ya tiene** una fila de auditoría `admission_ok` y posiblemente la fila `'{}'` de su personaje recién creado, que se reutiliza la próxima vez). Un reemplazo de la **misma** cuenta nunca cuenta como uno más.
- **Pares a medio abrir (no lo cubre la puerta)**: ENet reserva un par en cuanto llega el comando CONNECT, **antes** del evento CONNECT que ve `NetServer`; una inundación de CONNECT a medio abrir o con origen falsificado (UDP) retiene pares que la puerta no ve hasta el timeout de ENet. Solo lo mitigan un cortafuegos o límite por IP en el borde, o un transporte con cookies/cifrado.
- **Ticket quemado**: un ticket que llegó a encolarse queda usado aunque la admisión termine en `unavailable` (BD caída), venza `admission_timeout` o el cliente se desconecte con la petición pendiente; reintentar **el mismo** ticket da `ticket_signature`. El cliente (y la Task 10/el probe) debe pedir un ticket **nuevo** al gateway tras `unavailable`. Un `server_full` (cola llena o tope de admitidos) no lo quema.
- **Reloj de pared hacia atrás**: si el reloj de pared salta hacia atrás después de purgar un ticket caducado, ese ticket vuelve a pasar `verify_ticket` y no está en la caché: podría usarse otra vez hasta su `exp` (borde conocido; un reloj sincronizado por NTP no salta hacia atrás normalmente).
- **Handshake legado en modo ticket**: se contesta **una vez** por conexión y la conexión se cierra (dato 1 = `version`); lo siguiente de ese par ya no se entrega ni se contesta.
- `__builtin_sub_overflow` (resta con saturación del margen) solo existe en GCC/Clang: compilar este módulo con MSVC exigiría otra implementación (el servidor `DB=ON` solo se compila hoy con MSYS2/GCC).
- `ticket_sign_for_test` (firmador de prueba) viaja en el binario de producción `DB=ON` (el servidor ya tiene el secreto; no se usa fuera de los autotests). Sacarlo a una unidad de prueba no era trivial: queda anotado.
- Las filas creadas por una admisión cuyo cliente se fue antes de la respuesta se quedan (`data='{}'`); la siguiente admisión de la cuenta las reutiliza.
- `stop()` espera la petición en curso: ≈ 16 s en el peor caso si la base contesta o la conexión da error; con la base **congelada** (I4, Task 3) ≤ 8 s de la consulta en curso + ≤ 5 s de una reconexión = **≤ 13 s** (las siguientes se aplazan por el intervalo mínimo).
- La auditoría de una admisión puede duplicarse si la conexión cae justo tras el INSERT (sin idempotencia, como en el escritor).
- Editar `net_server.cpp` recompila ese objeto de la biblioteca del motor: el ejecutable del juego (`cataclysm`) se volverá a enlazar la próxima vez que se compile.

### Persistencia en el servidor dedicado: `--db` (Task 10)

Módulo nuevo `src/server_persistence.h/.cpp` (+ `src/server_persistence_selftest.cpp`), en `SERVER_DB_SOURCES` (fuera del GLOB del motor, solo `cataclysm-server` con `DB=ON`): **ningún objeto de la biblioteca del motor se recompila** y ninguna cabecera del motor cambia (`server_headless.h`, `server_world_step.*`, `net_server.*`, `net_protocol*.h` intactos). El único archivo existente tocado del servidor es `src/server_main.cpp` (banderas y llamadas, todo bajo `#if defined(CATA_SERVER_DB)`). Sin `--db` el servidor se comporta **exactamente** como antes (handshake legacy, sin persistencia).

#### Banderas y entorno

```sh
bash infra/engine-env.sh --db cdda -- build-client/src/cataclysm-server.exe \
  --world Coop --create-world --db --world-slug valle-muerto --save-interval-sec 30 --players 4
```

- `--db`: activa la admisión por ticket y los personajes persistentes. Exige `--world-slug SLUG` (`worlds.slug`, gramática `^[a-z0-9-]{1,64}$`); `--world-slug` sin `--db` es un error de argumentos.
- `--save-interval-sec N` (1-86400, por defecto 30): turnos del mundo entre dos guardados por lotes (un turno por segundo real: es un contador de pasos, no un temporizador de pared).
- `--players N`: además del tope de siempre, la puerta admite como mucho N a la vez (`max_admitted`); la reserva de pares ENet es `max_unadmitted` (16) + N (cubre las conexiones no admitidas y las admitidas que se están cerrando tras `replaced`/negación).
- `DATABASE_URL` (rol `cdda_engine`) y `TICKET_SECRET` (≥ 32 bytes) **solo por entorno**, leídos una vez al arrancar antes de crear hilos; si falta alguno con `--db` el servidor sale con código 1 y un mensaje claro que nombra la variable sin su valor.
- **Arranque con fallo rápido** (decisión): antes de tomar el cerrojo del mundo y de arrancar el motor, el servidor se conecta (bloqueante, ≤ 5 s por dirección), resuelve el slug (`world_id_by_slug`) y lee el id máximo de personaje guardado del mundo; con la BD inalcanzable, el slug inválido o el mundo inexistente **no arranca** (código 1). Una BD que cae **después** ya no para nada (ver «BD caída»).
- `--persistence-test-hooks` es interno de `--persistence-selftest` y además exige `PERSTEST_ALLOW_HOOKS=1` en el entorno; sin ambos el servidor no arranca con ella y el canal de prueba (mensaje 200) se ignora.
- `--save-interval-sec` sin `--db` es un error de argumentos. En un binario compilado con `DB=OFF`, `--db`, `--world-slug`, `--save-interval-sec` y `--persistence-selftest` salen con código 2 y el mensaje «this binary was built without database support (rebuild cataclysm-server with -DDB=ON)».

#### Secuencia de arranque

1. Argumentos → entorno (`DATABASE_URL`, `TICKET_SECRET`) → `preflight` (BD, mundo, id máximo: `max((data->>'id')::int)` solo de filas cuyo `id` es un entero; una fila rara no impide arrancar).
2. Cerrojo del mundo → `server_headless::boot()`.
3. `runtime::start`: sube los contadores de ids del motor por encima del id máximo guardado (`server_zone::raise_ids`), arranca el `db_writer` (hilo propio), el lector de filas (hilo propio, para conflictos) y la puerta de admisión (`max_admitted = --players`, modo ticket) y fija la reserva de pares.
4. `NetServer::start` → bucle.

#### Hilos

El **tick** (hilo principal: `NetServer::poll`, `server_world::step`) es el único que toca el estado del motor: construye, carga, serializa y quita avatares. La E/S de BD va a otros hilos: la parte de BD de la admisión al hilo de la puerta (Task 9), los guardados/muertes/auditoría/reloj al hilo del `db_writer` (Task 8b) y la relectura de filas tras un conflicto a un hilo lector propio. El tick solo **encola y sondea** (`gate.tick()`, `writer.poll_events()`, `reader.poll()`), cada vuelta del bucle (≈ 10 ms). Solo `preflight` (arranque) y `shutdown` (salida) bloquean.

#### Admisión → avatar (y qué ve el cliente)

En cada vuelta, `runtime::pump()` procesa los eventos de `gate.tick()` en **dos pasadas**: primero las salidas (`replaced` del cliente **viejo**, `disconnected`), luego las admisiones (`admitted`). Así, cuando la misma cuenta llega como `replaced` (viejo) y `admitted` (nuevo) en el mismo lote, el avatar viejo se guarda y se retira **antes** de construir el nuevo.

Para cada `admitted` (fila autoritativa `result.character`):

1. Muerte pendiente de escribir para ese personaje → negar (`death_pending`). Ya hay un avatar de ese personaje → negar (`already_in_game`).
2. **Estado en memoria reciente** (*handoff*): si el personaje salió hace poco de este proceso y el escritor aún lo tiene registrado, se continúa desde el JSON que se serializó al salir (es al menos tan nuevo como lo encolado o escrito: la fila que leyó la puerta puede ser anterior al guardado final). No se vuelve a registrar en el escritor (la versión sigue su curso).
3. Si no, reglas de `savegame_version` (Ruling 12/Task 7): NULL + `data = '{}'` = personaje **nuevo**; NULL + datos → negar (`null_version_with_data`); mayor que la del motor (`savegame_version` = 39) → negar (`newer_version`); versión con `data = '{}'` → negar (`version_without_data`).
4. Nuevo: `server_headless::add_extra_avatar(nombre de la fila)` (`create(NOW)`, id nuevo de la secuencia del juego, casilla libre más cercana al avatar primario, que está en el centro de la burbuja: el mismo punto que `pick_start_tile`) y **guardado inmediato** (`character_created`).
5. Cargado: **validación** antes de tocar el motor (≤ 2 MiB, constante `max_data_bytes`: un avatar nuevo ocupa ≈ 45-55 KB; objeto con `id` entero en 1..999999999 (la misma cota que la consulta de arranque), `name` no vacío, `location` = 3 enteros, `body` objeto no vacío, `skills` objeto) → `avatar::deserialize` en un avatar **nuevo**, dentro de `swap_avatar` y con `savegame_loading_version` **fijado** al sello de la fila y restaurado después (también si lanza) → invariantes (id cargado = `data.id`, nombre, `hp_max > 0` en todas las partes, no muerto) → **colisión de id** con un avatar o NPC vivo → negar (`id_collision`) → uid máximo de sus objetos ≥ 2^62 → negar (`uid_out_of_range`: sin desbordamiento al sumar 1) → **ids reservados**: `raise_ids(next_npc_id = id + 1, next_item_uid = uid máximo de sus objetos + 1)`; se **conserva** el id guardado (lo referencian `item_location`, misiones y seguidores) → **posición**: la guardada si está dentro de la burbuja (o la casilla libre más cercana, probado con otro avatar encima); fuera de la burbuja (una sola burbuja centrada en el primario) → junto al primario, con aviso en el log → **saneado** (abajo) → `game::add_avatar` (`character_loaded`, con `source` = `row` o `handoff`).
6. `register_character(id, version de la fila)` salvo en el caso *handoff*, y **solo sobre una entrada limpia del escritor**: si el escritor aún tiene trabajos de una sesión anterior de ese personaje (pendientes o en vuelo, típicamente tras un conflicto con la BD caída), un nuevo registro los reactivaría contra la versión nueva y un guardado viejo pisaría la fila más nueva; por eso se intenta `forget_character` y, si no se puede, se niega (`writer_busy`) hasta que el escritor los descarte. Con una relectura por conflicto en curso para ese personaje también se niega (`conflict_pending`), sin usar el estado en memoria.

**Saneado tras cargar** (las referencias de la sesión que guardó no existen en la nueva): se quitan el efecto `riding` y la montura (`mounted_creature`), `in_vehicle`, `controlling_vehicle`, el agarre (`grab(NONE)`) y el último objetivo; una actividad con algún objetivo que no se resuelve se **cancela** (los objetivos dentro de contenedores o «en una persona» de un avatar extra nunca se resuelven tras cargar: Task 7) y la cola de actividades (`backlog`) y la actividad de destino se vacían siempre; las referencias a misiones se filtran **en el JSON antes de cargar** (`filter_mission_refs`): en `active_missions`, `completed_missions` y `failed_missions` solo sobreviven los ids de misiones del mundo asignadas a este personaje y `active_mission` pasa a -1 si no sobrevive; **nunca** se llama a `avatar::remove_active_mission` (borraría de `world_missions` una misión en curso y dejaría punteros colgantes en su dueño real y en el NPC que la dio).

Cualquier fallo (tamaño, forma o id fuera de rango, excepción del cargador, invariante, colisión, uid fuera de rango, sin casilla, escritor ocupado) → `gate.deny(cliente, unavailable)`, auditoría `character_load_denied` con el motivo (`reason`) y la línea de log `… personaje <id> motivo <reason>`, **la fila no se toca** y el servidor sigue.

**Orden respecto al cliente**: la puerta envía el ack `accepted=1` al aplicar el resultado, dentro de `gate.tick()`; el avatar se construye en la **misma** vuelta del tick, inmediatamente después y antes de volver a sondear la red, así que ningún mensaje del cliente se procesa sin avatar. Si la construcción falla, el cliente recibe **un segundo ack** `accepted=0` con `unavailable` y se desconecta (el `NetTicketClient`/probe debe tratar «aceptado y luego rechazado» como rechazo).

#### Ciclo de vida, salida y reconexión

- **Desconexión o reemplazo**: se serializa en el tick, se encola el guardado final con la versión que lleva el escritor, auditoría `character_disconnect`/`character_replaced`, se guarda el JSON como *handoff* y se quita el avatar del juego.
- **Despawn inmediato (desviación consciente)**: la decisión del usuario era «el jugador desconectado desaparece a los 60 s»; la API de avatares no tiene periodo de gracia y un avatar sin conexión en el mundo (vulnerable, sin control) complicaría la muerte y el guardado. Se hace **despawn inmediato** al desconectar; la reconexión dentro de la ventana de retención (`handoff_retention_s` = 600 s) continúa desde el estado en memoria y nunca pierde nada aunque el guardado final aún no haya llegado a la BD. Si se quiere la presencia de 60 s en el mundo, es un cambio posterior (temporizador por sesión antes de `depart`).
- El escritor **olvida** al personaje (`forget_character`) solo al purgar el *handoff* (tras la retención y sin trabajos pendientes): así nunca se re-registra con una versión vieja.
- **Cota de memoria del *handoff***: una entrada (el JSON del personaje, ≈ 50 KB típico, ≤ 2 MiB por la cota de carga) por personaje distinto que salió en los últimos 600 s; con un servidor de `--players` N y rotación normal son pocas decenas de entradas (decenas de MB en el peor caso de reconexiones masivas de cuentas distintas). No hay tope por número de entradas.

#### Muerte

Tras cada paso (y antes del siguiente) se mira `is_dead_state()` de cada avatar de jugador. Muerte → `enqueue_mark_dead` (`status='dead'`, `died_at`, `death_cause`), auditoría `character_death`, mensaje `NET_MSG_CHARACTER_DIED` (20, `NetCharacterDied` con el id del personaje, definido en `server_persistence.h`) + ack `accepted=0` con código `none` + desconexión, avatar retirado, **ningún guardado posterior** (el escritor rechaza guardados tras `mark_dead`). La siguiente admisión no encuentra fila viva y crea un personaje **nuevo**. Mientras la muerte no esté escrita (BD caída), una admisión que leyera la fila vieja se niega (`death_pending`) para no resucitar al personaje (se recuerda 60 s después de olvidarlo).

**Curación provisional (importante)**: `server_world_step.cpp` cura cada turno a todo avatar extra («uncontrolled», TEMPORAL hasta que los avatares tengan entrada) y eso borraría el daño persistente y haría casi imposible morir. Sin tocar la biblioteca del motor, con `--db` la persistencia **revierte** esa curación para los avatares de jugador: antes del paso guarda los HP por parte y después aplica `hp = clamp(antes + (después − máximo), 0, máximo)` (conserva el daño recibido durante el paso y anula la curación). Efecto secundario: sin entrada, los jugadores **no regeneran** HP hasta la etapa con control real (que debe quitar ambos: la curación provisional y esta compensación).

#### Conflictos de versión

Ante cada evento `conflict`/`skipped` del escritor se **relee la fila** en el hilo lector (nunca en el tick) y se decide: con una muerte pendiente y la fila viva → se registra con la versión leída y se **reencola** `mark_dead`; en otro caso alguien más escribió la fila: el avatar en memoria deja de mandar, el cliente se cierra con `unavailable` **sin guardar** (auditoría `character_conflict`) y su próxima admisión carga la fila. Nunca se sobrescribe la fila ajena. Tras la expulsión el personaje queda pendiente de olvidar en el escritor; se olvida (`forget_character`) en cuanto no tiene trabajos, para que la siguiente admisión se registre limpia. En la rama de muerte, el nuevo registro + `mark_dead` solo se hace con la entrada limpia; si el escritor aún tiene trabajos viejos, se relee la fila un segundo después. Los eventos `skipped` (trabajos saltados tras un conflicto) provocan la misma relectura pero no cuentan como conflictos nuevos.

**Fallo permanente de un guardado** (p. ej. `22P05`: `\u0000` en un texto del jugador, o `22021`): seguir jugando sería jugar sin persistencia, así que el cliente se cierra con `unavailable` sin otro guardado (auditoría `character_save_failed` con el SQLSTATE, log `… personaje <id> motivo save_failed`); la fila conserva el último guardado bueno. Si el personaje ya había salido, su estado sigue solo en memoria (*handoff*) hasta la purga.

#### Guardado periódico, hash y reloj

Cada `--save-interval-sec` pasos: para cada avatar se serializa (`avatar::serialize`, el mismo texto del spike), se calcula FNV-1a 64 y **solo** si cambió respecto al último guardado encolado se encola `save_character` (coalescido por el escritor si aún hay uno pendiente); además `update_clock(world, calendar::turn)` en cada lote (el reloj nunca retrocede). `store()` resultó **determinista** (dos serializaciones seguidas idénticas, comprobado por el autotest), aunque en la práctica casi todo avatar cambia cada turno (necesidades, temperatura), así que el ahorro real del hash se da con avatares quietos entre lotes forzados.

#### BD caída

El tick no espera nunca: los guardados se acumulan en la cola del escritor (coalescidos por personaje, tope 1000 trabajos; auditorías y relojes se descartan los primeros), se reintentan con espera exponencial y se escriben al volver la base; un aviso limitado cada 10 s. La admisión falla cerrada (`unavailable`, Task 9). El latido del servidor añade una línea `[persistence] jugadores=… cola=… escritos=… reintentos=… conflictos=… muertes=… negadas=… bd=ok|caida`.

#### Apagado y cota de pérdida

SIGTERM/SIGINT (o el gancho de prueba `stop`) → el bucle termina → `runtime::shutdown()`: guardados finales de todos los conectados (`character_shutdown_save`) y del reloj → `gate.stop()` (deja de admitir; espera la admisión en curso) → `reader.stop()` (espera la relectura de fila en curso del hilo lector de conflictos) → `db_writer::stop(true, T = 10 s)` (vacía la cola hasta `T` y espera el trabajo en curso) → línea `escritor detenido: lost=N elapsed_ms=…` → `finish()` (guardado del mundo, `NetServer::stop`, cerrojo, `_Exit`). Las tres esperas van **en serie** (cota = suma; en la práctica menos, porque el escritor sigue trabajando mientras se paran la puerta y el lector). Con la BD caída al apagar, lo pendiente se pierde y se cuenta en `lost`. **Cerrar la ventana de consola** en Windows solo concede ≈ 5 s antes de matar el proceso: con la BD lenta puede no bastar (usar Ctrl+C/SIGTERM). Un **`kill -9`** con la base sana pierde como mucho lo posterior al último lote (≤ `--save-interval-sec`) más lo que estuviera en la cola sin escribir; nunca deja una fila a medias (cada guardado es un UPDATE versionado en su propia transacción).

**Cota del apagado (I4, Task 3).** Con D = plazo de consulta del cliente (8 s), C = plazo de conexión/reconexión (5 s) y T = 10 s:

| Espera | Base que contesta o da error | Base **congelada** |
|---|---|---|
| `gate.stop()` (admisión en curso) | ≈ 16 s (cálculo de I3) | ≤ D + C = 13 s: la consulta en curso vence y, como mucho, una reconexión acotada (las demás se aplazan por el intervalo mínimo) |
| `reader.stop()` (relectura en curso; **faltaba en la suma de I3**) | ≤ C + 5 s (`statement_timeout`) ≈ 10 s | ≤ C + D = 13 s (conexión que entra justo antes de congelar + su consulta) |
| `db_writer::stop(true, T)` | T + ≈ 16 s = 26 s | T + D = 18 s (el intento en curso acaba en su primera consulta o en una reconexión fallida); techo teórico T + C + D = 23 s si una reconexión entra justo antes de congelar y su `set_config` vence |
| **Total** (+ guardado del mundo) | **≤ 52 s** (los ≈ 42 s de I3 + los ≈ 10 s del lector) | **≤ 49 s**; típico T + D ≈ 18 s con la puerta y el lector ociosos |

Medidas: con el `db_writer` real contra un servidor de juguete congelado y un trabajo en curso, `stop(true, 1000)` volvió en 7,98 s (`--db-deadline-selftest` paso 9; con T = 10 s serían ≈ 10-18 s). El caso del motor completo (`e2e-engine-faults`, paso `frozen_graceful_stop`, exige ≤ 60 s) está escrito pero pendiente de ejecutar. Cota absoluta independiente del comportamiento de la base: cada consulta ≤ 8 s y cada reconexión ≤ 5 s, multiplicados por las consultas en serie de la operación en curso (una admisión hace como mucho 5).

**Base congelada al apagar**: el apagado **termina** (ya no hace falta matar el proceso) y sigue el camino normal: lo que no llegó a escribirse se cuenta en `lost` y se pierde (cola en memoria: guardados finales y de quienes salieron, `mark_dead` pendientes —la fila sigue `alive`—, auditoría y reloj), cada fila conserva su **último guardado confirmado**, el **mundo sí se guarda** en disco y se retira `server.lock`. El trabajo en curso queda con **resultado desconocido**: si la sentencia llegó entera a PostgreSQL, se aplicará al descongelar (demostrado con una fila bloqueada en `--characters-selftest` paso 17); un guardado versionado así no puede pisar nada más nuevo. Un `stop_grace_period` ≥ 52 s + guardado del mundo (con margen, 60-90 s) cubre ahora **ambos** casos; solo un SIGKILL antes de esa cota deja las pérdidas de I3 (todo lo posterior al último guardado confirmado de cada fila, sin guardado del mundo ni retirada del cerrojo).

#### `--persistence-selftest` y `make engine-persistence`

```sh
export PATH=$PATH:/c/msys64/usr/bin              # make de MSYS2 al final del PATH
make -C infra engine-persistence                 # 2 arranques del motor, ~5-10 min
bash infra/engine-persistence.sh --sweep-only    # solo el barrido de obsoletas
```

- Necesita `build-client/src/cataclysm-server.exe` (`DB=ON`), la pila arriba y `cdda_test` en versión 4. El envoltorio, como propietario, barre `perstest\_%` (cuentas, personajes, auditoría; LIKE con `_` escapado) y los `--user-dir` `.perstest-user-*` obsoletos, crea 13 cuentas desechables, genera un **secreto de ticket de prueba nuevo por ejecución** (64 hex de `/dev/urandom`, solo por entorno; nunca el real) y un `--user-dir` nuevo, y exporta **solo al hijo** `PERSTEST_ACCOUNT_IDS`, `PERSTEST_WORLD_ID`, `PERSTEST_WORLD_SLUG` y `PERSTEST_TOKEN`. Con `RESULT: PASS` verifica en `audit_log` los recuentos **mínimos** de la línea `AUDIT-EXPECT-MIN`, que los payload solo tengan claves permitidas y el mundo correcto. Al salir (también Ctrl+C) borra personajes, auditoría y cuentas, restaura `world_clock`, borra el `--user-dir` y comprueba que no queda nada.
- El autotest (el propio ejecutable, sin arrancar el motor) lanza el servidor como **proceso hijo** dos veces (`--world PersistTest --db --world-slug valle-muerto --persistence-test-hooks`, salida en `<user-dir>persist-child-N.log`) y lo maneja por ENet con `NetTicketClient` y el canal de prueba (mensaje 200: `status`, `mutate`, `move`, `save_batch`, `hash_check`, `save_world`, `spawn_npc`, `kill`, `activity`, `db_down 0|1`, `purge_handoff`, `hold_admissions N`, `gate_stats`, `stop`).
- Pasos: (1) hijo 1 con mundo nuevo; (2) D admitido sin personaje → creado y guardado al crear (`savegame_version` puesto); (3) mundo guardado en disco con solo D (su contador de ids no conoce a A); (4) A creado, mutado (posición, brazo izquierdo −7, mochila con 9mm ×23, supervivencia 3/1234) y guardado por lote forzado; (5) A movido sin forzar: el lote **periódico** lo guarda ≤ 30 pasos + 5 s después del forzado (medido con `saved_at`); A movido otra vez y el proceso **terminado** (`TerminateProcess`, equivalente a `kill -9`): la fila conserva el lote periódico; (6) el cerrojo obsoleto existe (prueba del cierre sucio) y se retira como haría un operador; se insertan 7 filas defectuosas, cada una con su propio `data.id` salvo la de colisión; (7) hijo 2 carga el mismo mundo; (7b) **reserva al arrancar**: con solo D cargado (id menor que A), un NPC nuevo recibe un id mayor que el máximo almacenado; (8) A restaurado desde la fila con id, posición del lote periódico (no la no guardada), HP, objeto y habilidad; (9) un NPC creado después recibe un id mayor que todos los guardados y `next_item_uid` supera el uid máximo de A; (10) colisión de id, versión nueva, NULL con datos, forma inválida, excepción del cargador (`points_of_interest = "x"`; `skills.survival = "x"` no lanza: el cargador de habilidades traga el error), `data.id` 1000000000 y uid INT64_MAX → negadas con `unavailable` **y el motivo exacto** en el log (`id_collision`, `newer_version`, `null_version_with_data`, `invalid_data`, `load_exception`, `invalid_data`, `uid_out_of_range`), filas intactas (huella completa), el servidor sigue; (11) guardar al desconectar; (12) reconexión y reemplazo desde memoria (`source=handoff`; el viejo recibe `replaced`, el nuevo sigue con el mismo personaje, un solo avatar, 0 conflictos); (12b) BD caída + desconexión (guardado final en cola) + reconexión → reanuda la posición **no guardada** desde memoria; (12c) colocación: con otro avatar sobre la casilla guardada, A aparece en la libre más cercana (distancia 1-2); (13) dos guardados periódicos consecutivos sin forzar con hueco ≤ 5 pasos + 3 s, `store()` determinista, lote repetido sin cambios no encola nada, reloj encolado; (14) otro escritor sube la versión de K → conflicto → relectura → K expulsado sin guardar y la fila ajena intacta; (14b) conflicto con un guardado viejo de Q aún en cola (BD caída) → la readmisión se niega (`writer_busy`), el guardado viejo nunca pisa la fila más nueva y, cuando el escritor lo descarta, Q entra cargado de la fila; (14c) fallo permanente de guardado (`\u0000` en el nombre → `22P05`) → P expulsado (`save_failed`) y la fila intacta; (15) BD caída (inyección de fallo transitorio en el escritor): el tick sigue y nada se escribe; al volver se escribe lo encolado; además `pg_terminate_backend` de la sesión del escritor → reconecta y guarda; (16) avatar guardado con una actividad cuyo objetivo está dentro de un contenedor y con vehículo, control, agarre y `riding`, montura y último objetivo que SÍ resuelven (id temporal de un monstruo vivo) y una misión real en curso de D como misión activa → recargado **desde la fila** y saneado (actividad cancelada, todo a 0, sin la misión de D) mientras la misión de D sigue en el mundo y sigue varios turnos; (17) muerte → aviso + cierre, fila `dead` sin escrituras posteriores, la siguiente admisión crea un personaje nuevo; (17b) dos admisiones de la misma cuenta aplicadas en el **mismo tick** (`hold_admissions` retiene `gate->tick()`; la red sigue atendida): `admit()` ignora la que ya no está admitida (reemplazada en ese lote; si construyera su avatar quedaría huérfano y la cuenta bloqueada con `already_in_game`), queda un solo avatar, el de la conexión más nueva, y la reconexión posterior entra; (18) parada ordenada → D guardado con su última posición, `lost=0`, código 0. No cubierto por el autotest: el tope `max_admitted` con `--players` (lo cubre `--admission-selftest` en la puerta).

#### Riesgos conocidos y desviaciones (Task 10)

- **Despawn inmediato** en lugar de 60 s de presencia (ver arriba).
- **Compensación de la curación provisional** (ver «Muerte»): los jugadores no regeneran HP hasta que haya entrada real.
- **Una sola burbuja**: un personaje guardado fuera de la burbuja actual (centrada en el avatar primario) aparece junto al primario.
- **Datos fuera de `avatar::store`** (Task 7): `kill_tracker`, `stats_tracker`, logros, mensajes, misiones del maestro y memoria del mapa no se persisten por personaje.
- **`item_location` «en una persona»** de un avatar extra no se resuelve (`game::critter_by_id` solo conoce al primario y a los NPC), y los objetivos dentro de contenedores cambian de uid en cada carga: una actividad con un objetivo así se **cancela** al cargar (saneado; paso 16). Se pierde la actividad en curso al reconectar, no el objeto.
- El código de rechazo de una negación tras admitir es `unavailable` (no hay un código específico de «personaje corrupto» sin tocar `net_protocol_ticket.h`); el detalle va al log y a la auditoría.
- `server_headless::save_world()` no guarda los avatares extra (no estaban en los archivos del mundo): su única copia es la BD.
- **Gancho de prueba en el binario de producción**: el canal 200 solo existe con `--persistence-test-hooks` + `PERSTEST_ALLOW_HOOKS=1`.
- **Escritor ocupado** (`writer_busy`/`conflict_pending`): tras un conflicto, la readmisión de ese personaje se niega mientras el escritor tenga trabajos suyos de la sesión anterior o la relectura esté en curso; con la BD caída eso dura hasta que vuelva (el cliente reintenta con un ticket nuevo).
- **Cota de memoria del *handoff*** sin tope por número de entradas (ver «Ciclo de vida»).
- **`next_item_uid` al arrancar (M4)**: al arrancar solo se sube `next_npc_id` por encima de los ids guardados; `next_item_uid` se sube al **cargar** cada avatar. Tras un `kill -9`, objetos creados antes de cargar un avatar guardado pueden compartir uid con los suyos. El uid solo se usa para resolver `item_location` dentro de un contenedor (ámbito local): impacto bajo.
- **Hijo huérfano del autotest (M8)**: si el proceso del autotest o el envoltorio muere, el servidor hijo sigue vivo (no hay Job Object con `KILL_ON_JOB_CLOSE` en Windows ni grupo de procesos en POSIX); hay que terminarlo a mano (`taskkill`/`kill`) antes de repetir.
- **`debugmsg` al resolver un objetivo «en una persona»** de un avatar extra (`item_location.cpp:383`, «Failed to find item_location owner»): comportamiento previo del motor que ahora ocurre más (saneado tras cargar, `status`); en modo sin pantalla solo se registra en `debug.log`.

#### Para la Task 11 (probe y `e2e-engine`) y la I4

- El probe debe tratar «ack aceptado y después ack `accepted=0`» como rechazo y reconocer `NET_MSG_CHARACTER_DIED` (20); tras `unavailable` pedir un ticket nuevo.
- `e2e-engine`: arrancar con `--db --world-slug valle-muerto` vía `infra/engine-env.sh` (antepone `ucrt64/bin` al PATH por las DLL); SIGTERM real desde el script (aquí se usa el gancho `stop`, que entra por el mismo camino que la señal); parar el contenedor de PostgreSQL durante el juego (aquí la caída se simula con inyección de fallos y `pg_terminate_backend`) y medir la ventana real de keepalive.
- I4: contenedor Linux (`fork/exec` y `SIGKILL` ya implementados en el autotest; el autotest relanza su `argv[0]` con `execv`, así que en el contenedor hay que invocarlo con la ruta absoluta), `stop_grace_period` ≥ 52 s + guardado del mundo (cota de «Apagado y cota de pérdida»; con el plazo de consulta del cliente cubre también la base congelada, ≤ 49 s).

## I3: el motor con base de datos, aceptación y límites (cierre de fase)

Resumen operativo de lo que dejó I3 (las secciones anteriores tienen el detalle de cada pieza).

### Cómo arrancar el motor con `--db`

```sh
export PATH=/c/msys64/ucrt64/bin:$PATH MSYSTEM=UCRT64 MSYSTEM_PREFIX=C:/msys64/ucrt64
cmake --build build-client --target cataclysm-server cataclysm-probe -j1   # -DNET=ON -DDB=ON
make -C infra up && make -C infra migrate                                   # pila sana, cdda en versión 4
bash infra/engine-env.sh --db cdda -- build-client/src/cataclysm-server.exe \
  --world Coop --create-world --db --world-slug valle-muerto --port 7777 --players 4 --save-interval-sec 30
```

- **Variables (solo por entorno, nunca por argv ni en registros)**: `DATABASE_URL` = rol `cdda_engine` contra la base (`infra/engine-env.sh` la compone con `ENGINE_DB_PASSWORD` y `PG_PORT` de `infra/.env`, `sslmode=disable` solo en el bucle local) y `TICKET_SECRET` = **el mismo** de `infra/.env` con el que firma el gateway (≥ 32 bytes, ASCII). `engine-env.sh` antepone `ucrt64/bin` al PATH del hijo (libpq.dll y OpenSSL). Si falta alguna, el servidor sale con código 1 nombrando la variable sin su valor; con la BD inalcanzable o el slug inexistente **no arranca** (fallo rápido antes del cerrojo del mundo).
- `engine_address` de `valle-muerto` (lo que `/v1/worlds` y `/v1/join` anuncian) se fija con `make -C infra seed ENGINE_ADDRESS=host:puerto`; el `--port` del motor debe coincidir.
- **Parar**: Ctrl+C en su consola, o `kill -INT <pid>` desde Git Bash/MSYS2 (llega como Ctrl+C al proceso nativo). SIGINT, SIGTERM y Ctrl+Break comparten el camino de apagado ordenado (guardado final de todos los conectados, `escritor detenido: lost=N`, guardado del mundo, `exit code 0`). Ojo: `kill -TERM` de MSYS a un proceso **nativo** puede acabar en `TerminateProcess` (= `kill -9`), por eso se usa `-INT`. **Presupuesto de apagado** (corregido en I4): hasta ≈ 52 s en el peor caso con la base que contesta o da error (`gate.stop` ≈ 16 s + `reader.stop` ≈ 10 s, que la cifra de I3 de ≈ 42 s omitía, + escritor 10 s + ≈ 16 s del trabajo en curso) y ≤ 49 s con la base **congelada** (plazo de consulta del cliente, I4 Task 3), más el guardado del mundo (ver «Apagado y cota de pérdida»); cerrar la ventana de consola solo concede ≈ 5 s.
- **Tras un `kill -9`** (o un corte de luz) queda `<user-dir>save/<mundo>/server.lock`: comprobar que no hay otro servidor en ese mundo y borrarlo a mano antes de rearrancar.
- **Un solo motor por mundo de la BD**: el cerrojo es del `--user-dir`, no de la base; dos motores con el mismo `--world-slug` contra la misma base competirían por los mismos personajes (los guardados versionados darían conflictos y expulsiones, no corrupción). No hay cerrojo en la BD (pendiente).

### Roles, copias y pruebas

- Roles: el motor entra como `cdda_engine` (SELECT de `accounts(id, banned)`, `characters` con INSERT/UPDATE por columnas, `world_clock` UPDATE de `current_turn, updated_at`, INSERT en `audit_log`; nada en `sessions`); el gateway como `cdda_gateway`; el superusuario solo migra, siembra, crea `cdda_test`, aplica roles y limpia. Ver «Base de pruebas y roles con permisos mínimos».
- Copias: `make backup` (instantánea con manifiesto) + `make restore-test` (RESTORE OK escribe `.dump.verified`, que exige la guarda de `migrate-down` con personajes). El mundo del motor (archivos del `--user-dir`) **no** entra en el volcado: pendiente de I4 (volumen). Ver «Copias de seguridad y restauración».
- Pruebas de I3: `make test-schema`, `make test-roles`, `make test-backup`, `make test`, `make engine-characters`, `make engine-admission`, `make engine-persistence`, `make e2e`, `make e2e-engine` y `make e2e-engine-faults` (abajo), más los autotests del binario (`--db-selftest`, `--ticket-selftest`, y los previos `--headless-selftest`, `--world-selftest`, `--avatars-selftest`, `--zones-selftest`, `--headless-mode-selftest`).

### Política de admisión (lo que ve un cliente)

1. El cliente pide un ticket a `POST /v1/join` (60 s de vida) y lo envía en el saludo `NET_MSG_HANDSHAKE_TICKET` (6).
2. En el hilo del tick, sin BD: estructura y firma → `ticket_malformed`/`ticket_signature`; caducado (`now >= exp`, reloj de pared del anfitrión del motor) → `ticket_expired`; otro mundo → `ticket_world`; **ticket ya usado** (caché de un solo uso, SHA-256 → `exp`) → `ticket_signature`; tope de admitidos o cola llena → `server_full` (no quema el ticket).
3. En el hilo de admisión, con BD: cuenta baneada (re-comprobada en **cada** admisión) → `banned`; BD caída o lenta → `unavailable` (**falla cerrada**; el ticket queda quemado: pedir otro); si no, la fila viva del personaje (o una nueva `'{}'`) manda; el `chr` del ticket es solo una pista.
4. Ack `accepted=1` + avatar construido en la misma vuelta; si la carga del personaje falla (versión nueva, datos inválidos, colisión de id…), un **segundo** ack `accepted=0 unavailable` y desconexión, con la fila intacta.
5. **Una conexión por cuenta**: la más reciente gana; la anterior se guarda, recibe el ack `replaced` y se desconecta (dato ENet 9).

### Cliente de prueba `cataclysm-probe`

```sh
printf '%s\n' "$TICKET" | build-client/src/cataclysm-probe.exe --host 127.0.0.1 --port 7777
# ADMITTED player_id=3      (código 0)   |   REJECTED banned   (código 1)   |   ERROR connection timed out (código 3)
```

Objetivo CMake propio (con `NET=ON`, independiente de `DB`; sin SDL ni objetos del motor: solo ENet, `net_ticket_client.cpp` y las cabeceras del cable). El ticket entra por la **entrada estándar** (primera línea; nunca argv ni entorno) y nunca se imprime. `--timeout-ms N` (20000) acota conexión y respuesta; `--settle-ms N` (1500) es la espera tras el ack aceptado para detectar «aceptado y luego negado» (se informa como `REJECTED <motivo>`). `--hold-sec N` deja la conexión abierta tras `ADMITTED` e imprime `EVENT replaced`, `EVENT denied <motivo>`, `EVENT character_died <uuid>` (mensaje 20), `EVENT disconnected data=N (<motivo>)` y `HOLD_END connected|disconnected`; con `--until-eof` además termina (desconexión ordenada) cuando su entrada estándar llega a EOF. Uso incorrecto → código 2.

### `make e2e-engine` y `make e2e-engine-faults`

`infra/e2e/e2e-engine.sh [--faults] [--keep-logs]`. Necesita la pila sana y **ya compilados** `cataclysm-server.exe` (`DB=ON`) y `cataclysm-probe.exe` (si falta alguno, o el servidor no es `DB=ON`, o ya hay un `cataclysm-server.exe` en marcha, se niega con un mensaje claro). Arranca el motor con `--db --world-slug valle-muerto` contra la base de **desarrollo** `cdda` (es la que usa el gateway) vía `engine-env.sh`, con un `--user-dir` nuevo (`.e2e-engine-user-<hex>/`, git-ignorado), puerto UDP aleatorio, `--save-interval-sec 5` y **nunca** los ganchos de prueba de la Task 10.

| Paso | Qué comprueba |
|---|---|
| `prereq`, `snapshot`, `budget` | requisitos; barrido de restos `e2eeng\_%`; **instantánea** de `cdda` (recuentos + md5 de todas las filas de 7 tablas); presupuesto del gateway leído en Redis |
| `register_*`, `login_*`, `engine_ready` | dos cuentas desechables `e2eeng_<hex>_a/_b` (en paralelo con el arranque del motor); `Server ready` + `persistencia activa` |
| `join_expiry`, `join_t1` | dos tickets de A con ≥ 1 s entre ellos (sin `jti`, dos join en el mismo segundo darían el mismo ticket); se registra el desfase aproximado reloj del gateway − reloj del anfitrión |
| `probe_tampered` | un carácter del payload cambiado → `REJECTED ticket_signature` |
| `probe_admitted`, `engine_avatar_new`, `row_created` | ticket válido → `ADMITTED`; el motor crea el personaje (`origen new`) y lo guarda al crear (`savegame_version` 39) |
| `probe_reused`, `engine_reuse_logged`, `a1_still_connected` | el **mismo** ticket otra vez → `REJECTED ticket_signature` («ticket ya usado» en el registro) sin echar al conectado |
| `ban_b`, `probe_banned` | ticket de B pedido **antes** de marcar `banned` (solo esa cuenta desechable) → `REJECTED banned` |
| `probe_second`, `first_replaced`, `engine_same_character` | segunda conexión de A → la primera recibe `EVENT replaced`; la nueva sigue con el **mismo** personaje |
| `probe_expired` | el primer ticket, sin usar, pasado su `exp` (≥ 61 s) → `REJECTED ticket_expired` |
| `signal_delivered`, `graceful_exit`, `writer_lost_0`, `world_saved_exit_0`, `row_saved_on_stop`, `hold_disconnected_on_stop`, `audit_shutdown_save` | `kill -INT` real → `shutdown requested (SIGINT / Ctrl+C)`, salida, `escritor detenido: lost=0`, `world saved`, `exit code 0`, `saved_at` posterior a la señal y versión mayor, el conectado ve la desconexión, una fila `character_shutdown_save` |
| `no_secrets_in_logs` | en todos los registros del motor y salidas del probe: `TICKET_SECRET`, la contraseña del motor, `postgresql://` y cada token/ticket aparecen 0 veces (control positivo: el id de cuenta de A aparece) |
| `cleanup_*` | postgres de vuelta si se tocó, probes y motor parados (Ctrl+C; `kill -9` si no sale), filas propias borradas, `world_clock` restaurado (`current_turn` y `updated_at`), **instantánea idéntica** a la inicial, 0 procesos propios vivos (por PID de Windows), `--user-dir` borrado |

`e2e-engine-faults` añade, antes de la parada ordenada (2 arranques del motor, ≈ 10-12 min):

| Paso | Qué comprueba |
|---|---|
| `join_outage` | un ticket pedido **antes** de tocar postgres (el gateway también necesita la BD) |
| `pg_pause`, `pause_detected`, `pause_tick_continues`, `pause_recovers` | `docker compose pause postgres` 45 s con A conectado: desde la I4 el motor **debe** detectarlo (aviso «base de datos no disponible»/`bd=caida` en ≤ intervalo + 8 + 10 + 5 s, por el plazo de consulta del cliente), el tick sigue (latidos), A sigue y, al descongelar, la versión de A avanza en ≤ 60 s |
| `pg_stop`, `bd_caida`, `admission_unavailable`, `connected_survives`, `tick_continues` | `docker compose stop postgres` (solo ese servicio de `cdda-infra`): latido `bd=caida`, una admisión nueva → `REJECTED unavailable` (latencia medida), A sigue conectado, el turno avanza |
| `a2_disconnect_during_outage`, `save_queued` | A se desconecta con la BD parada: su guardado final queda en cola (`cola>=1`) |
| `pg_start`, `queued_save_lands`, `bd_ok_again` | `docker compose start postgres`: el guardado en cola se escribe (versión y `saved_at` avanzan), latido `bd=ok` |
| `probe_a3_admitted`, `kill9`, `kill9_loss_bound`, `row_intact_after_kill`, `stale_lock_removed` | reconexión con ticket nuevo (si la primera admisión tras la vuelta da `unavailable` —conexión de admisión obsoleta, ver medidas— se reintenta **una** vez con otro ticket y se informa), `kill -9` del motor con A conectado: el último guardado tenía ≤ intervalo + 5 s, la fila queda intacta (misma versión, viva), se retira el cerrojo obsoleto |
| `engine_restart`, `probe_a4_admitted`, `restored_from_row` | rearranque sobre el mismo mundo; A entra `origen row` con la versión de la fila y en la **posición de la fila** (o, si esa posición quedó fuera de la burbuja del mundo recargado, junto al primario con el aviso «la posición guardada … está fuera de la burbuja») |
| `frozen_graceful_stop`, `row_intact_after_frozen_stop`, `engine_restart_2`, `probe_a5_admitted`, `a5_same_character` | (I4) `docker compose pause postgres` y `kill -INT` con A conectado: el motor **sale** en ≤ 60 s (`escritor detenido: lost=N`, `exit code 0`; cota documentada ≤ 49 s + guardado del mundo); al descongelar la fila sigue viva con versión ≥ la previa; tercer arranque y A entra `origen row` para la parada sana de la sección final |

Postgres siempre se descongela/arranca de nuevo en el `trap` (EXIT/INT/TERM); nunca `down`, `rm`, `-v` ni `prune`. **Excepción a «pruebas solo en `cdda_test`»**: como el gateway está cableado a `cdda`, este recorrido (igual que `make e2e`) escribe filas desechables en `cdda`; no modifica ninguna fila ajena (lo demuestra la instantánea idéntica, que también fallaría si alguien más usara el gateway a la vez) y restaura el reloj de `valle-muerto`. No se niega a correr si hay cuentas ajenas. **Presupuesto del gateway**: 9 peticiones (aceptación) o 13-15 (con fallos, desde la I4), un login por usuario. Con fallos son 3 arranques del motor (≈ 16 min).

### Medidas reales (2026-11-25, Windows 10 + Docker Desktop, `make e2e-engine-faults`)

| Situación | Lo observado |
|---|---|
| Arranque del motor | mundo nuevo 157-242 s; mundo existente recargado 195 s (con ≈ 1-1,7 GB libres) |
| Admisión normal | rechazos en el tick (`ticket_signature`) ≈ 0,5 s de ida y vuelta del probe; `banned` (con consulta) 0,25-0,6 s |
| PostgreSQL **congelado** 45 s (`docker compose pause`) | el motor **no lo detecta**: ni `bd=caida` ni aviso del escritor en 45 s; el tick sigue (latidos), el conectado sigue; al descongelar las escrituras continúan sin reintentos. La cota por keepalive de libpq (descrita en «El motor y PostgreSQL») **no se observó** con `pause`. Explicación probable, **no verificada**: con Docker Desktop el par TCP del motor es el **proxy de puertos** de Docker, que sigue vivo y responde a los keepalive. Con un servidor así congelado no hay cota demostrada: la escritura en curso espera en su hilo (nunca en el tick). No se probó una congelación de más de 45 s, ni Linux, donde habría que comprobar si `tcp_user_timeout` la acota (I4) |
| PostgreSQL **parado** (`docker compose stop`, parada rápida) | `docker compose stop` 1,4-1,8 s; las conexiones se cierran (FIN/RST: no interviene el keepalive); el escritor lo nota en su siguiente escritura (`could not receive data from server: Software caused connection abort`) y el latido marca `bd=caida` 5-8 s después; reconexiones con `Connection refused` y espera exponencial (0,5 → 4 → 10 s) |
| Admisión con la BD parada | `REJECTED unavailable` en ≈ 0,5 s (falla cerrada; el conectado no se ve afectado; el turno sigue avanzando) |
| Vuelta de PostgreSQL | postgres y gateway sanos 8-9 s tras `docker compose start`; los guardados en cola escritos 9-10 s tras `start` (versión y `saved_at` avanzan); `bd=ok` en el siguiente latido |
| Primera admisión tras la vuelta | en una de dos ejecuciones dio `unavailable` (la conexión del hilo de admisión murió durante la parada y la primera consulta la encontró rota: falla cerrada y reconecta); el reintento con un ticket nuevo entró. En la otra entró al primer intento |
| `kill -9` con un jugador conectado (intervalo 5 s) | último guardado de la fila 1 s antes de matar; la fila queda viva y con la misma versión; tras retirar `server.lock` y rearrancar, el personaje entra `origen row` con esa versión. **El mundo** vuelve a su último guardado en disco: si la posición guardada queda fuera de la nueva burbuja, el personaje aparece junto al primario (aviso en el registro) |
| Parada ordenada (`kill -INT`) | salida en ≈ 1 s con la BD sana, `lost=0`, guardado final con `saved_at` posterior a la señal |

**I4 (Task 3, 2026-12-01): plazo de consulta del cliente contra un PostgreSQL congelado de verdad** (`docker pause` del postgres de `cdda-infra`, binario Linux `libpq` 17.12, `make -C infra engine-deadline-freeze`): por la red de compose (`VIA=red`) `select 1` vuelve a los 8003 ms sin SQLSTATE, la reconexión con la base congelada falla a los 5001 ms y al descongelar reconecta en 30 ms; por el **proxy de puertos de Docker Desktop** (`VIA=anfitrion`, el caso que en I3 no se detectaba) 8001 ms, 5002 ms y 59 ms. El `db_writer` real (servidor de juguete) avisa a los ≈ 8,0 s y escribe lo encolado ≈ 0,2 s después de descongelar. **Pendiente de ejecutar**: `make e2e-engine-faults` con el binario de Windows (pasos `pause_detected`, `pause_recovers`, `frozen_graceful_stop`), que además escribe en `cdda`.

### Límites conocidos al cerrar I3

- **Una conexión por cuenta** y mundo (la más reciente gana: `replaced`).
- **Tickets de un solo uso** (Ruling 17): el segundo uso da `ticket_signature`; un ticket que llegó a encolarse queda quemado aunque la admisión termine en `unavailable` (pedir otro). **Carrera previa al uso**: quien capture el ticket en la red (UDP en claro) y lo presente **antes** que el cliente legítimo entra él; solo lo cierra cifrar el transporte o ligar el ticket a una clave del cliente. **Sin `jti`/`iat`**: dos `/v1/join` de la misma cuenta en el mismo segundo producen el mismo ticket (esperar ≥ 1 s); seguimiento entre Go y C++.
- **UDP en claro** (ENet sin cifrar) y HTTP sin TLS: ver «Seguridad pospuesta».
- **Desfase de reloj**: el gateway firma con el reloj de la VM de Docker y el motor caduca con el del anfitrión; un desfase se come parte de los 60 s (el motor registra el margen `exp - now` y avisa si el ticket parece venir del futuro o le quedan < 5 s). Para medirlo: `docker run --rm alpine date -u +%s` frente a `date -u +%s` del anfitrión (ese comando no se ejecutó en este cierre); `make e2e-engine` imprime una estimación con el `expires_at` del join (≈ 0 s en las ejecuciones de I3, resolución de 1 s).
- **Despawn inmediato + *handoff* de 600 s en memoria**: un jugador desconectado desaparece del mundo al instante y su reconexión en los 10 min siguientes continúa del estado en memoria. **Pendiente del visto bueno del usuario** (su decisión era «desaparece a los 60 s»; Ruling 19). Cambio mínimo si se prefiere: temporizador por sesión antes de `depart()`.
- **Sin regeneración de HP con `--db` hasta que haya entrada real**: la compensación de la curación provisional anula la curación del paso del mundo (ver «Muerte»); se quita junto con la curación provisional en la etapa con control real.
- **Actividades con objetivos sin resolver tras recargar** (objetivos dentro de contenedores o «en una persona»): se cancelan al cargar; se pierde la actividad, no el objeto.
- **Datos fuera de `avatar::store`** (kill tracker, estadísticas, logros, mensajes, memoria del mapa) no se persisten por personaje.
- **Apagado** (corregido en I4): ≤ 52 s + guardado del mundo si la base contesta o la conexión da error (la cifra de I3, ≈ 42 s, omitía `reader.stop()`) y ≤ 49 s con la base congelada (plazo de consulta del cliente). Un `kill -9` con la base sana pierde como mucho el último intervalo de guardado más la cola sin escribir; con la base congelada, todo lo posterior al último guardado confirmado de cada fila, incluidas las muertes y la auditoría en cola, y el mundo en disco no se guarda (por eso el `stop_grace_period` debe cubrir la cota).
- **BD congelada (no caída): RESUELTO en I4 (Task 3) con salvedades.** Con el plazo de consulta del cliente (8 s) y el de conexión (5 s, total) ninguna consulta, reconexión ni apagado espera sin cota; el escritor detecta la congelación en su siguiente escritura y se recupera al descongelar (medido arriba). Salvedades: (1) la resolución del nombre del host (`getaddrinfo`) queda fuera del plazo; (2) una sentencia enviada entera antes de congelar puede **aplicarse al descongelar** (resultado desconocido, como una conexión perdida): los guardados y muertes versionados lo resuelven, una auditoría puede duplicarse; (3) sin `PQcancel`: el backend abandonado sigue en el servidor hasta que ve el cierre (al descongelar); (4) una consulta legítima que tarde más de 8 s **en total** (envío + ejecución + respuesta) se corta: no se espera ninguna así (`statement_timeout` = 5 s, filas ≤ 2 MiB, red local); (5) la prueba de extremo a extremo con el motor completo (`e2e-engine-faults`) y la compilación de Windows están pendientes de ejecutar.
- **Primera admisión tras una caída de la BD**: puede rechazarse con `unavailable` aunque la BD ya esté sana, y ese ticket queda **quemado**: el cliente debe pedir otro (observado en una de dos ejecuciones).
- Sin cerrojo de mundo en la BD (un motor por `--world-slug`), una sola burbuja por servidor, `next_item_uid` solo se sube al cargar cada avatar.

### Lo que queda para I4

- **Contenedor Linux del motor** (imagen propia, `fork/exec`/`SIGKILL` ya soportados en los autotests), con **UDP publicado** en compose y `engine_address` sembrada.
- **`stop_grace_period`** que cubra el presupuesto de apagado (≥ 52 s + guardado del mundo; con margen, 60-90 s; con el plazo de consulta del cliente cubre también la base congelada) y que la señal de parada sea SIGINT o SIGTERM (ambas valen en Linux).
- **libpq estático con `DYNAMIC_LINKING`**: en Linux con `DYNAMIC_LINKING=OFF` el proyecto fija `-static` y la rama no-WIN32 encontraría `libpq.a` (faltan GSSAPI/LDAP/SSL, `getaddrinfo` avisa con glibc estática): usar `DYNAMIC_LINKING=ON` en el contenedor o una lista `pkg-config --static` completa.
- **`.dockerignore` del motor** (el contexto del repositorio es enorme: excluir `build*`, `.git`, `*-user-*`, datos de prueba).
- **Endurecimiento**: TLS/DTLS (cierra la carrera previa al uso del ticket), `jti`/`iat` en el ticket, `sslmode=verify-full` (o socket) en `DATABASE_URL` fuera del bucle local, `tcp_user_timeout` (solo Linux) sigue como complemento para conexiones ociosas (la BD congelada ya la acota el plazo de consulta del cliente), límite por IP en el borde para pares ENet a medio abrir, proxy de confianza para la IP real, avisos limitados con Redis caído.
- **Alpine con soporte** (o distroless) para la imagen del gateway (hoy `alpine:3.20`, sin parches).
- **Primera admisión tras una caída de la BD**: hoy puede dar un `unavailable` espurio (conexión obsoleta del hilo de admisión, medido arriba); arreglo barato: ante un fallo de clase conexión en la primera lectura (`check_account`, sin escrituras), reconectar y repetirla una vez.
- Copia del **mundo del motor** (volumen) junto al `pg_dump`, cerrojo de mundo en la BD, Job Object / grupo de procesos para los hijos de los autotests.

### Lo que falta para jugar con gráficos

- **Puerta de dos avatares del plan stage-1 (Tasks 5-7, en pausa)**: la prueba de dos avatares controlados en el mismo mundo.
- **Cliente ligero con entrada y tiles**: hoy el único cliente del modo `--db` es `cataclysm-probe` (solo admisión, sin entrada ni dibujo). Falta un cliente que pida el ticket al gateway (login + join), envíe acciones de entrada al servidor y dibuje el estado con tiles; y en el servidor, aplicar esa entrada a cada avatar (lo que permitirá quitar la curación provisional y su compensación).

## Mundo por defecto

La migración `000002_default_world` crea el mundo `valle-muerto` (nombre "Valle Muerto", `engine_address` `127.0.0.1:7777`, `pvp` false, `max_players` 8, `status` `active`) y su fila en `world_clock` con `current_turn` 0. El `up` usa `on conflict ... do nothing`: ejecutarlo varias veces (incluso directamente con `psql`, sin `migrate`) no duplica filas ni falla.

```sh
make -C infra seed ENGINE_ADDRESS=host:puerto   # actualiza worlds.engine_address de 'valle-muerto'
make -C infra seed ENGINE_ADDRESS=127.0.0.1:7777   # restaura el valor por defecto
make -C infra seed ENGINE_ADDRESS=host:puerto SEED_DB=cdda_test   # en otra base (por defecto POSTGRES_DB)
```

`SEED_DB` (solo en la línea de comandos de make; segundo argumento de `infra/db/seed.sh`) elige la base; se valida con `^[a-z][a-z0-9_]{0,62}$` antes de tocar nada. `schema_test.sh` lo usa para sembrar la base de pruebas sin tocar la de desarrollo.

`make seed` valida la dirección ANTES de ejecutar nada: debe cumplir `^[A-Za-z0-9._-]+:[0-9]{1,5}$` (host no vacío con letras, dígitos, `.`, `_`, `-`) y el puerto debe estar entre 1 y 65535. Si no, imprime un error en español, sale con código distinto de cero y no toca la base. El valor se pasa a `psql` como variable (`-v addr=...`, usada como `:'addr'`), nunca concatenado en el SQL, y el `Makefile` lo entrega al script `infra/db/seed.sh` como argumento entrecomillado del shell; una cadena como `x'; drop table worlds; --:1` se rechaza en la validación y, aunque llegara a `psql`, se guardaría como texto literal (ambas cosas están en `schema_test.sh`). Si el mundo `valle-muerto` no existe (migraciones no aplicadas) el script falla con un mensaje claro.

El `down` de `000002` borra el reloj y el mundo `valle-muerto`. Si ya hay personajes en ese mundo, `characters.world_id` es `on delete restrict`: el `delete` falla (23503), la transacción se revierte (el mundo, su reloj y los personajes siguen intactos) y `make migrate-down` termina con error. Efecto secundario de `golang-migrate`: la migración queda marcada como "dirty"; tras comprobar que no se perdió nada, hay que limpiarlo con `migrate ... force 2` (la versión que sigue aplicada) antes de volver a usar `migrate`. Desde `000003` ese caso ya no llega a `migrate`: la guarda de `make migrate-down` se niega antes si hay cualquier personaje. Para revertir todo el esquema hay que ejecutar `make migrate-down CONFIRM=yes` tres veces (cada vez deshace solo la última migración).

## Gateway

Servidor HTTP en Go 1.27 (`infra/gateway`, módulo `github.com/cdda-coop/infra/gateway`). Rutas actuales: `GET /healthz`, `POST /v1/register`, `POST /v1/login`, `POST /v1/refresh`, `POST /v1/logout`, `GET /v1/worlds` y `POST /v1/join`, todas con límite de peticiones en Redis (ver «Límite de peticiones»). El binario tiene además el subcomando `gateway verify-ticket` (ver más abajo). Go no hace falta en el equipo: se compila y se prueba dentro de Docker.

Versión de Go: el plan partía de Go 1.22, pero está fuera de soporte y las versiones actuales de `golang.org/x/crypto`, `golang-jwt/jwt/v5` y `go-redis/v9` exigen Go ≥ 1.23 (`golang.org/x/crypto` v0.59 ya pide Go ≥ 1.26); además, publicado Go 1.27, Go 1.25 también queda fuera de soporte (Go solo mantiene las dos últimas versiones). Con `GOTOOLCHAIN=local` (el Dockerfile nunca descarga otra versión) eso sería un fallo de compilación. Por eso la imagen de build/test es `golang:1.27-alpine` (la estable más reciente el 2026-11-22) y `go.mod` declara `go 1.27`. Volver atrás es cambiar esas dos líneas.

```sh
make -C infra up      # construye la imagen del gateway si cambió (--build) y levanta postgres, redis y gateway
make -C infra test    # go test -p 1 ./... dentro del servicio gateway-test (perfil test)
curl -i http://127.0.0.1:8080/healthz
```

- `make up` arranca el gateway solo cuando `postgres` y `redis` están `healthy` (`depends_on: service_healthy`) y espera a que el propio gateway esté `healthy` (healthcheck `wget -qO- http://127.0.0.1:8080/healthz` cada 5 s).
- `make test` hace antes `migrate-test` (crea y migra `cdda_test` si hace falta), reconstruye la imagen de pruebas (`--build`) y ejecuta `go test -p 1 -count=1 ./...` contra la base de **pruebas** `cdda_test` (rol `cdda_gateway` como sistema bajo prueba y el propietario solo para fixtures: ver «Pruebas Go: dos conexiones») y el Redis de compose por la red interna (necesita la pila arriba; el contenedor se borra al acabar). `-p 1` ejecuta los paquetes en serie, porque las pruebas que usan la base real la comparten. La caché de compilación de Go vive en el volumen `cdda-infra_gotestcache` (se puede borrar sin perder nada; `make clean CONFIRM=yes` también lo borra).
- Equivalente sin `make` (PowerShell, desde `infra`): `docker compose up -d --wait --build` y `docker compose --profile test run --rm --build gateway-test`.

### `/healthz`

- `200 {"status":"ok"}` si PostgreSQL responde a un `Ping` en menos de 2 s.
- `503 {"error":"unavailable"}` si no. El proceso no se cae: al volver PostgreSQL vuelve a responder 200 sin reiniciar (comprobado con `docker compose stop postgres` / `start postgres`). Mientras PostgreSQL está caído el contenedor pasa a `unhealthy`, pero compose no lo reinicia.
- `/healthz` también pasa por el límite global por IP (no está exento): con Redis caído responde `503 {"error":"unavailable"}` (el contenedor pasa a `unhealthy` y vuelve a `healthy` solo cuando Redis vuelve), y más de 60 peticiones por minuto desde una IP reciben `429`. Ver «Límite de peticiones».
- Cualquier otra ruta o método: `404 {"error":"not_found"}`. Un pánico en un handler se convierte en `500 {"error":"internal"}`.
- Todos los cuerpos de petición están limitados a 4 KiB (middleware con `http.MaxBytesReader`): un `Content-Length` mayor recibe `413 {"error":"payload_too_large"}` sin llegar al handler; un cuerpo sin `Content-Length` se corta al leerlo y el handler debe responder 413.

### `POST /v1/register`

Cuerpo JSON `{"username":"...","password":"..."}` (máximo 4 KiB).

| Respuesta | Cuándo |
|---|---|
| `201 {"account_id":"<uuid>"}` | cuenta creada |
| `400 {"error":"bad_request"}` | cuerpo vacío, JSON malformado, `null` o algo que no es un objeto, tipo erróneo (p. ej. `"username":123`), **campos desconocidos** (p. ej. `email`) o **cualquier dato detrás** del objeto (basura, un segundo objeto); solo se admiten espacios al final |
| `400 {"error":"invalid_username"}` | el usuario no cumple las reglas (se comprueba antes que la contraseña) |
| `400 {"error":"invalid_password"}` | la contraseña no cumple las reglas (o falta) |
| `409 {"error":"username_taken"}` | ya existe una cuenta con ese usuario, sin distinguir mayúsculas |
| `413 {"error":"payload_too_large"}` | cuerpo de más de 4 KiB, con o sin `Content-Length` (si falta, el handler lee el resto, como mucho 4 KiB, antes de decidir entre 400 y 413) |
| `415 {"error":"unsupported_media_type"}` | falta `Content-Type: application/json` (ver la regla de Content-Type más abajo) |
| `503 {"error":"unavailable"}` | PostgreSQL no responde; o no hubo turno de hash en 3 s (cabecera `Retry-After: 1`); o el cliente se fue antes de crear la cuenta |
| `500 {"error":"internal"}` | no se pudo calcular el hash (sin entropía; no debería ocurrir) |

Ninguna respuesta lleva detalles internos. Las peticiones inválidas (400/413) no tocan la base de datos (lo comprueba `TestRegisterInvalidInputs`). Otro método sobre la ruta da `404 {"error":"not_found"}`.

```sh
curl -i -X POST http://127.0.0.1:8080/v1/register -H 'Content-Type: application/json' -d '{"username":"Ana_1","password":"una contraseña larga"}'
```

Reglas:

- **Usuario**: se pasan a minúsculas SOLO las letras ASCII `A`-`Z` y el resultado debe cumplir `^[a-z0-9_]{3,32}$`. Se guarda ya normalizado (`Ana_1` → `ana_1`); `Ana_1` y `ana_1` son la misma cuenta (además, el índice único de la base es `lower(username)`). Cualquier carácter no ASCII se **rechaza**, nunca se pliega: `ñandú`, `ſam` (s larga), `Kelvin` con el signo Kelvin `K` (U+212A), letras de ancho completo `ａｂｃ`, cirílicas parecidas o espacios de ancho cero dan `invalid_username`. Los espacios no se recortan: `" ana"` es inválido.
- **Contraseña**: de 8 a 128 **caracteres** (puntos de código Unicode, no bytes): `ññññññññ` (8 caracteres, 16 bytes) vale; 7 caracteres o 129 no. Debe ser UTF-8 válido (el decodificador JSON ya sustituye los bytes inválidos). Se hashea tal cual: sin recortar espacios ni normalizar Unicode (una contraseña escrita en NFC y la misma en NFD son distintas). 128 caracteres son como mucho 512 bytes.

Hash de la contraseña (`internal/auth`):

- argon2id con `t=1`, `m=65536` KiB (64 MiB), `p=4`, clave de 32 bytes y sal aleatoria de 16 bytes (`crypto/rand`); formato PHC `$argon2id$v=19$m=65536,t=1,p=4$<sal>$<hash>` con base64 estándar sin relleno. La contraseña en claro no se guarda ni se registra nunca.
- La verificación lee los parámetros **del propio hash** (no de las constantes), compara en tiempo constante y rechaza sin pánico los hashes mal formados o no soportados (otro algoritmo, versión distinta de 19, campos de más o de menos, base64 inválido, `t=0`, `p=0`). Para que un hash manipulado en la base no agote la memoria, al leerlo se exige `m ≤ 131072` KiB (128 MiB), `t ≤ 3`, `p ≤ 16`, sal de 8 a 64 bytes y clave de 16 a 64 bytes (las longitudes de sal y clave se comprueban sobre el texto base64 antes de decodificarlo). Los parámetros de producción (`m=65536`, `t=1`) quedan dentro de esos topes.
- **Límite de hashes simultáneos**: cada operación argon2id reserva 64 MiB, así que el servidor deja como mucho `min(número de CPU, 4)` operaciones a la vez (semáforo `argonSem`); las demás esperan turno **como mucho 3 s** (`argonWaitTimeout`). Si en ese tiempo no hay hueco, reciben `503 {"error":"unavailable"}` con `Retry-After: 1`, sin calcular el hash ni tocar la base. Con 4 CPU el pico es 4 × 64 MiB = 256 MiB aunque lleguen cientos de registros a la vez. El login usa el mismo semáforo y el mismo plazo (ver `POST /v1/login`).
- La espera necesita su propio plazo porque en `net/http` el contexto de la petición (`r.Context()`) **solo se cancela si el cliente cierra la conexión**: `WriteTimeout` solo fija un plazo para escribir la respuesta, y `ReadTimeout` deja de aplicarse una vez leído el cuerpo. Sin ese plazo, un cliente que mantiene la conexión abierta esperaría lo que tardase la cola. Además, justo después de conseguir el hueco se vuelve a comprobar el contexto (si el cliente ya se fue, se libera y no se calcula el hash), y tras el hash se comprueba otra vez antes del `INSERT`, para no crear una cuenta que el cliente no sabrá que existe. El hueco se libera siempre con `defer`.

Auditoría: cada registro correcto añade una fila a `audit_log` con `event_type='register'`, `actor` = usuario normalizado, `world_id` nulo y `payload` `{"account_id":"<uuid>"}` (nunca la contraseña ni el hash). Si esa inserción falla, la cuenta ya está creada: se responde `201` igualmente y se registra un aviso (`level=WARN`, con el evento, el `account_id` y el error, sin secretos). La inserción usa su propio plazo (3 s), así que se guarda aunque el cliente corte la conexión justo después de crear la cuenta.

Concurrencia: dos registros simultáneos del mismo usuario los resuelve el índice único de PostgreSQL (`accounts_username_lower_uidx`): uno recibe `201` y el resto `409`, nunca `500` (el SQLSTATE `23505` sobre ese índice se traduce a `ErrUsernameTaken`; lo prueban `TestRegisterConcurrentSameUsername`, con 20 goroutines, y `TestCreateAccountConcurrent`).

### Regla de Content-Type (todas las rutas POST JSON)

`/v1/register`, `/v1/login`, `/v1/refresh`, `/v1/logout` y `/v1/join` exigen **exactamente una** cabecera `Content-Type` cuyo tipo sea `application/json` (sin distinguir mayúsculas); el único parámetro admitido es `charset=utf-8` (también sin distinguir mayúsculas, con o sin comillas). Si no, responden `415 {"error":"unsupported_media_type"}` **antes de leer el cuerpo**: sin hash, sin consultar la base y sin tocar sesiones. Se rechazan, entre otros: sin cabecera, vacía, `text/plain`, `application/x-www-form-urlencoded`, `multipart/form-data`, `application/json; charset=latin1`, `application/json; foo=bar`, `application/jsonp`, `application/*` y dos cabeceras `Content-Type`. Motivo: un formulario HTML de otro sitio puede enviar `text/plain` sin preflight CORS (CSRF de login o registro), pero no `application/json`. Un cuerpo con `Content-Length` de más de 4 KiB recibe antes el `413` del middleware de tamaño. En `/v1/logout` y `/v1/join` se comprueba primero el Bearer (401) y después el Content-Type.

### Tokens y sesiones

- **Access token**: JWT firmado con HS256 y `JWT_SECRET`, vida de **15 min** (`expires_in: 900`), claims exactamente `sub` (account_id), `iat` y `exp`. Al validarlo solo se acepta HS256 (`WithValidMethods`; se rechazan `none`, HS384/HS512 aunque usen el secreto correcto, y cualquier algoritmo asimétrico), sin margen de reloj (`exp <= ahora` es caducado; un `iat` en el futuro se rechaza) y se exigen `sub`, `exp` e `iat`. **`sub` debe ser un UUID canónico** (Ruling 10): 36 caracteres, hexadecimal en **minúsculas**, guiones en 8-4-4-4-12, exactamente la forma de `id::text` de PostgreSQL. Las mayúsculas, llaves, `urn:uuid:`, espacios o cualquier otra cosa se rechazan como un token inválido más (401 en `RequireAuth`), aunque la firma sea correcta; así un `sub` raro nunca llega a una consulta SQL tipada. `IssueAccessToken` tampoco firma un `sub` que no sea canónico. Es *stateless*: no se consulta la base al validarlo, así que ni un logout, ni un reuso de refresh (revocación en bloque), ni un baneo invalidan los access tokens ya emitidos: siguen valiendo como mucho 15 min en **todas** las rutas con Bearer. `/v1/join` vuelve a mirar la cuenta en la base, pero solo rechaza cuentas **baneadas o borradas**; no mira las sesiones, así que tras un logout o un reuso un access token robado sigue pudiendo pedir tickets hasta que caduque.
- **Refresh token**: 32 bytes de `crypto/rand` en base64url sin relleno (43 caracteres), vida de **7 días** (`expires_at` = login + 7 días; vale mientras `ahora < expires_at`). En la base solo se guarda su **SHA-256** (`sessions.token_hash`, 32 bytes), nunca el token. Un texto que no tenga esa forma se rechaza sin consultar la base.
- **Rotación**: cada `/v1/refresh` correcto revoca la sesión usada y crea otra con un refresh nuevo, en **una sola transacción** (`RotateSession`): de dos usos simultáneos del mismo refresh solo uno gana.
- **Detección de reuso**: presentar un refresh ya **revocado** (porque se rotó o porque se cerró con logout) se trata como posible robo: `401` y se revocan **todas** las sesiones vivas de la cuenta (también la recién rotada), se registra un aviso y se audita `refresh_reuse_detected`. Perder la carrera de una rotación simultánea cuenta igual como reuso (un cliente que reenvía dos veces el mismo refresh pierde sus sesiones y debe volver a iniciar sesión). Un refresh **caducado** no dispara la revocación en bloque: solo da `401`.
- Los tiempos de caducidad los decide el reloj del gateway (inyectable en las pruebas), no `now()` de PostgreSQL.
- **Revocación acotada a la cuenta** (I3): `store.RevokeSession(ctx, sessionID, accountID)` lleva la propiedad **en el SQL** (`update sessions set revoked = true where id = $1 and account_id = $2 and not revoked`). El logout ya comprueba en Go que el refresh es de la cuenta del Bearer, pero aunque esa comprobación fallara, la sesión de una cuenta nunca podría revocarse a través de otra. Una sesión inexistente, de otra cuenta o ya revocada devuelve **el mismo** `store.ErrNotFound` (sin oráculo); el logout lo trata como el caso idempotente (`204` sin auditoría). Lo fija `TestRevokeSessionRequiresOwner` contra la base real con el rol `cdda_gateway`.
- **Purga de sesiones caducadas** (I3): el gateway borra cada **hora** (`purgeInterval`; la primera pasada **10 s** después de arrancar, `purgeFirstDelay`) las filas de `sessions` con `expires_at < ahora` (`store.PurgeExpiredSessions`, índice `sessions_expires_at_idx`, plazo de 30 s por pasada). La comparación es **estricta**: una sesión que caduca justo en ese instante se conserva hasta la pasada siguiente. Las sesiones **revocadas que aún no han caducado se conservan**: `/v1/refresh` las necesita para reconocer el **reuso** de un refresh rotado o cerrado durante toda su vida (si se borraran antes, un refresh robado y ya rotado pasaría a ser un simple «desconocido» y no dispararía la revocación en bloque); una vez caducadas, presentarlas ya solo daría `401` sin efectos, así que borrarlas no pierde nada. El bucle (`cmd/gateway/purge.go`) se detiene con la señal de apagado (también corta una pasada en curso) y `main` espera a que termine antes de cerrar el pool. Un error nunca lo detiene: se reintenta en la pasada siguiente. Registra **solo recuentos y errores**, nunca ids ni tokens (`purga de sesiones caducadas borradas=N`); con la base caída registra el primer fallo de la racha y luego uno de cada 24 (uno al día), y al volver la base una línea con `fallos_seguidos`. El rol `cdda_gateway` ya tenía `SELECT` y `DELETE` sobre `sessions` (Task 2); no se amplía ningún permiso.

### `POST /v1/login`

Cuerpo JSON `{"username":"...","password":"..."}` (`Content-Type: application/json`).

| Respuesta | Cuándo |
|---|---|
| `200 {"access_token":"…","refresh_token":"…","expires_in":900}` | credenciales correctas; crea una sesión, actualiza `accounts.last_login` y audita `login_ok` |
| `401 {"error":"invalid_credentials"}` | usuario inválido, usuario inexistente, contraseña mala o cuenta `banned` (también un hash guardado ilegible): **respuesta idéntica** |
| `400 {"error":"bad_request"}` | cuerpo vacío, JSON malformado, `null`, campos desconocidos, tipos erróneos o datos detrás (sin verificar contraseña). Un `username` o `password` ausente cuenta como credencial mala (401) |
| `413` / `415` | cuerpo de más de 4 KiB / falta `Content-Type: application/json` |
| `429 {"error":"rate_limited"}` + `Retry-After` | más de 5 intentos en la ventana de 60 s para esa IP y ese usuario, o más de 60 peticiones de la IP (ver «Límite de peticiones»); idéntico exista o no la cuenta, sin verificar contraseña ni consultar la base |
| `503 {"error":"unavailable"}` | PostgreSQL o Redis no responden (Redis caído: `Retry-After: 1`), o no hubo turno de argon2 en 3 s (`Retry-After: 1`, igual para cualquier usuario), o el cliente se fue antes de crear la sesión |

**Garantía de respuesta uniforme** (Review Focus 2): los cuatro casos de fallo dan el mismo código, el mismo cuerpo byte a byte y las mismas cabeceras, y cada uno hace **exactamente una** verificación argon2 a través del mismo semáforo y plazo: contra el hash real si la cuenta existe y, si no existe o el usuario es inválido, contra un **hash señuelo** (una contraseña aleatoria que nadie conoce, calculada una vez al arrancar con los mismos parámetros). Si la cola de argon2 está llena, el 503 sale igual para usuarios conocidos y desconocidos. El usuario se normaliza con las mismas reglas que el registro **antes** de buscarlo: la base usa collation `en_US.utf8`, donde `lower(U&'\212Aadmin')` (el signo Kelvin U+212A seguido de `admin`) vale `kadmin`, así que buscar sin normalizar encontraría otra cuenta; un usuario inválido no se busca en la base. La cuenta baneada se comprueba **después** de verificar la contraseña (mismo coste). Diferencia residual conocida: un usuario inválido se ahorra la consulta `select` a la base (≈ 1 ms frente a los ~100 ms de argon2).

```sh
curl -i -X POST http://127.0.0.1:8080/v1/login -H 'Content-Type: application/json' -d '{"username":"Ana_1","password":"una contraseña larga"}'
```

### `POST /v1/refresh`

Cuerpo JSON `{"refresh_token":"…"}` (`Content-Type: application/json`).

| Respuesta | Cuándo |
|---|---|
| `200` (mismo cuerpo que el login) | refresh vivo de una cuenta no baneada: se rota (el usado queda revocado) |
| `401 {"error":"invalid_token"}` | refresh desconocido, mal formado, caducado, de una cuenta baneada, o ya revocado (reuso: revoca todas las sesiones de la cuenta). La respuesta es la misma en todos los casos |
| `400 {"error":"bad_request"}` | JSON inválido, o `refresh_token` ausente o vacío |
| `503 {"error":"unavailable"}` | PostgreSQL no responde (el refresh no se consume) |

Una cuenta baneada no puede rotar (su sesión no cambia); tampoco puede iniciar sesión.

### `POST /v1/logout`

Requiere `Authorization: Bearer <access token>` y el cuerpo JSON `{"refresh_token":"…"}` con el refresh de la sesión que se quiere cerrar.

| Respuesta | Cuándo |
|---|---|
| `204` sin cuerpo | el refresh pertenece a la cuenta del Bearer: esa sesión queda revocada (solo esa) y se audita `logout`. **Idempotente**: si ya estaba revocada o caducada, también `204` (sin nueva auditoría ni revocación en bloque) |
| `401 {"error":"unauthorized"}` | falta el Bearer o no es válido (ver `RequireAuth`) |
| `401 {"error":"invalid_token"}` | el refresh es desconocido, mal formado o de **otra** cuenta (no se toca); misma respuesta en los tres casos |
| `400 {"error":"bad_request"}` | JSON inválido, o `refresh_token` ausente o vacío |
| `415` / `503` | falta `Content-Type: application/json` / PostgreSQL no responde |

Después del logout, usar ese refresh en `/v1/refresh` cuenta como reuso (revoca el resto de sesiones de la cuenta). El access token sigue siendo válido hasta su caducidad (15 min) en todas las rutas con Bearer, **incluido `/v1/join`** (que no mira las sesiones): el logout no corta la emisión de tickets con ese token.

### `RequireAuth`

Middleware que se aplica **por ruta** (`/v1/logout`, `/v1/worlds` y `/v1/join`), nunca alrededor de todo el servidor: `/healthz` y el `404` siguen sin autenticación. Exige exactamente una cabecera `Authorization` con la forma `Bearer <token>` (esquema sin distinguir mayúsculas, un solo espacio). Si el token es válido deja el `account_id` en el contexto (`api.AccountIDFromContext`); si no (falta, otro esquema, basura, caducado, firma alterada, otro secreto, `alg: none`, un refresh en lugar de un access token…), responde `401 {"error":"unauthorized"}` con `WWW-Authenticate: Bearer`, sin leer el cuerpo. **Limitación conocida**: `RequireAuth` no consulta la base, así que no ve logouts, sesiones revocadas, baneos ni cuentas borradas (un access token sigue valiendo hasta 15 min); solo `/v1/join` re-comprueba la cuenta, porque es la ruta que da acceso al juego, y aun así solo rechaza cuentas baneadas o borradas (no mira las sesiones).

### Auditoría de sesiones

| `event_type` | `actor` | `payload` |
|---|---|---|
| `login_ok` | usuario normalizado | `account_id`, `session_id`, `ip` |
| `login_fail` | usuario normalizado; si el usuario es inválido, el texto fijo `invalid` (nunca lo recibido, que podría ser enorme u hostil) | `reason` (`invalid_username`, `unknown_user`, `wrong_password`, `banned`), `ip` |
| `refresh_reuse_detected` | usuario de la cuenta | `account_id`, `session_id` (la reutilizada), `revoked` (cuántas se revocaron), `ip` |
| `logout` | usuario de la cuenta | `account_id`, `session_id` |
| `join_ticket` | **account id** (uuid) de quien pide el ticket | `world_slug`, `world_id`, `expires_at` (unix), `has_character` (bool). **Nunca el ticket** |

Nunca se guardan contraseñas, tokens ni hashes de tokens. Si la inserción en `audit_log` (o la actualización de `last_login`) falla, la operación sigue adelante y se registra un aviso sin secretos (misma política que el registro). Los registros del gateway tampoco contienen contraseñas, access tokens, refresh tokens ni sus hashes (lo comprueba `TestLoginNeverLogsSecrets`). Los `reason` de `login_fail` son internos: el cliente siempre ve el mismo `invalid_credentials`.

### IP y User-Agent de las sesiones

- `sessions.ip` es el host de la conexión TCP (`RemoteAddr`). **No** se usan `X-Forwarded-For` ni `X-Real-IP`: no hay proxy de confianza delante y el cliente puede falsificarlos. Si algún día se pone un proxy, habrá que decidir cuáles se aceptan. Dentro de Docker, las peticiones que llegan por el puerto publicado aparecen con la IP de la pasarela de la red de Docker, no con la del equipo.
- `sessions.user_agent` es la cabecera `User-Agent` saneada: solo caracteres imprimibles (fuera controles, NUL, bytes UTF-8 inválidos) y truncada a **256 bytes** sin partir caracteres. Vacíos se guardan como `NULL`.

### Variables de entorno

El gateway lee cinco variables, todas obligatorias. Si falta una (o está vacía) no arranca y el error nombra la variable, nunca su valor:

| Variable | Origen |
|---|---|
| `DATABASE_URL` | la construye `docker-compose.yml` con el rol de permisos mínimos (I3): `postgres://cdda_gateway:${GATEWAY_DB_PASSWORD}@postgres:5432/${POSTGRES_DB}?sslmode=disable` (en `gateway-test`, la misma con la base `cdda_test`) |
| `REDIS_URL` | la construye `docker-compose.yml`: `redis://:${REDIS_PASSWORD}@redis:6379/0` |
| `JWT_SECRET` | `infra/.env`; mínimo 32 caracteres |
| `TICKET_SECRET` | `infra/.env`; mínimo 32 caracteres; **distinto** de `JWT_SECRET` |
| `LISTEN_ADDR` | fija en compose: `:8080` dentro del contenedor |

`JWT_SECRET` y `TICKET_SECRET` deben ser **distintos**: si son iguales, el gateway no arranca (`config: JWT_SECRET y TICKET_SECRET deben ser distintos`; el error nombra ambas variables y nunca su valor; `TestLoadEqualSecretsRejected`). Motivo: en I3 `TICKET_SECRET` se copiará al entorno del motor C++, y si coincidiera con `JWT_SECRET` una fuga del motor permitiría falsificar access tokens de cualquier cuenta.

Las URL llevan las contraseñas sin escapar: por eso las de `infra/.env` deben ser alfanuméricas (`openssl rand -hex 24`; `GATEWAY_DB_PASSWORD` y `ENGINE_DB_PASSWORD` las genera `make roles`). Generar los secretos del gateway con `openssl rand -hex 32` (64 caracteres) y añadirlos a `infra/.env`; con los `CAMBIAME` de `.env.example` el gateway se niega a arrancar por ser demasiado cortos. `GATEWAY_PORT` (opcional, por defecto `8080`) cambia el puerto del host, siempre en `127.0.0.1`. Como con el `migrator`, las URL con contraseña son visibles con `docker inspect` (aceptado en local). El gateway no escribe en sus registros ni secretos ni cuerpos de petición.

### Imágenes y apagado

- `infra/gateway/Dockerfile` tiene las etapas `test` (sobre `golang:1.27-alpine`, solo para `make test`), `build` (cachés de módulos y de compilación de BuildKit, `--mount=type=cache`) y `runtime` (`alpine:3.20` con el binario estático, usuario sin privilegios `gateway` uid 10001, unos 22 MB). **Aviso**: `alpine:3.20` está fuera de soporte desde abril de 2026 (sin parches de seguridad); se migrará en I4 a una Alpine con soporte o a una imagen distroless con el healthcheck escrito en Go. En I2 no se cambia.
- `docker compose stop gateway` envía `SIGTERM`: el gateway deja de aceptar conexiones, termina las peticiones en curso (hasta 10 s), cierra el pool de PostgreSQL y sale con código 0.

### Límite de peticiones

**Desviación de la spec (§7.1)**: la spec decía que Redis guardaría las «sesiones». No es así: las sesiones (refresh tokens hasheados, rotación, revocación) viven en **PostgreSQL** (tabla `sessions`, §5 de la spec), con transacciones y auditoría. Redis lo usa **solo el gateway**, y solo para el límite de peticiones (contadores desechables que caducan solos).

Dos limitadores sobre Redis (`internal/ratelimit`, `go-redis/v9`), ambos con **ventana fija de 60 s**:

| Limitador | Dónde | Clave lógica | Límite |
|---|---|---|---|
| Global por IP | middleware de **toda** petición: dentro del `recover`, **antes** de leer el cuerpo, del 413, del 415, del 404 y de `RequireAuth`. Cubre todas las rutas (`/healthz`, `/v1/refresh` y rutas inexistentes incluidas) | `ip:<ip>` | 60 peticiones |
| Login por IP y usuario | dentro de `POST /v1/login`, **después** de leer el JSON y normalizar el usuario y **antes** de buscar la cuenta y de verificar la contraseña | `login:<ip>:<usuario normalizado>` (o `login:<ip>:invalid` si el usuario no es válido) | 5 intentos |

- **Clave en Redis**: `rl:` + clave lógica + `:` + número de ventana (`floor(unix / 60)`), p. ej. `rl:login:172.26.0.1:ana_1:29900880`. Cada ventana tiene su propio contador; el reloj del gateway decide la ventana (en las pruebas se inyecta). El `INCR` y el `PEXPIRE` (TTL de 2 ventanas, solo para que Redis borre contadores viejos) van en **un único script Lua, atómico**: una caída entre los dos no puede dejar una clave sin TTL, y si el script encuentra una clave huérfana sin TTL se lo pone (`TestKeyAlwaysHasTTL`, `TestCrashBetweenIncrAndExpire`). Una clave sin TTL no bloquearía a nadie (el número de ventana forma parte de la clave, así que la ventana siguiente usa otra): solo dejaría memoria sin liberar en Redis.
- **Sin inyección en la clave**: el usuario normalizado solo puede contener `[a-z0-9_]` (3-32), el marcador `invalid` es fijo y la IP sale de `netip` (forma canónica) o es el texto fijo `unknown`. Nunca entra texto del cliente sin validar. (`invalid` coincide con un usuario real posible llamado `invalid`; como la clave lleva también la IP, compartir cubo solo afecta a los intentos de esa misma IP: inocuo.)
- **Todas las peticiones cuentan**, también las bloqueadas, pero la ventana es fija: insistir no alarga el bloqueo; al cambiar de ventana el contador empieza de cero.
- **Compromiso de la ventana fija**: alrededor del borde de una ventana un cliente puede encadenar hasta 2× el límite (p. ej. 5 intentos en el segundo 59 y otros 5 en el segundo 0 de la siguiente). Es aceptable para frenar fuerza bruta; una ventana deslizante costaría más memoria y complejidad.
- **Respuesta al bloquear**: `429 {"error":"rate_limited"}` con `Retry-After: <segundos hasta el fin de la ventana>` (redondeo hacia arriba, entre 1 y 60). Es **idéntica** (código, cuerpo y cabeceras; `Retry-After` solo depende del reloj) para un usuario que existe, uno que no existe y uno inválido: el límite no revela cuentas. Un intento de login bloqueado no ejecuta argon2, no consulta la base y no escribe auditoría (`TestLimitedLoginDoesNotRunArgon2`).
- **Redis caído o lento → falla cerrado**: `503 {"error":"unavailable"}` con **`Retry-After: 1`** en todas las rutas (nunca se omite el límite), tanto si falla el límite global como el de login (`TestLimiterUnavailableHasRetryAfter`; el cuerpo no cambia). Es la misma cabecera que el `503` de la cola de argon2: así el futuro `net_client` tiene **una sola política de reintento** para todo `503` del gateway (esperar `Retry-After` y reintentar, con un número de reintentos acotado), sin distinguir la causa. Cada llamada a Redis tiene su propio plazo de 750 ms derivado del contexto de la petición (y el cliente, 500 ms de dial/lectura/escritura sin reintentos largos), así que el 503 llega en como mucho ~0,75 s (medido en vivo con Redis parado: 0,75 s, porque la resolución DNS de `redis` en Docker agota el plazo). go-redis escribe además en el registro una línea `redis: … failed to dial` por intento (sin secretos). El gateway no se cae ni se reinicia: cuando Redis vuelve, el mismo proceso vuelve a responder normalmente (`TestRecoversWhenRedisReturns`; comprobado en vivo con `docker compose stop redis` / `start redis`).
- **Arranque sin Redis**: el gateway **no** exige Redis para arrancar (solo avisa en el registro) y responde 503 hasta que Redis responde: así no entra en un bucle de reinicios. En compose, `depends_on: service_healthy` ya hace que arranque después de Redis.
- **IP**: el host de `RemoteAddr` (la conexión TCP). **No** se miran `X-Forwarded-For`, `X-Real-IP` ni `Forwarded` (el cliente los falsifica; `TestXForwardedForIgnored`). Si algún día hay un proxy de confianza delante, habrá que cambiarlo (si no, todo el tráfico compartiría la IP del proxy). IPv4 mapeada en IPv6 (`::ffff:a.b.c.d`) cuenta como la IPv4; **IPv6 se agrupa por su /64** (un cliente suele disponer de un /64 entero y podría cambiar de dirección para saltarse el límite; a cambio, todos los equipos de un mismo /64 comparten límite). Ojo en local: por el puerto publicado de Docker todas las peticiones del equipo llegan con la IP de la pasarela de la red de Docker (p. ej. `172.26.0.1`), así que comparten los mismos 60/min.
- **Sin clave solo por usuario** (Ruling 9): un límite por usuario sin IP permitiría a cualquiera bloquear el login de una víctima a voluntad (bastaría con fallar 5 veces con su nombre). El *password spraying* desde muchas IP queda fuera de esta etapa (requiere defensas de infraestructura).
- **`/healthz` no está exento**: el healthcheck de compose lo llama cada 5 s desde `127.0.0.1` dentro del contenedor = 12 peticiones/min, 5 veces por debajo del límite de 60, y ninguna otra petición llega con esa IP (las del equipo llegan con la de la pasarela de Docker). Eximirlo daría a cualquiera una ruta sin límite que además cuesta un `Ping` a PostgreSQL.

### `GET /v1/worlds`

Requiere `Authorization: Bearer <access token>` (`RequireAuth`; no re-comprueba el baneo). Solo le aplica el límite global por IP.

| Respuesta | Cuándo |
|---|---|
| `200 [{"slug","name","pvp","max_players","engine_address"}, …]` | los mundos con `status = 'active'`, ordenados por `slug` en orden de bytes (`collate "C"`: `a-c` antes que `ab`); exactamente esos cinco campos. Sin mundos activos, `[]` (nunca `null`) |
| `401 {"error":"unauthorized"}` | Bearer ausente o inválido |
| `503 {"error":"unavailable"}` | PostgreSQL no responde |

`engine_address` es `host:puerto` sin esquema (lo fija `make seed`). La API pública no expone el uuid del mundo: el cliente usa el `slug`.

```sh
curl -s http://127.0.0.1:8080/v1/worlds -H "Authorization: Bearer $ACCESS"
# [{"slug":"valle-muerto","name":"Valle Muerto","pvp":false,"max_players":8,"engine_address":"127.0.0.1:7777"}]
```

### `POST /v1/join`

Requiere Bearer (`RequireAuth`) y `Content-Type: application/json`; cuerpo `{"world_slug":"…"}`. Solo le aplica el límite global por IP. Orden: Bearer → Content-Type → JSON → sintaxis del slug → cuenta en la base → mundo → personaje.

| Respuesta | Cuándo |
|---|---|
| `200 {"ticket":"…","expires_at":<unix>,"engine_address":"host:puerto"}` | ticket emitido; `Cache-Control: no-store`; audita `join_ticket` |
| `401 {"error":"unauthorized"}` + `WWW-Authenticate: Bearer` | Bearer ausente o inválido; **o** la cuenta del token ya no existe o está **baneada** (respuesta idéntica, byte a byte, a un token inválido) |
| `404 {"error":"unknown_world"}` | el slug no cumple `^[a-z0-9-]{1,64}$` (se responde **sin tocar la base**), no existe, o el mundo no está `active`. Las tres respuestas son idénticas |
| `400 {"error":"bad_request"}` | cuerpo vacío, JSON inválido, `null`, campos desconocidos, tipo erróneo, datos detrás |
| `413` / `415` / `503` | cuerpo > 4 KiB / falta `Content-Type: application/json` / PostgreSQL no responde |

Decisiones:

- **Baneo y cuenta borrada → 401, no 403** (Ruling 10): el access token sigue siendo criptográficamente válido hasta 15 min tras un baneo o un borrado, así que `/v1/join` vuelve a leer la cuenta (`AccountByID`). Esa comprobación cubre solo baneo y borrado: no mira las sesiones, así que un logout o un reuso de refresh **no** impiden que el access token siga pidiendo tickets hasta que caduque. Se responde exactamente lo mismo que a un token inválido para no dar a un cliente baneado información distinta de "vuelve a iniciar sesión" (y el login le dará `invalid_credentials`). Un 403 aportaría poco y añadiría un caso más que el cliente tendría que tratar.
- **Slug inválido → 404 `unknown_world`**, no 400: para el cliente "ese mundo no existe" es la única respuesta útil, y así un slug inválido, uno desconocido y uno inactivo no se distinguen. La comprobación es byte a byte (`a-z`, `0-9`, `-`, 1-64 bytes) y ocurre antes de cualquier consulta: mayúsculas, Unicode (incluido el signo Kelvin), espacios, `../`, NUL o 65 caracteres no llegan a la base.
- **`expires_at` en segundos Unix** (entero), el mismo número que el `exp` firmado dentro del ticket: sin zonas horarias ni formatos que interpretar en el cliente C++.
- **`chr`**: el uuid del personaje **vivo** de la cuenta en ese mundo (como mucho hay uno, por el índice único parcial), o `null` si no tiene ninguno (nunca entró, o su personaje murió). Los personajes muertos y los de otras cuentas u otros mundos no cuentan. **El personaje lo crea el motor en la primera entrada (fase I3)**, no el gateway.
- **`max_players` no se comprueba aquí**: el gateway no sabe cuántos jugadores hay dentro de un mundo; lo decidirá el motor al admitir el ticket (fase I3).
- El ticket **no es de un solo uso**: pedir otro no invalida el anterior; ambos valen hasta su `exp`.
- Ni el ticket ni el secreto aparecen en los registros ni en `audit_log` (`TestJoinDoesNotLogTicket`).

```sh
curl -s -X POST http://127.0.0.1:8080/v1/join -H "Authorization: Bearer $ACCESS" -H 'Content-Type: application/json' -d '{"world_slug":"valle-muerto"}'
```

### Ticket de entrada: formato y contrato con el motor C++

Formato `cdda-join-ticket-v1` (paquete `internal/ticket`, `ticket.Sign` / `ticket.Verify`):

```
ticket      = payload_b64 "." sig_b64
payload_b64 = base64url SIN relleno (RFC 4648 §5, alfabeto A-Z a-z 0-9 - _) de los bytes del payload
sig_b64     = base64url SIN relleno de HMAC-SHA256(TICKET_SECRET, payload_b64)
```

- **La firma se calcula sobre el TEXTO ASCII `payload_b64` tal como viaja**, no sobre el JSON decodificado. El motor **nunca re-serializa**: toma los bytes de `payload_b64` recibidos, calcula el HMAC sobre ellos, lo compara y solo después decodifica e interpreta el payload. `TICKET_SECRET` se usa como bytes (los de la cadena de `infra/.env`, tal cual); el motor debe compartir exactamente ese valor.
- **Payload estricto**: JSON compacto con orden fijo de campos; debe ajustarse **exactamente** a una de estas dos formas (cualquier otra cosa es `malformed`, aunque la firma sea válida):

  ```
  {"acc":"<uuid>","wld":"<uuid>","chr":null,"exp":<n>}
  {"acc":"<uuid>","wld":"<uuid>","chr":"<uuid>","exp":<n>}
  ```

  `<uuid>` canónico (36 caracteres, hex en minúsculas, 8-4-4-4-12); `<n>` entero decimal sin signo y sin ceros a la izquierda (`0` o `[1-9][0-9]{0,18}`) que quepa en un `int64` con signo: segundos Unix. Sin espacios, saltos de línea, campos extra o repetidos, otro orden, escapes `\u`, `exp` como cadena, decimal (`60.0`) o con exponente. En la práctica el motor puede validarlo con una única expresión regular anclada: `^\{"acc":"(U)","wld":"(U)","chr":(null|"U"),"exp":(0|[1-9][0-9]{0,18})\}$` con `U = [0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}`.
- **Orden de verificación** (el motor debe seguir el mismo para dar los mismos resultados que los vectores):
  1. **Estructura** → `malformed`: longitud 1..1024 bytes, exactamente un `.`, ambas partes no vacías y solo con `[A-Za-z0-9_-]` (sin `=`, espacios, `\r`, `\n`, `+`, `/`).
  2. **Firma** → `bad_signature`: `sig_b64` debe decodificar a exactamente 32 bytes e igualar, **en tiempo constante**, a `HMAC-SHA256(secret, payload_b64)`. Cualquier otra cosa en la parte de la firma (otra longitud, otro secreto, un byte cambiado, base64 no canónico) es `bad_signature`. **Nada del payload se interpreta antes de este paso.**
  3. **Payload** → `malformed`: base64url estricto (bits sobrantes del último carácter a cero) y gramática exacta de arriba.
  4. **Caducidad** → `expired`: `now_unix >= exp` (con `now_unix` = segundos Unix truncados). **`now == exp` ya está caducado.** No hay regla de `exp` máximo: un `exp` muy lejano (hasta int64 máximo) con firma válida se acepta **por diseño** (`valid_exp_int64_max`); la vida de 60 s es la política con la que el gateway **emite**, no una comprobación de `Verify`. El motor no debe añadir un tope propio o dejará de coincidir con los vectores.
  5. **Mundo** → `wrong_world`: `wld` distinto (comparación exacta de cadenas) del uuid del mundo que sirve el motor.
- **Vida: 60 s** desde la emisión (`exp = ahora_gateway + 60`). **No es de un solo uso**: el mismo ticket puede presentarse varias veces hasta `exp` (aceptado en esta etapa; el motor puede añadir su propia protección, p. ej. una sesión por cuenta).
- **Desfase de reloj**: el gateway pone `exp` con su reloj y el motor lo compara con el suyo. Si el reloj del motor va adelantado *d* segundos, el ticket vive 60 − *d* s (con *d* ≥ 60 nunca vale); si va atrasado, vive 60 + *d* s. Los relojes deben sincronizarse (NTP); en local comparten el reloj del equipo. No hay margen (`leeway`) a propósito.
- Un ticket legítimo mide unos 200-250 bytes (203 con `chr` null y 248 con `chr`, para un `exp` de 10 dígitos); nunca contiene `=`, espacios ni saltos de línea. Errores distinguibles en Go con `errors.Is`: `ticket.ErrMalformed`, `ErrBadSignature`, `ErrExpired`, `ErrWrongWorld` (`ticket.Reason(err)` da los nombres cortos `malformed`, `bad_signature`, `expired`, `wrong_world`; `ok` si no hay error). Ningún error incluye el ticket ni el secreto.
- `TestSignDeterministicFieldOrder` fija los bytes exactos del payload y el ticket completo para una entrada conocida; el ticket esperado se calculó **fuera de Go** con `openssl dgst -sha256 -hmac` (protege el contrato entre lenguajes).

### Vectores de prueba (`infra/gateway/testdata/ticket_vectors.json`)

Archivo pensado para que las pruebas del motor C++ (I3) lo lean **sin cambios**: **es el contrato** entre el gateway y el motor. Un verificador del motor solo es conforme si devuelve el `expect` de **todos** los casos; si uno falla, el motor está aceptando o rechazando algo distinto que el gateway, aunque los demás pasen. Lo genera el propio código de forma determinista y `TestVectorsFileUpToDate` falla si el archivo commiteado no es byte a byte lo que genera el código; `TestVectorsFile` lo lee como lo hará el motor y comprueba cada caso contra `Verify`. Regenerarlo:

```sh
make -C infra vectors   # go test ./internal/ticket -run TestVectorsFileUpToDate -update dentro de Docker
```

Esquema (JSON, UTF-8):

| Campo | Tipo | Significado |
|---|---|---|
| `format` | cadena | `cdda-join-ticket-v1` |
| `note` | cadena | descripción en inglés; recuerda que el secreto es solo de prueba |
| `secret` | cadena | secreto **SOLO DE PRUEBA**, público (`TEST-ONLY-ticket-secret-NEVER-use-in-production-…`, ≥ 32 caracteres); se usan sus bytes UTF-8 como clave HMAC. **Nunca** usarlo en un `.env` |
| `now` | entero | el `now` (segundos Unix) con el que verificar **todos** los casos |
| `lifetime_seconds` | entero | 60 |
| `max_ticket_bytes` | entero | 1024 |
| `expect_values` | array de cadenas | vocabulario: `ok`, `malformed`, `bad_signature`, `expired`, `wrong_world` |
| `cases[].name` | cadena | nombre único del caso |
| `cases[].ticket` | cadena | el ticket **byte a byte** (sin recortar: algunos casos llevan `\n` o espacios a propósito) |
| `cases[].want_world` | cadena | el uuid de mundo que pasa el verificador (algunos casos lo ponen en mayúsculas a propósito) |
| `cases[].expect` | cadena | resultado esperado (uno de `expect_values`) |
| `cases[].payload` | objeto, solo si `expect = ok` | `{"acc","wld","chr" (null o uuid),"exp"}` que debe devolver la verificación. **`exp` puede valer hasta 9223372036854775807** (caso `valid_exp_int64_max`): hay que leerlo como entero de 64 bits, nunca como `double` (pierde precisión) |

55 casos. Incluye, entre otros:

- **Válidos**: con `chr`, con `chr` null, a 1 s de caducar, y `exp` = int64 máximo.
- **Caducidad y mundo**: caducado justo en `exp`, caducado, `exp` 0, otro mundo, mundo pedido en mayúsculas, caducado **y** de otro mundo (gana `expired`).
- **Firma**: un byte alterado, otro secreto, payload alterado con la firma vieja, firma intercambiada, firma truncada, basura con firma mala (gana `bad_signature`), y **firma base64 no canónica** (`bad_signature_noncanonical_base64`: el último de los 43 caracteres con al menos un bit sobrante distinto de cero —en el vector, solo el bit menos significativo—, p. ej. `…XQls` → `…XQlt`; un decodificador **laxo** la lee como los mismos 32 bytes de la firma válida, así que un motor con base64 laxo la aceptaría: el contrato exige `bad_signature`). El generador comprueba esa propiedad con un decodificador laxo de referencia y aborta si no se cumple.
- **Longitud**: `malformed_over_max_length_valid_ticket_plus_padding` (un ticket válido con `A` añadidas hasta 1025 bytes: **solo** el tope de 1024 lo hace `malformed`; sin el tope sería `bad_signature`) y `bad_signature_exactly_max_length_valid_ticket_plus_padding` (lo mismo con 1024 bytes exactos: pasa el tope y falla la firma; detecta un `>=` en lugar de `>`). `malformed_too_long_padded_payload_validly_signed` es un payload largo firmado (también lo rechaza la gramática).
- **Estructura**: vacío, sin punto, dos puntos, partes vacías, carácter no base64url, relleno `=` en firma y en payload, salto de línea final e interno, espacio, payload base64 no canónico firmado, y `payload_b64` firmado con `len % 4 == 1` (el payload válido de 204 caracteres más una `A` suelta: un decodificador que ignore el carácter suelto obtendría exactamente el payload válido).
- **Gramática del payload, todos con firma válida** (para que lleguen al paso 3) y `expect: malformed`:
  - JSON roto, campo extra, otro orden, espacios, uuid en mayúsculas, `acc` null, falta `chr`.
  - `exp` como cadena, decimal, negativo, con cero a la izquierda, con exponente (`1e9`), de 20 dígitos, int64 máximo + 1 (`9223372036854775808`) y `9999999999999999999`. Solo el de 20 dígitos desborda un `uint64` (lo detecta un `strtoull` sin comprobación de error); int64 máximo + 1 y los 19 nueves caben en `uint64`, así que detectan que falta la comprobación de rango de **int64** (y un parseo como `double`, que los redondearía).
  - Bytes fuera de la gramática: NUL final (un motor que trate el payload como cadena C lo cortaría ahí y vería JSON válido), tabulador interno, `\r\n` final, un dígito de ancho completo `１` (U+FF11) dentro de un uuid, y un byte UTF-8 inválido (`\xff`) final.

### `gateway verify-ticket`

Subcomando del mismo binario, oráculo para el e2e y para el motor:

```sh
printf '%s\n' "$TICKET" | docker compose -f infra/docker-compose.yml run --rm -T --no-deps gateway verify-ticket --world <uuid-del-mundo>
# OK acc=<uuid> wld=<uuid> chr=<uuid|null> exp=<unix>      (código de salida 0)
# FAIL expired                                             (código de salida 1)
```

- Lee **un** ticket de stdin; quita como mucho **un** salto de línea final (`\n` o `\r\n`), nada más (dos saltos o un espacio final → `FAIL malformed`). Lee como mucho 1027 bytes.
- `--world` (o `-world`) es obligatorio y debe ser un uuid canónico; el uuid se obtiene con `psql` (`select id from worlds where slug='valle-muerto'`), porque la API pública solo expone el slug.
- Usa **solo** `TICKET_SECRET` del entorno (≥ 32 caracteres) y el reloj del sistema. Se despacha al principio del programa, antes de leer el resto de la configuración: no necesita `DATABASE_URL` ni `REDIS_URL` y **no toca PostgreSQL ni Redis** (`--no-deps` evita además que compose arranque dependencias).
- Imprime una sola línea en stdout: `OK …` (salida 0) o `FAIL <malformed|bad_signature|expired|wrong_world>`, `FAIL usage: verify-ticket --world <uuid> < ticket` o `FAIL config: TICKET_SECRET missing or shorter than 32 characters` (salida 1). **Nunca** imprime el ticket ni el secreto.

## Recorrido de extremo a extremo (`make e2e`)

`infra/e2e/e2e.sh` (bash + `curl`; se lanza con `make -C infra e2e` o con `bash infra/e2e/e2e.sh` desde cualquier directorio: el script se sitúa en `infra/` por su cuenta y todas las rutas van entrecomilladas, así que funciona aunque la ruta del repositorio tenga espacios). Necesita la pila arriba y migrada. Imprime `OK <paso>` o `FAIL <paso>: <motivo>` por paso y termina con `E2E OK …` (código 0) o `E2E FAIL …` (código 1), con el número de peticiones hechas al gateway.

| Paso | Qué comprueba (código **y** cuerpo) |
|---|---|
| `budget` | lee en Redis (sin pasar por el gateway) cuántas peticiones lleva la ventana global actual; si no caben las 18 del recorrido, espera **una vez** a la ventana siguiente |
| `health` | `/healthz` → `200 {"status":"ok"}`; si no responde, `503` o `429`, **aborta** con una pista (Docker parado / `make up`; PostgreSQL o Redis caídos) |
| `register`, `register_duplicate` | `201 {"account_id":"<uuid>"}`; el mismo usuario otra vez → `409 {"error":"username_taken"}` |
| `login_wrong_password`, `login_unknown_user` | `401 {"error":"invalid_credentials"}` en ambos casos: mismo estado y cuerpos idénticos (sin el `\n` final); las cabeceras las cubren las pruebas de Go (`sameResponse`) |
| `login` | `200` con `access_token`, `refresh_token` y `expires_in: 900` |
| `worlds`, `worlds_without_token` | `200` con un objeto `{"slug":"valle-muerto","name",…,"pvp","max_players","engine_address"}` cuyo `engine_address` coincide con la base; sin token → `401 {"error":"unauthorized"}` |
| `join` | `200 {"ticket","expires_at","engine_address"}` con `expires_at` ≈ ahora + 60 y la dirección del mundo |
| `verify_ticket`, `…_other_world`, `…_tampered` | `gateway verify-ticket` (por stdin, uuid del mundo leído con `psql`) → `OK acc=<la cuenta registrada> wld=<uuid> chr=null exp=<expires_at>`; contra otro uuid aleatorio → `FAIL wrong_world`; con un carácter del payload cambiado → `FAIL bad_signature` |
| `join_unknown_world`, `join_without_content_type` | `404 {"error":"unknown_world"}`; con Bearer válido pero sin `Content-Type` → `415 {"error":"unsupported_media_type"}` |
| `refresh`, `refresh_reuse_old`, `refresh_new_revoked_by_reuse` | rotación `200` con refresh nuevo; el viejo otra vez → `401 {"error":"invalid_token"}`; y el nuevo también queda muerto (el reuso revocó todas las sesiones) → `401` |
| `login_after_revoke_all`, `logout`, `logout_idempotent`, `refresh_after_logout` | nuevo login `200`; `POST /v1/logout` → `204` sin cuerpo (y otra vez `204`); ese refresh después → `401` |
| `no_plaintext_db` | `pg_dump` dentro del contenedor: la contraseña de la ejecución, **cada** access token, **cada** refresh token y el ticket aparecen **0** veces. Control positivo: el nombre de usuario sí aparece (si no, la búsqueda no vale y el paso falla). `E2E_SELFCHECK=1 bash infra/e2e/e2e.sh` prueba esta comprobación con volcados falsos (un token, el ticket o la contraseña en el volcado → falla; volcado limpio → pasa) **sin tocar la pila** |
| `no_plaintext_logs` | `docker compose logs gateway`: la contraseña, los access/refresh tokens y el ticket aparecen **0** veces. Control positivo: el `account_id` de la ejecución aparece (lo escribe el aviso de reuso de refresh). Cubre **solo** el servicio `gateway` (no postgres ni redis) y, como el gateway no tiene registro de accesos, es sobre todo una guarda de regresión (detecta que alguien añada un log con el cuerpo o un token) |
| `register_id_matches_db` | el `account_id` devuelto por el registro es el id de ese usuario en la base (si no, aborta) |
| `cleanup` | siempre (también si un paso falla a mitad; `trap EXIT`): borra **solo** las filas de esta ejecución y comprueba que quedan 0. La cuenta se elige **únicamente por el nombre de usuario** de la ejecución (`e2e_<16 hex>`, validado con regex); el `account_id` del gateway solo se compara con el id de ese usuario en la base y, si no coincide (o no es un UUID), el recorrido **falla** (`cleanup_account_id`) y se borra solo por nombre. Se borran las sesiones y personajes de esa cuenta, las filas de `audit_log` cuyo actor es su usuario, el usuario inexistente probado o el id de esa cuenta, y la cuenta. Las claves `rl:` de Redis se dejan: caducan solas |

**Secretos**: cada ejecución usa un usuario `e2e_<16 hex>` y una contraseña aleatoria nuevos. La contraseña, los tokens y el ticket solo viven en variables del shell **no exportadas** (no pasan al entorno de ningún proceso hijo): llegan a `curl` por stdin como archivo de configuración (`curl -K -`, escrito con el `printf` interno de bash), el ticket llega a `verify-ticket` por stdin y las búsquedas de secretos se hacen con coincidencias de cadena de bash; nada de eso aparece en la línea de comandos (argv) de `curl`, `grep` ni ningún otro proceso (`ps`), ni se escribe en disco, y nunca se imprime. Límites: están en la memoria de bash y de `curl`/`docker` mientras corren, y viajan en claro por HTTP en `127.0.0.1` (sin TLS en esta etapa).

**Presupuesto de peticiones**: por el puerto publicado de Docker todo el tráfico del equipo llega con la misma IP y comparte el límite global de **60 peticiones/min** (ver «Límite de peticiones»). Un recorrido hace **18** peticiones (sin reintentos); `verify-ticket`, `psql`, `pg_dump` y `docker logs` no pasan por el gateway. Intentos de login por (IP, usuario): 3 del usuario de la ejecución (contraseña mala, buena y el nuevo login tras la revocación en bloque) y 1 del usuario inexistente, por debajo de 5. Si aun así llega un `429`, el script espera `Retry-After` y repite esa petición **una** vez (si vuelve a fallar, el paso da `FAIL`). Dos `make e2e` seguidos caben en la misma ventana (36 peticiones); un tercero esperará a la siguiente. Supuesto: las respuestas del gateway son JSON plano y pequeño, con el orden de campos fijo de Go, y se leen con expresiones regulares de bash (no hace falta `jq`, `python` ni `node`); si el formato cambia, el script dará `FAIL`, nunca un falso `OK`.

## Verificación manual

```sh
docker compose -f infra/docker-compose.yml exec -T postgres sh -c 'psql -U "$POSTGRES_USER" -d "$POSTGRES_DB" -tAc "select 1"'   # 1
docker compose -f infra/docker-compose.yml exec -T redis sh -c 'redis-cli -a "$REDIS_PASSWORD" --no-auth-warning ping'            # PONG
docker compose -f infra/docker-compose.yml exec -T redis redis-cli -a incorrecta --no-auth-warning ping                           # WRONGPASS
```

Sin contraseña Redis responde `NOAUTH Authentication required.`

## Línea base medida (2026-11-22, antes de levantar nada)

- Docker 27.4.0, Compose v2.31.0-desktop.2; la VM de Docker tiene unos 4,3 GB de RAM.
- Disco: C: de 466 GB, 453 GB usados, 13 GB libres (98 %).
- `docker system df` **falla** en esta máquina: `error getting build cache usage ... lstat .../snapshots/4938/fs: no such file or directory`. Es una caché de build corrupta de Docker Desktop, anterior a este trabajo; no se ha ejecutado ningún `prune`. Alternativa usada: `docker images`, `docker volume ls`, `docker ps -a` y `df -h /c`. Había 38 imágenes, 78 volúmenes y 22 contenedores ya existentes (muchos en marcha).
- Las imágenes `postgres:16-alpine` (395 MB) y `redis:7-alpine` (57 MB) ya estaban descargadas, así que I0 no añadió imágenes.
- Consumo con la pila en marcha: postgres ~32 MiB, redis ~3 MiB de RAM; los volúmenes `cdda-infra_pgdata` y `cdda-infra_redisdata` ocupan unas decenas de MB.
- Espacio libre de C: tras levantar la pila: 13 GB (sin cambio apreciable).

## Seguridad (alcance actual)

- Puertos solo en `127.0.0.1`. Redis exige contraseña (`--requirepass`).
- Desde I3 el gateway entra en PostgreSQL con el rol `cdda_gateway` (permisos mínimos; ver «Base de pruebas y roles con permisos mínimos»), no con el superusuario, que queda solo para migrar, sembrar, crear la base de pruebas, aplicar los roles y limpiar.
- La contraseña de Redis es visible en la línea de comandos del contenedor (`docker inspect`): limitación aceptada en desarrollo local.
- Límite de peticiones en Redis (60/min por IP en todas las rutas; 5 intentos de login/min por IP y usuario); si Redis falla, el gateway responde 503 con `Retry-After: 1` (falla cerrado). Ver «Límite de peticiones».
- Purga horaria de sesiones caducadas en el propio gateway (conserva las revocadas no caducadas para la detección de reuso). Ver «Tokens y sesiones».
- Sin TLS: las contraseñas viajarán en claro solo por la red local en las fases siguientes (documentado, pospuesto).
- Tickets de entrada firmados con HMAC-SHA256 y `TICKET_SECRET`, vida de 60 s y, desde I3, **de un solo uso en el motor** (caché en memoria; un segundo uso da `ticket_signature`). Quien intercepte un ticket (UDP/HTTP sin cifrar) y lo presente **antes** que el cliente legítimo aún puede entrar con él. Nunca se registran ni se auditan.

### Seguridad pospuesta (limitaciones conocidas al cerrar I2)

Aceptadas para desarrollo local en `127.0.0.1`; hay que resolverlas antes de exponer el gateway fuera del equipo:

1. **HTTP sin TLS**: usuario, contraseña, tokens y tickets viajan en claro. Hoy solo por el bucle local; en red local, cualquiera en esa red podría leerlos.
2. **Contraseñas en claro solo en tránsito por la red local**: en la base solo hay hashes argon2id y en los registros nada (lo comprueba `make e2e`), pero sin TLS la contraseña viaja legible en cada `register` y `login`.
3. **Tickets no de un solo uso** (estado al cerrar I2; **resuelto en parte en I3**: el motor rechaza el segundo uso de un ticket; queda la carrera previa al uso y la falta de `jti`, ver «I3: límites conocidos»): el mismo ticket valía tantas veces como se presentara hasta su `exp` (60 s); pedir otro no invalida el anterior.
4. **Access tokens no revocables**: tras un logout, un reuso de refresh o un baneo, un access token ya emitido sigue valiendo hasta **15 min** en todas las rutas con Bearer, **incluido `/v1/join` tras un logout o un reuso**: quien haya robado el token puede seguir pidiendo tickets de entrada (y entrar al motor) hasta que caduque. `/v1/join` solo rechaza cuentas baneadas o borradas (no mira las sesiones).
5. **Ventana de 60 s tras un baneo**: un ticket emitido justo antes del baneo sigue siendo válido para el motor hasta su `exp`; no hay canal de revocación gateway → motor.
6. **Un refresh antiguo filtrado puede cerrar todas las sesiones de la víctima** (la detección de reuso revoca en bloque) durante sus 7 días de vida.
7. **Registros durante una caída de Redis**: cada petición escribe un aviso del limitador y una línea de go-redis (~0,75 s por petición); el healthcheck solo ya produce ~24 líneas/min. Esos avisos no se limitan; desde la revisión final sí hay **rotación de registros de Docker** en compose (anclaje `x-logging`: `json-file`, `max-size: 10m`, `max-file: 3`, es decir, como mucho ~30 MB por contenedor en todos los servicios), así que una caída larga ya no puede llenar el disco.
8. **Secretos visibles con `docker inspect`**: las URL de conexión con contraseña (`migrator`, `gateway`) y la contraseña de Redis en su línea de comandos.
9. **Límite por IP compartido en local** y **sin límite específico de registro** (solo el global de 60/min por IP); el *password spraying* desde muchas IP queda fuera de esta etapa (Ruling 9).
10. **IP por `RemoteAddr`**: detrás de un proxy todo el tráfico compartiría su IP; habrá que decidir qué cabeceras aceptar.
11. **Sin copia de seguridad programada** de PostgreSQL (`pg_dump` periódico pendiente para I3).
12. **NAT de Docker Desktop: todos los clientes llegan con la misma IP**. Por el puerto publicado, cada conexión llega al gateway con la IP de la pasarela del bridge de Docker (p. ej. `172.26.0.1`), no con la del cliente. Consecuencias: el límite global de 60/min lo comparten **todos** los clientes; la clave de login `(IP, usuario)` degenera en una clave **por usuario**, lo que reintroduce el bloqueo dirigido del login de una víctima (fallar 5 veces con su nombre) que el Ruling 9 quería evitar; y el motor (I3/I4) también vería a todos los jugadores con una sola IP. Arreglo: un proxy de confianza delante (PROXY protocol, o `X-Forwarded-For` aceptado **solo** de ese proxy) o DNAT en Linux que conserve la IP de origen; se hará junto con TLS, antes de escuchar en una interfaz que no sea el bucle local.
13. **Imagen runtime fuera de soporte**: `alpine:3.20` dejó de recibir parches en abril de 2026. Migración prevista en I4 (Alpine con soporte o distroless con healthcheck en Go).

## Cómo levantar, probar y limpiar

### Arranque desde cero

En Git Bash / MSYS2, desde la raíz del repositorio:

```sh
export PATH=$PATH:/c/msys64/usr/bin          # make AL FINAL del PATH (al principio, docker pierde sus plugins)
cp infra/.env.example infra/.env
# Sustituir cada CAMBIAME de infra/.env por un valor aleatorio ALFANUMÉRICO:
#   POSTGRES_PASSWORD y REDIS_PASSWORD:   openssl rand -hex 24
#   JWT_SECRET y TICKET_SECRET (distintos: si son iguales el gateway no arranca): openssl rand -hex 32
#   GATEWAY_DB_PASSWORD y ENGINE_DB_PASSWORD: no hace falta tocarlas (make las genera)
make -C infra up            # genera las contraseñas de los roles si faltan, crea los roles y levanta todo (espera a healthy)
make -C infra migrate       # crea el esquema y el mundo valle-muerto, y concede los permisos de los roles
make -C infra test-schema   # crea y migra cdda_test; prueba del esquema: OK/FAIL por comprobación
make -C infra test-roles    # permisos de cdda_gateway y cdda_engine (SQLSTATE exacto)
make -C infra test          # pruebas Go del gateway contra cdda_test (146 de nivel superior, 236 con subtests)
make -C infra e2e           # recorrido completo con curl: termina en "E2E OK"
```

`infra/.env` nunca se sube al repositorio y ningún objetivo imprime sus valores. Las contraseñas deben ser alfanuméricas porque van sin escapar dentro de URL.

### Limpiar

- `make -C infra down`: para los contenedores y **conserva** los datos.
- `make -C infra clean CONFIRM=yes`: `docker compose down -v`: para los contenedores y **borra los volúmenes** del proyecto: `cdda-infra_pgdata` (toda la base: cuentas, mundos, personajes, sesiones, auditoría), `cdda-infra_redisdata` (contadores del límite) y `cdda-infra_gotestcache` (caché de compilación de las pruebas, ~0,9 GB). Las imágenes no se borran. Después hay que volver a `make up` y `make migrate`. Sin `CONFIRM=yes` exacto en la línea de comandos no hace nada (un `CONFIRM` exportado en el entorno no cuenta).
- `make e2e` borra sus propias filas al terminar (también si falla a mitad): no hace falta limpiar nada a mano tras un recorrido.

### PowerShell

No hay `make` en PowerShell: usar los comandos de compose desde `infra` (`docker compose up -d --wait --build`, `docker compose run --rm migrator`, `docker compose --profile test run --rm --build gateway-test`) y lanzar los scripts con el bash de Git: `& "C:\Program Files\Git\bin\bash.exe" infra/e2e/e2e.sh` (igual para `infra/db/tests/schema_test.sh`, `infra/db/tests/roles_test.sh` e `infra/db/roles.sh`, que hace falta antes del primer `docker compose up`: genera las contraseñas y crea los roles; tras migrar, `roles.sh --after-migrate`). Ojo: un `bash` a secas en PowerShell puede ser `C:\WINDOWS\system32\bash.exe` (WSL, otro sistema sin el `docker` de Windows): usar la ruta completa. En Git Bash no hay `jq` ni un `python` útil (el de Windows es un acceso directo a la tienda): los scripts no los necesitan.

### Presupuesto de `make e2e`

Todo el tráfico del equipo hacia el puerto 8080 comparte 60 peticiones/min en el gateway (llega con la IP de la pasarela de Docker): un recorrido gasta 18, así que caben dos seguidos por minuto. Los `curl` manuales y cualquier otro script contra el puerto 8080 también cuentan (`make test` no: sus pruebas usan servidores dentro del proceso y claves `rl:test:` propias). El script lee el contador antes de empezar y espera a la ventana siguiente si no cabe; ante un `429` espera `Retry-After` y reintenta una vez.

### Problemas frecuentes

| Síntoma | Causa y solución |
|---|---|
| `Cannot connect to the Docker daemon`, `error during connect`, `docker: command not found` | Docker Desktop no está en marcha: abrirlo y esperar a que `docker info` responda. Si `make` no encuentra `docker`, revisar que el PATH se **amplió** al final (no se sustituyó). |
| `bind: address already in use` / `ports are not available` | Otro programa usa `5433`, `6380` u `8080` en `127.0.0.1`. Cambiar `PG_PORT`, `REDIS_PORT` o `GATEWAY_PORT` en `infra/.env` (si cambia `GATEWAY_PORT`, lanzar el e2e con `E2E_BASE_URL=http://127.0.0.1:<puerto> bash infra/e2e/e2e.sh`). |
| `FAIL health: el gateway no responde` | El gateway no está arriba: `make -C infra ps`, `make -C infra up` y `docker compose logs gateway` (p. ej. un secreto de menos de 32 caracteres impide arrancar). |
| `503 {"error":"unavailable"}` | PostgreSQL o Redis no responden (Redis caído = 503 en **todas** las rutas, también `/healthz`; el contenedor del gateway pasa a `unhealthy`). Arrancar el servicio caído (`make -C infra up`); el gateway se recupera solo, sin reiniciarlo. Con Redis caído el 503 lleva `Retry-After: 1`, igual que cuando la cola de argon2 está llena 3 s. |
| `429 {"error":"rate_limited"}` | Límite agotado: 60 peticiones/min por IP (todo el equipo comparte una) o 5 intentos de login/min por IP y usuario. Esperar los segundos de `Retry-After` (como mucho 60). |
| `FAIL world_lookup` en el e2e | Falta el esquema o el mundo: `make -C infra migrate`. |
| `415 {"error":"unsupported_media_type"}` | Falta `-H 'Content-Type: application/json'` en un POST. |

## Cierre de fase I2: medidas (2026-11-22)

Comparación con la línea base de la Task 1 (arriba). `docker system df` sigue fallando (caché de build corrupta previa); se midió con `df -h /c`, `docker images`, `docker volume ls`, `docker ps -a` y `du` dentro de los contenedores. No se ha ejecutado ningún `prune`.

| Medida | Línea base (Task 1) | Al cerrar I2 |
|---|---|---|
| Espacio libre en C: | 13 GB (98 %) | 9,1 GB (99 %): −3,9 GB, que incluyen la caché de BuildKit (no medible por el fallo de `docker system df`) y la actividad ajena del equipo |
| Imágenes (total en el equipo) | 38 | 42 |
| Imágenes añadidas por I0-I2 | — | `golang:1.27-alpine` 382 MB, `cdda-infra-gateway-test:dev` 483 MB (comparte las capas de `golang`), `cdda-infra-gateway:dev` 30 MB, `migrate/migrate:v4.17.1` 83 MB. `postgres:16-alpine` (395 MB) y `redis:7-alpine` (57 MB) ya estaban |
| Volúmenes (total) | 78 | 81: `cdda-infra_pgdata` 63 MB, `cdda-infra_redisdata` 8 KB, `cdda-infra_gotestcache` 906 MB |
| Contenedores (total, incluidos parados) | 22 | 26 (`gateway`, `postgres`, `redis` en marcha y `migrator` terminado) |
| Memoria (`docker stats --no-stream`) | postgres ~32 MiB, redis ~3 MiB | gateway 134 MiB (tras varios argon2id de 64 MiB; Go conserva el montón), postgres 28 MiB, redis 4 MiB, de 4,3 GB de la VM |
| Pruebas | — | `make test`: 141 pruebas de nivel superior, 231 con subtests, 0 fallos, 0 omitidas; `make e2e`: 25 líneas `OK` (24 pasos + limpieza) con 18 peticiones. Tras la revisión final: 143 / 233 pruebas Go y 26 líneas `OK` en el e2e (nuevo paso `register_id_matches_db`) |

Lo más grande y prescindible es `cdda-infra_gotestcache` (~0,9 GB; se regenera en la siguiente `make test`) y la imagen de pruebas: si falta disco se pueden borrar con `docker volume rm cdda-infra_gotestcache` y `docker rmi cdda-infra-gateway-test:dev`.

## Qué sigue

- **I3 · motor ↔ base de datos: CERRADA** (ver «I3: el motor con base de datos, aceptación y límites»: cómo arrancar, política de admisión, `make e2e-engine`/`e2e-engine-faults`, medidas, límites conocidos y la lista para I4). Texto original del plan: el motor C++ validará el ticket de entrada. Sus oráculos son `infra/gateway/testdata/ticket_vectors.json` (debe dar el `expect` de los 55 casos, sin cambios) y `gateway verify-ticket`; ver «Ticket de entrada: formato y contrato con el motor C++» (comparación en tiempo constante, base64url estricto, `exp` como int64 con comprobación de desbordamiento, sin tope de `exp`). El motor **crea el personaje en su primera entrada** (el ticket llega con `chr: null`) y decide `max_players`. También queda para I3 la copia de seguridad programada con `pg_dump`.
- **I4 · motor en un contenedor**: el motor se unirá a la red de compose. Antes de exponer nada fuera de `127.0.0.1` hay que resolver la lista «Seguridad pospuesta» (TLS como mínimo), poner un proxy de confianza para la IP real de los clientes (punto 12), migrar la imagen runtime fuera de `alpine:3.20` y **limitar los avisos** que se repiten mientras Redis está caído (la rotación de registros de Docker ya está en compose).
