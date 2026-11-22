# Fase I3: el motor se conecta a la base de datos (admisión por ticket y personajes persistentes) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Que el servidor del motor admita jugadores solo con un ticket válido del gateway, cargue y guarde **su** personaje en PostgreSQL, y que reiniciar o matar el motor no pierda más de N segundos de estado.

**Architecture:** El motor (C++, MSYS2 nativo) habla con PostgreSQL por `libpq` y verifica tickets HMAC-SHA256 con OpenSSL, en módulos nuevos `server_*` (sin tocar cabeceras del motor). La admisión es un nuevo mensaje de handshake con ticket, activo solo con `--db`; sin `--db` el servidor se comporta exactamente como hoy. El personaje de cada cuenta se serializa con `avatar::store` y vive en `characters.data` (jsonb). La infraestructura gana una base de datos de pruebas, roles con permisos mínimos, copias de seguridad y arrastres pendientes de la revisión final de I2.

**Tech Stack:** C++ del motor, CMake (nueva opción `DB`), `libpq` (paquete `mingw-w64-ucrt-x86_64-postgresql`), OpenSSL 3 (ya instalado), PostgreSQL 16, Go (arrastres del gateway), Docker Compose.

**Spec:** `docs/superpowers/specs/2026-11-22-infrastructure-first-design.md` (§5 arquitectura, §6 fase I3, §7.1 llamadas menores) y la sección "Readiness I3/I4" de la revisión final de I2 (ledger `.superpowers/sdd/2026-11-22-infra-i0-i2/progress.md`, entrada "FINAL REVIEW"). Contrato del ticket: `docs/infra.md` (sección del ticket) y `infra/gateway/testdata/ticket_vectors.json` (55 casos, es el oráculo del motor).

## Global Constraints

- Máquina: Windows 10, 8,9 GB de RAM, ~8 GB libres en C (99 % usado). El motor se compila **solo con `-j1`**: `cmake --build build-client --target cataclysm cataclysm-server -j1`; entorno MSYS2 UCRT64: `export PATH=/c/msys64/ucrt64/bin:$PATH MSYSTEM=UCRT64 MSYSTEM_PREFIX=C:/msys64/ucrt64`. **Prohibido editar cabeceras del motor** (`game.h`, `current_avatar.h`, `cached_options.h`…): cada una fuerza 1-2 h de recompilación; las necesidades de cabecera se anotan y se difieren. Se pueden editar `.cpp` de la lista aprobada, archivos nuevos `server_*`/`net_*`, `src/CMakeLists.txt`/`CMakeLists.txt`.
- Antes de compilar medir memoria libre; con < 3 GB no compilar. Autotests con arranque del motor tardan 3-7 min: de uno en uno, con bucle acotado esperando la línea `RESULT:`.
- El juego de un solo jugador y todos los modos actuales del servidor **no cambian**: todo va detrás de `--db` y de la opción CMake `DB` (con `DB=OFF` el binario no depende de libpq).
- Contraseñas, tickets, `TICKET_SECRET` y `DATABASE_URL` no se imprimen ni se registran; el secreto entra por entorno, nunca por línea de comandos.
- Ticket (contrato del gateway, exacto): `base64url(payload_json) + "." + base64url(HMAC-SHA256(secret, payload_b64))` sin relleno `=`; payload `{"acc":uuid,"wld":uuid,"chr":uuid|null,"exp":unix}` con ese orden de campos; comprobar en este orden: longitud ≤ 1024 y estructura → firma (`CRYPTO_memcmp`, 32 bytes, sobre el `payload_b64` recibido, **antes** de parsear) → gramática estricta del payload (regex anclada, UUID canónicos en minúsculas, `exp` como entero de 64 bits con comprobación de desbordamiento, nunca double) → expirado si `now >= exp` → mundo. Base64url estricto: rechazar bits finales no nulos, `len % 4 == 1`, relleno, espacios y saltos de línea.
- La política ante fallos de PostgreSQL: **la admisión falla cerrada** (rechazo `unavailable`); los jugadores ya conectados siguen jugando; las escrituras se acumulan en memoria y se reintentan; se registra un aviso limitado (no una línea por intento).
- Reglas de admisión: una sola conexión activa por cuenta y mundo (**la más reciente gana**: la anterior se guarda y recibe `DISCONNECT` con motivo `replaced`); `accounts.banned` se re-comprueba por `libpq` en cada admisión; el `chr` del ticket es solo una pista: se relee el personaje vivo en la BD; el desfase de reloj se registra al admitir (margen `exp - now`).
- Guardado: inmediato al crear personaje, al salir, al morir y al apagar (SIGTERM); resto por lotes cada 30 s solo si cambió (`--save-interval-sec`). Escrituras con control de versión (`version`) y en una transacción.
- Roles mínimos (Task 2): el gateway **solo lee** `characters`; el motor solo accede a lo que necesita; las migraciones usan el superusuario.
- Mantener las reglas de las fases anteriores: comandos git simples y separados; `make` de MSYS2 con `export PATH=$PATH:/c/msys64/usr/bin` (AL FINAL); destructivos con `CONFIRM=yes` en línea de comandos; nada de `prune`.

## Review Focus

1. **PostgreSQL caído en el momento de admitir**: rechazo `unavailable`, sin colgar el bucle del tick ni a los ya conectados; recuperación sola (Tasks 8, 10).
2. **Dos admisiones simultáneas de la misma cuenta** (carrera en la primera entrada y doble conexión): exactamente un personaje vivo y una conexión activa; `23505 characters_one_alive_uidx` significa "carga el existente" (Tasks 8, 9, 10).
3. **Ticket expirado, de otro mundo, manipulado o con desfase de reloj** (host vs VM de Docker) → rechazo con el motivo correcto y sin efectos (Tasks 6, 9, 11).
4. **Personaje guardado con otra versión del motor o JSON que no carga**: no perder datos; negar la admisión con motivo claro y conservar la fila intacta (Tasks 7, 8, 10).
5. **`kill -9` del motor a mitad de un guardado**: se pierde como máximo N segundos y nunca queda un estado corrupto (escritura transaccional con versión) (Tasks 8, 11).

## File Structure

```
infra/db/migrations/000003_hardening.{up,down}.sql   # CHECKs, índices, saved_at
infra/db/roles.sql, infra/Makefile (roles, backup, restore-test), infra/docker-compose.yml, infra/.env.example
infra/gateway/…                                      # arrastres (RevokeSession, Retry-After, purga de sesiones)
src/server_db.h/.cpp          # envoltorio de libpq: conexión, consultas parametrizadas, cola de reintentos
src/server_ticket.h/.cpp      # verificación del ticket (OpenSSL HMAC, gramática estricta)
src/server_admission.h/.cpp   # admisión: ticket + baneo + personaje + una conexión por cuenta
src/net_protocol.h            # mensaje HANDSHAKE_TICKET y códigos de rechazo (cabecera de red propia, no del motor)
src/server_main.cpp, src/server_headless.cpp, src/server_world_step.cpp, src/net_server.cpp, src/net_client.cpp
src/CMakeLists.txt, CMakeLists.txt   # opción DB, libpq y OpenSSL
tools/probe/ (o src/probe_main.cpp)  # cliente de prueba sin pantalla
docs/infra.md                        # sección I3
```

---

### Task 1: Migración 000003 (restricciones, índices, `saved_at`) y guarda de `migrate-down`

**Files:**
- Create: `infra/db/migrations/000003_hardening.up.sql`, `000003_hardening.down.sql`
- Modify: `infra/db/tests/schema_test.sh`, `infra/Makefile` (guarda), `infra/gateway/internal/store/store.go` (`order by slug collate "C"`), `docs/infra.md`

**Interfaces:**
- Produces: `worlds.slug` CHECK `^[a-z0-9-]{1,64}$`; `worlds.status` CHECK in (`active`,`inactive`); `accounts.role` CHECK in (`player`,`admin`); `worlds.time_scale > 0`; columna `characters.saved_at timestamptz`; índices `sessions(expires_at)`, `audit_log(created_at)`, `characters(world_id)`, `characters(account_id)`; `make migrate-down` se niega (código ≠ 0, mensaje en español) si `characters` tiene filas, aunque venga `CONFIRM=yes`, salvo `FORCE_WITH_BACKUP=yes` junto a un volcado reciente (archivo `infra/backups/*.sql` de menos de 1 h).

- [ ] **Step 1: Ampliar `schema_test.sh` primero** (debe fallar): cada CHECK nuevo se prueba con `expect_fail` exigiendo SQLSTATE `23514` y el nombre de la restricción (comprobar los nombres reales con `\d`); existen los 4 índices; `saved_at` existe y admite NULL; los datos semilla siguen cumpliendo los CHECK; `down` de 000003 deja el esquema de 000002; `migrate-down` bloqueado cuando hay un personaje (insertar uno desechable con cuenta y mundo desechables, comprobar que el comando sale ≠ 0 y que el personaje sigue) y permitido sin personajes.
- [ ] **Step 2: Correr y ver fallar. Escribir la migración y la guarda** (el DOWN de 000001 hace `DROP TABLE characters`: la guarda se aplica a cualquier `down` que pase por 000001; documentar).
- [ ] **Step 3: `ListWorlds` con `order by slug collate "C"`** + test Go (`a-c` ordena antes que `ab` en orden de bytes).
- [ ] **Step 4: Verificar:** `make migrate`, `make test-schema` (y selfcheck), `make test`; sabotaje: quitar un CHECK → su comprobación falla; revertir. **Commit** `infra: migration 000003 (checks, indexes, saved_at) and migrate-down guard`.

---

### Task 2: Base de datos de pruebas y roles con permisos mínimos

**Files:**
- Create: `infra/db/roles.sql`, `infra/db/tests/roles_test.sh`
- Modify: `infra/docker-compose.yml` (gateway y gateway-test usan sus roles/BD), `infra/.env.example`, `infra/Makefile` (`roles`, `test-roles`), `docs/infra.md`

**Interfaces:**
- Produces: base `cdda_test` (misma estructura por migraciones, `make migrate-test`); roles `cdda_gateway` (SELECT/INSERT/UPDATE/DELETE en `accounts`, `sessions`, `audit_log`; SELECT en `worlds`, `world_clock`, `characters`) y `cdda_engine` (SELECT de `accounts(id, banned)`; SELECT en `worlds`; SELECT/INSERT/UPDATE en `characters`; SELECT/UPDATE en `world_clock`; INSERT en `audit_log`; nada en `sessions`); contraseñas aleatorias solo en `infra/.env` (`GATEWAY_DB_PASSWORD`, `ENGINE_DB_PASSWORD`, alfanuméricas); `make roles` idempotente; el gateway y `make test`/`schema_test.sh`/`e2e` dejan de usar el superusuario y las pruebas de Go usan `cdda_test`.

- [ ] **Step 1: Escribir `roles_test.sh` primero** (falla): con la conexión de cada rol comprobar permitido/denegado con SQLSTATE exacto (`42501` permission denied): el gateway puede insertar en `accounts` y **no** en `characters`; el motor puede insertar/actualizar `characters` y **no** leer `sessions` ni `accounts.password_hash`; el motor no puede `DELETE` en ninguna tabla; ningún rol puede crear tablas ni es superusuario (`rolsuper=f`); `make roles` dos veces no cambia nada.
- [ ] **Step 2: Implementar** `roles.sql` (idempotente con `DO $$ … IF NOT EXISTS …`, contraseñas por variable psql, nunca en el archivo), `make roles` y `make migrate-test`; cambiar compose y variables.
- [ ] **Step 3: Verificar:** `make test` (ahora contra `cdda_test` con `cdda_gateway`), `make e2e` y `make test-schema` verdes con los roles nuevos; sabotaje: conceder `INSERT` sobre `characters` al gateway → `roles_test` falla; revertir. **Commit** `infra: test database and least-privilege roles`.

---

### Task 3: Arrastres del gateway (revocación acotada, `Retry-After`, purga de sesiones)

**Files:**
- Modify: `infra/gateway/internal/store/store.go`, `internal/api/server.go`, `internal/api/login.go`, `cmd/gateway/main.go`, tests correspondientes, `docs/infra.md`

**Interfaces:**
- Produces: `store.RevokeSession(ctx, sessionID, accountID string) error` con predicado `account_id` en SQL (la propiedad ya no depende solo del código Go); el 503 del limitador lleva `Retry-After: 1` igual que el de la cola argon2; `store.PurgeExpiredSessions(ctx, now time.Time) (int64, error)` y un bucle en `main.go` que lo llama cada hora (cancelable, con la hora inyectada en las pruebas); `TestRegisterInvalidInputs` acota sus conteos de tabla a las filas de su token.

- [ ] **Step 1: Escribir primero:** `TestRevokeSessionRequiresOwner` (cuenta B no revoca la sesión de A, contra la BD real), `TestLimiterUnavailableHasRetryAfter`, `TestPurgeExpiredSessions` (borra solo las expiradas, mantiene las vivas y las revocadas no expiradas, devuelve el recuento), `TestRegisterInvalidInputsScopedCounts`. Ver fallar.
- [ ] **Step 2: Implementar y verificar** (`make test`, `make e2e`); sabotaje: quitar el predicado → falla `TestRevokeSessionRequiresOwner`. **Commit** `infra: gateway carry-forward fixes (owner-scoped revoke, retry-after, session purge)`.

---

### Task 4: Copias de seguridad y restauración

**Files:**
- Create: `infra/db/backup.sh`, `infra/db/tests/backup_test.sh`
- Modify: `infra/Makefile` (`backup`, `restore-test`), `.gitignore` (`infra/backups/`), `docs/infra.md`

**Interfaces:**
- Produces: `make backup` = `pg_dump` (formato personalizado, comprimido) de `cdda` dentro del contenedor a `infra/backups/cdda-<UTC>.dump` con permisos restringidos, sin contraseñas en la línea de comandos, y rotación de las últimas N=7; `make restore-test` restaura el último volcado en una base temporal `cdda_restore_check`, compara el recuento de filas por tabla y la hash de `characters` con la original, y borra la temporal; `make backup` documenta cómo tomar a la vez el volumen del mundo (`docker run --rm -v … tar`), pendiente de I4.

- [ ] **Step 1: Escribir `backup_test.sh` primero** (falla): con un personaje desechable en `cdda_test`, `backup` produce un archivo no vacío con permisos 600; `restore-test` coincide fila a fila; un volcado corrupto (truncado) hace fallar `restore-test` con código ≠ 0; la rotación conserva N archivos; no queda la base temporal tras un fallo.
- [ ] **Step 2: Implementar y verificar**; sabotaje: omitir la tabla `characters` del volcado → `restore-test` falla. **Commit** `infra: pg_dump backup and verified restore`.

---

### Task 5: Compilación con `libpq` y OpenSSL: opción `DB` y `server_db` (conexión)

**Files:**
- Create: `src/server_db.h`, `src/server_db.cpp`
- Modify: `CMakeLists.txt`, `src/CMakeLists.txt`, `src/server_headless.h/.cpp` (`--db-selftest`), `src/server_main.cpp` (flag), `docs/infra.md`

**Interfaces:**
- Consumes: Task 2 (roles y `cdda_test`).
- Produces: opción CMake `DB` (OFF por defecto; ON requiere `NET=ON`): enlaza `libpq` y `OpenSSL::Crypto` solo al objetivo `cataclysm-server`; `class server_db { static std::unique_ptr<server_db> connect( const std::string &conninfo, std::string &err ); bool ping( std::string &err ); … }` con timeouts de conexión (5 s) y de consulta, solo consultas parametrizadas (`PQexecParams`); `int run_db_selftest( const std::string &user_dir )` que lee `DATABASE_URL` del entorno, conecta con el rol del motor, hace `select 1`, verifica que el rol NO es superusuario y que no puede leer `sessions`, y sale con `RESULT: PASS|FAIL`.

- [ ] **Step 1 (acción del usuario, pedir permiso antes):** instalar el paquete `mingw-w64-ucrt-x86_64-postgresql` en MSYS2 (`pacman -S --needed`); medir disco antes y después; si falta espacio, parar e informar. Anotar la versión instalada de `libpq`.
- [ ] **Step 2: Escribir primero el autotest `--db-selftest`** (falla: no existe) y la opción CMake; compilar con `-DNET=ON -DDB=ON` (medir memoria antes; `-j1`; como solo se añaden archivos nuevos no se espera recompilar el motor entero).
- [ ] **Step 3: Verificar:** `--db-selftest` PASS contra `cdda_test`; con la base parada → FAIL claro y rápido (< 10 s); con `DB=OFF` el servidor compila y funciona como antes (regresión `--headless-selftest`); sabotaje: usar el rol superusuario en la prueba → la comprobación de "no superusuario" falla. **Commit** `server: libpq connection module and --db-selftest`.

---

### Task 6: Verificación del ticket en C++ (contra los 55 vectores)

**Files:**
- Create: `src/server_ticket.h`, `src/server_ticket.cpp`
- Modify: `src/server_headless.h/.cpp` (`--ticket-selftest`), `src/CMakeLists.txt`, `docs/infra.md`

**Interfaces:**
- Produces: `enum class ticket_error { ok, malformed, bad_signature, expired, wrong_world }` y `struct ticket_payload { std::string acc, wld; std::optional<std::string> chr; int64_t exp; }`; `ticket_error verify_ticket( const std::string &secret, const std::string &ticket, int64_t now_unix, const std::string &want_world, ticket_payload &out )` implementada **exactamente** con el orden y la estrictitud de Global Constraints (base64url estricto propio, HMAC por OpenSSL `HMAC()` con `EVP_sha256`, comparación `CRYPTO_memcmp`, gramática con comprobación manual o `std::regex` anclada, `exp` por `strtoll` con control de `errno` y de dígitos); `int run_ticket_selftest( const std::string &vectors_path )` que carga `infra/gateway/testdata/ticket_vectors.json` con `JsonIn`/`JsonObject` del motor, ejecuta **cada** caso y exige el resultado exacto (`ok` o el nombre del error), y falla si el archivo no tiene los casos esperados (≥ 55).

- [ ] **Step 1: Escribir primero el autotest** (falla: `verify_ticket` no existe): consume el archivo de vectores sin modificarlo; imprime `OK <caso>`/`FAIL <caso>: esperado X, obtenido Y`; recuento final.
- [ ] **Step 2: Implementar.** Lectura del secreto: función aparte `std::string read_ticket_secret_from_env()` (variable `TICKET_SECRET`, ≥ 32 caracteres, error claro si falta; el autotest usa el secreto de prueba del archivo de vectores).
- [ ] **Step 3: Verificar:** 55/55; casos extra propios (ticket de 1025 bytes, cadena con `\0` incrustado, `exp` negativo, secreto vacío) deben dar `malformed`/error esperado sin colgarse ni desbordar; sabotajes (cada uno debe hacer fallar casos concretos y revertirse): decodificador base64 laxo, comparación con `memcmp` normal y `exp` por `double`, saltar la comprobación de longitud. **Commit** `server: C++ ticket verification against the gateway vectors`.

---

### Task 7: Prueba de viabilidad de `jsonb` con un personaje real (puerta del plan)

**Files:**
- Modify: `src/server_headless.cpp/.h` (`--character-jsonb-spike`), `docs/infra.md` o `docs/superpowers/specs/2026-11-22-infra-i3-jsonb-spike.md`

**Interfaces:**
- Consumes: Tasks 2 y 5.
- Produces: un autotest que arranca el motor sin pantalla, crea con `add_extra_avatar` un personaje, le da estado reconocible (posición, daño en una parte del cuerpo, un objeto con cargas dentro de un contenedor, una habilidad con experiencia, un efecto y una mutación si es sencillo), lo serializa con `avatar::store` a texto JSON, lo escribe en una columna `jsonb` de `cdda_test` (tabla temporal con la misma forma que `characters.data`), lo relee, lo carga en un avatar nuevo con `avatar::load` y compara campo a campo; informa de las diferencias de texto (orden de claves, espacios) y de qué se pierde; documenta el tamaño típico del JSON y el tiempo de serialización + escritura (medido: mediana y p99 de 50 repeticiones) para decidir si la escritura bloqueante en el hilo del tick es aceptable (< 50 ms).

- [ ] **Step 1: Escribir primero el autotest con las comparaciones** (falla hasta que el ciclo funcione) y los recuentos de tiempo.
- [ ] **Step 2: Ejecutar y documentar** los hallazgos: ¿el ciclo `jsonb` conserva todo lo necesario?; ¿`NaN`/`Infinity` aparecen alguna vez?; tamaño; latencia. **Decisión escrita en el documento:** guardar `data` como `jsonb` (si el ciclo conserva todo) o como `text` en una columna aparte (si no). **Puerta:** si el ciclo pierde datos de forma que afecta al juego, parar el plan e informar al usuario con opciones; no cambiar el esquema por cuenta propia.
- [ ] **Step 3: Sabotaje:** truncar el JSON antes de escribirlo → la comparación falla. **Commit** `server: jsonb round-trip spike for a real avatar`.

---

### Task 8: Repositorio de personajes en `server_db`

**Files:**
- Modify: `src/server_db.h/.cpp`, `src/server_headless.cpp` (`--characters-selftest`), `docs/infra.md`

**Interfaces:**
- Consumes: Tasks 5 y 7 (decisión de formato de `data`).
- Produces (todo con consultas parametrizadas, UUID validados en C++ antes de usarlos): `bool world_id_by_slug( const std::string &slug, std::string &world_id, std::string &err )`; `enum class account_state { ok, banned, missing }` y `account_state check_account( const std::string &acc, std::string &err )`; `struct stored_character { std::string id; std::string name; int version; std::string data; int x, y, z; }`; `std::optional<stored_character> alive_character( acc, world, err )`; `bool create_character( acc, world, name, data, x, y, z, stored_character &out, err )` que ante `23505 characters_one_alive_uidx` **relee y devuelve el existente**; `bool save_character( id, expected_version, data, x, y, z, err )` en una transacción con `update … where id=$1 and version=$2` + `version=version+1` + `saved_at=now()` (devuelve `conflict` si la versión no coincide); `bool mark_dead( id, cause, err )` (`status='dead'`, `died_at`, `death_cause`); `bool append_audit( world, actor, event, payload_json, err )`; `bool update_clock( world, turn, err )`; y una cola de reintentos en memoria (`flush_pending()` llamado desde el bucle con tope de tamaño y de frecuencia de aviso) que acumula `save_character`/`audit`/`clock` cuando la base falla y los reintenta al volver (la cola no admite lecturas).

- [ ] **Step 1: Escribir primero `--characters-selftest`** (contra `cdda_test` con el rol del motor; falla): crear → releer igual; **carrera**: dos hilos llaman a `create_character` a la vez para la misma cuenta y mundo → un único personaje vivo y ambos reciben el mismo `id`; guardar con versión correcta incrementa; guardar con versión vieja devuelve `conflict` y no cambia la fila; `mark_dead` y luego `alive_character` devuelve vacío y se puede crear otro; cuenta baneada → `banned`; cuenta inexistente → `missing`; con la base parada (parar el contenedor con un hook de prueba o conectando a un puerto cerrado) los guardados quedan en cola y al volver se escriben en orden; la cola respeta su tope; el aviso se limita a uno cada 10 s.
- [ ] **Step 2: Implementar y verificar** (autotest PASS; regresión `--db-selftest`); sabotajes (cada uno falla un caso y se revierte): quitar el `where version=$2`; no manejar `23505`; perder el orden de la cola. **Commit** `server: character repository with versioned saves and retry queue`.

---

### Task 9: Protocolo con ticket y módulo de admisión

**Files:**
- Create: `src/server_admission.h`, `src/server_admission.cpp`
- Modify: `src/net_protocol.h`, `src/net_server.h/.cpp`, `src/net_client.h/.cpp`, `src/server_headless.cpp` (`--admission-selftest`), `docs/infra.md`

**Interfaces:**
- Consumes: Tasks 6 y 8.
- Produces: en `net_protocol.h` (cabecera de red propia): `NetMsgType::HANDSHAKE_TICKET = 6`, `struct NetHandshakeTicket { NetHeader header; uint32_t protocol_version; char ticket[1025]; }` (cadena terminada en NUL, 1024 máx.), `NetHandshakeAck` ampliado con `uint8_t reject_code` y `enum class NetReject : uint8_t { none=0, version=1, ticket_malformed=2, ticket_signature=3, ticket_expired=4, ticket_world=5, banned=6, unavailable=7, server_full=8, replaced=9 }`; `NET_PROTOCOL_VERSION_TICKET = 2`; `NetServer` en modo ticket rechaza el handshake antiguo y en modo antiguo rechaza el de ticket (el comportamiento sin `--db` no cambia); `NetClient` gana `connect_with_ticket( host, port, ticket )`. `admission` : `struct admission_result { bool ok; NetReject code; std::string account, world, character_id; bool created; int64_t expiry_margin_s; }` y `admission_result admit( const std::string &ticket, int64_t now_unix )` que ejecuta en orden: verificar ticket → `check_account` (baneada → `banned`; `unavailable` si la BD falla) → mundo del ticket == mundo del servidor → `alive_character` (la fila manda; `chr` del ticket solo se compara y se registra si difiere) → si no hay, `create_character` reservando el nombre; registra el margen `exp - now` y avisa si es < 5 s o si el ticket parece venir "del futuro" (desfase de reloj); el registro de conexiones activas por cuenta (`std::map<account, client_id>`) hace ganar a la más reciente y devuelve el id de cliente anterior para expulsarlo.

- [ ] **Step 1: Escribir primero `--admission-selftest`** (falla), con reloj inyectado y la BD de pruebas: ticket válido sin personaje → crea y admite; segundo ticket de la misma cuenta → admite la misma fila y marca la conexión anterior para expulsión (`replaced`); ticket expirado/de otro mundo/manipulado/malformado → códigos exactos y **sin** tocar la BD (contador de consultas); cuenta baneada → `banned`; BD caída → `unavailable` (no `malformed`); `chr` del ticket distinto del vivo → se admite el de la BD y se audita; el hilo de 2 admisiones simultáneas de la misma cuenta → un personaje y una conexión activa; handshake antiguo en modo ticket → `version`.
- [ ] **Step 2: Implementar y verificar;** sabotajes: admitir sin re-comprobar baneo; confiar en `chr` del ticket; no expulsar la conexión anterior. **Commit** `server: ticket handshake and admission logic`.

---

### Task 10: Integración en el servidor del motor (guardado y ciclo de vida)

**Files:**
- Modify: `src/server_main.cpp`, `src/server_headless.cpp`, `src/server_world_step.cpp` (y su cabecera de servidor), `src/net_server.cpp`, `docs/infra.md`

**Interfaces:**
- Consumes: Tasks 8 y 9.
- Produces: banderas `--db`, `--world-slug SLUG`, `--save-interval-sec N` (30 por defecto); entorno `DATABASE_URL` y `TICKET_SECRET` (error claro si faltan con `--db`; el secreto nunca por línea de comandos); al admitir: se carga el avatar desde `stored_character.data` con la API de avatares del servidor (`add_extra_avatar` ampliado en archivo `server_*` sin tocar cabeceras del motor) o se crea uno nuevo con `pick_start_tile` si `created`, **se reservan los identificadores** del personaje cargado con la API pública `raise_ids`/`take_ids` para que no choquen con los de NPC y monstruos nuevos, y se coloca en su posición guardada (o en una casilla libre cercana si está ocupada); al desconectar (o al ser reemplazada): guardar, quitar el avatar y registrar auditoría; muerte: `mark_dead` y auditoría; guardado periódico solo de los avatares con cambios (hash del JSON); `SIGTERM`/apagado: guardar a todos y salir por la ruta única `finish()`; reloj del mundo y `world_clock` actualizados cada guardado de lote; la BD caída no detiene el tick: las escrituras van a la cola de la Task 8.

- [ ] **Step 1: Escribir primero `--persistence-selftest`** (falla): arranca el motor con BD de pruebas, admite una cuenta (sin personaje → crea), muta el avatar (posición, daño, objeto, habilidad), fuerza un guardado de lote, **mata el proceso hijo** (`kill -9` equivalente en Windows: terminar el proceso) y arranca otro motor que admite la misma cuenta: se restauran posición, HP, objeto y habilidad; la pérdida respecto al estado mutado nunca excede `save-interval`; los identificadores del personaje restaurado no se repiten en NPC creados después.
- [ ] **Step 2: Implementar.** Mantener sin cambios todos los modos previos (`--headless-selftest`, `--world-selftest`, `--avatars-selftest`, `--zones-selftest`, `--headless-mode-selftest`).
- [ ] **Step 3: Verificar:** `--persistence-selftest` PASS; regresión de los cinco autotests previos PASS (de uno en uno); sabotajes: guardar sin transacción de versión, no reservar identificadores, no guardar al desconectar. **Commit** `server: wire admission and character persistence into the dedicated server`.

---

### Task 11: Cliente de prueba, aceptación de I3 y cierre

**Files:**
- Create: `src/probe_main.cpp` (objetivo `cataclysm-probe`, sin SDL ni motor), `infra/e2e/e2e-engine.sh`
- Modify: `src/CMakeLists.txt`, `infra/Makefile` (`e2e-engine`), `docs/infra.md`

**Interfaces:**
- Consumes: Tasks 1-10.
- Produces: `cataclysm-probe --host H --port P` que lee el ticket de la entrada estándar (nunca por argumento), conecta con `connect_with_ticket`, imprime `ADMITTED player_id=…` o `REJECTED <motivo>` y sale 0/1; `make e2e-engine`: con la pila y el motor del repositorio ya compilado, arranca el motor (`--db --world-slug valle-muerto`) con `DATABASE_URL` del rol del motor y `TICKET_SECRET` por entorno, ejecuta con `curl` registro → login → `join` → ticket → `probe` ADMITTED; un ticket manipulado → REJECTED `ticket_signature`; el mismo ticket tras 61 s → `ticket_expired`; cuenta baneada (marcar en la BD) → `banned`; segunda conexión de la misma cuenta → la primera recibe `replaced`; pararlo con SIGTERM guarda y la fila `characters` queda con `saved_at` reciente; limpieza de lo suyo.

- [ ] **Step 1: Escribir primero el script y el probe** (falla); respetar el presupuesto de peticiones del gateway (60/min compartido).
- [ ] **Step 2: Pruebas de fallo reales:** parar PostgreSQL durante el juego → los conectados siguen, una admisión nueva da `unavailable`, al volver se guardan los cambios en cola; `kill` del motor y reconexión restaura estado; revertir cualquier sabotaje.
- [ ] **Step 3: Cierre:** regresión completa (todos los autotests del motor de I3 y previos + `make test`, `make test-schema`, `make test-roles`, `backup_test`, `make e2e`, `make e2e-engine`), medir disco/memoria antes y después, escribir en `docs/infra.md` la sección I3 (cómo arrancar el motor con `--db`, variables, roles, copias de seguridad, política de admisión, límites conocidos: una conexión por cuenta, ticket reutilizable 60 s, desfase de reloj con `docker run --rm alpine date`) y la lista de lo que deja para I4 (contenedor Linux, UDP publicado, `stop_grace_period`, endurecimiento, Alpine soportado, `.dockerignore` del motor). **Commit** `server: probe client, I3 acceptance and close-out`.
