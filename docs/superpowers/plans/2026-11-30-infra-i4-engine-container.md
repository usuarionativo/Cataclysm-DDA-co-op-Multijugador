# Fase I4 (motor en contenedor Linux) · Plan de implementación

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `docker compose up` levanta PostgreSQL, Redis, gateway y el motor (`cataclysm-server`) en Linux; reiniciar el motor no pierde cuentas, personajes ni mundo.

**Architecture:** una imagen multietapa `docker/engine.Dockerfile` compila el servidor desde el mismo código que MSYS2 compila en Windows; la imagen final lleva el binario y `data/`. El mundo vive en un volumen. El motor habla con PostgreSQL por la red interna de compose y publica un puerto UDP en `127.0.0.1`.

**Tech Stack:** Docker Compose (`cdda-infra`), Debian slim (glibc) para compilar y ejecutar, CMake + Ninja + ccache, ncurses, libpq, OpenSSL, ENet (el del árbol), Go (gateway).

**Spec:** `docs/superpowers/specs/2026-11-22-infrastructure-first-design.md` (§5, §6 I4, §7.1). Lista de pendientes: `docs/infra.md`, «Lo que queda para I4».

## Global Constraints

- **No se mide el disco** (orden del usuario). Sustituye a la regla de §7 del diseño. Si una construcción falla con `no space left on device`, se para y se informa; no se hace `prune` ni se borra nada sin permiso.
- Compilar con `-j1`, un proceso pesado cada vez. Si el sistema o Claude Code paran una tarea por memoria, no se relanza sin permiso del usuario.
- **No está verificado que el servidor compile en Linux** (diseño §7.1): la Task 1 es una puerta. Si falla por memoria o disco, se para. Compilación cruzada o CI externa solo con aprobación.
- El motor sigue compilando con MSYS2 en Windows y el juego de un jugador no cambia.
- Cabeceras del motor y archivos del motor fuera de la lista aprobada: no se editan sin preguntar. Si Linux lo exige, se para y se pregunta con el error exacto.
- Debian slim en lugar de Alpine para el motor: glibc evita los problemas de musl y del enlace estático. `DYNAMIC_LINKING=ON`.
- Solo se tocan los contenedores de `cdda-infra`. Nunca `down -v`, `clean`, `prune` ni `migrate-down` real.
- Secretos solo por entorno; nunca en la imagen, en argv ni en registros.
- Puertos publicados solo en `127.0.0.1`.
- Pruebas contra `cdda_test`; solo los e2e escriben en `cdda` y la dejan como estaba.

## Review Focus

1. **Parada del contenedor con partida en marcha** (`docker compose stop engine`): la señal llega al proceso (PID 1), guarda, y sale antes de `stop_grace_period`. Prueba en Task 6.
2. **Volumen del mundo vacío, a medias o con `server.lock` huérfano** tras un SIGKILL: el contenedor arranca solo, sin recrear ni sobrescribir un mundo existente. Prueba en Task 6.
3. **Base congelada** (`docker pause postgres`): el tick sigue y el apagado termina en un plazo acotado. Prueba en Task 3.
4. **Guardados hechos en Windows leídos en Linux** (rutas, mayúsculas, fin de línea): el contenedor crea y relee su propio mundo; no se promete portar mundos de Windows. Se documenta en Task 7.
5. **Paquete UDP desde un cliente no autenticado**: no recibe estado de otros jugadores. Prueba en Task 5.

---

### Task 1: Puerta de viabilidad — compilar el servidor en Linux

**Files:** Create: `.dockerignore`, `docker/engine.Dockerfile` (etapa `build`).

**Interfaces:** Produces: `docker build --target build -f docker/engine.Dockerfile -t cdda-engine:build .` deja `/out/cataclysm-server` y `/out/cataclysm-probe`.

- [ ] **Step 1:** `.dockerignore` por lista de permitidos: solo `CMakeLists.txt`, `CMakeModules/`, `src/`, `data/`, `lang/CMakeLists.txt` y lo que la configuración pida. Excluir `build*`, `.git`, `.claude`, `.superpowers`, `infra/.env`.
- [ ] **Step 2:** Etapa `build`: `-DCURSES=ON -DTILES=OFF -DSOUND=OFF -DNET=ON -DDB=OFF -DDYNAMIC_LINKING=ON -DTESTS=OFF -DLOCALIZE=OFF -DBACKTRACE=OFF`, ccache en `--mount=type=cache`, `cmake --build -j1`.
- [ ] **Step 3:** Antes de lanzar, comprobar memoria libre y avisar al usuario de que la construcción puede tardar horas. La caché de ccache permite reanudar.
- [ ] **Step 4 (puerta):** informar: compila sí/no, errores de portabilidad (archivo y línea), memoria usada. Si exige editar archivos fuera de la lista aprobada, parar y preguntar.
- [ ] **Step 5:** Commit `infra: engine build stage for Linux`.

### Task 2: DB=ON y autotests sin base de datos en Linux

**Files:** Modify: `docker/engine.Dockerfile`; `src/server_*.cpp` y `src/CMakeLists.txt` solo donde Linux lo exija. Create: `infra/engine-linux-selftests.sh`; objetivo `make engine-linux-selftests`.

- [ ] **Step 1:** Activar `-DDB=ON` con `libpq-dev` y `libssl-dev`.
- [ ] **Step 2:** El script ejecuta en el contenedor, de uno en uno y con `--user-dir` temporal: `--headless-selftest`, `--world-selftest`, `--avatars-selftest`, `--zones-selftest`, `--headless-mode-selftest`, `--ticket-selftest`. Esperado: `RESULT: PASS` y código 0 en cada uno.
- [ ] **Step 3:** Verificar en Windows: `ninja -C build-client -n cataclysm-server` solo planea objetos del servidor, compila sin avisos y `--headless-selftest` sigue en PASS.
- [ ] **Step 4:** Commit `server: Linux port of the dedicated server`.

### Task 3: Plazo de consulta en el cliente (base congelada)

**Files:** Modify: `src/server_db.h`, `src/server_db.cpp`, `src/server_characters_selftest.cpp`, `docs/infra.md`.

**Interfaces:** Produces: `server_db` gana una opción `query_deadline_ms` (por defecto 8000, mayor que `statement_timeout`); al vencer, `query` devuelve error sin SQLSTATE (transitorio según `classify`) y cierra la conexión. Los consumidores no cambian.

- [ ] **Step 1:** Prueba que falla: contra un servidor de juguete que acepta y enmudece (patrón del paso del `--db-selftest`), `query` vuelve en ≤ `query_deadline_ms` + 2000. Hoy se cuelga; la prueba lleva watchdog.
- [ ] **Step 2:** Implementar con `PQsendQueryParams`, `PQconsumeInput` y espera sobre el socket con plazo; `PQreset` también acotado.
- [ ] **Step 3:** Un guardado cuya respuesta se pierde por el plazo se resuelve con `save_was_applied` (ya existe); caso de prueba en `--characters-selftest`.
- [ ] **Step 4:** Actualizar «Apagado y cota de pérdida» con la cota nueva, incluido el lector de filas (`reader.stop()`), que hoy falta en la suma.
- [ ] **Step 5:** `--db-selftest`, `make engine-characters`, `engine-persistence` en PASS. Commit `server: client-side deadline for database queries`.

### Task 4: Primera admisión tras una caída

**Files:** Modify: `src/server_admission.cpp`, `src/server_admission_selftest.cpp`.

- [ ] **Step 1:** Prueba que falla: se mata el backend del hilo de admisión desde la conexión de fixtures (Ruling 6) y la siguiente admisión debe dar `ok`, no `unavailable`.
- [ ] **Step 2:** Ante un fallo de clase conexión en `check_account` (solo lectura), reconectar y repetir una vez. Nunca repetir escrituras.
- [ ] **Step 3:** Con la base realmente caída sigue dando `unavailable`. `make engine-admission` en PASS. Commit `server: retry the first admission read after a stale connection`.

### Task 5: No enviar estado a conexiones sin autenticar

**Files:** Modify: `src/net_server.cpp`, `src/server_admission_selftest.cpp`.

- [ ] **Step 1:** Prueba que falla: en modo ticket, un cliente conectado sin ticket no recibe lo emitido con `broadcast_except`/`send_to` de estado.
- [ ] **Step 2:** En modo ticket, `broadcast` y `broadcast_except` saltan a los no autenticados; `send_to` conserva los acks y rechazos del saludo. El modo antiguo no cambia.
- [ ] **Step 3:** `make engine-admission` en PASS. Comprobar que el juego en Windows solo reenlaza. Commit `server: never relay state to unauthenticated peers`.

### Task 6: Imagen de ejecución y servicio `engine` en compose

**Files:** Modify: `docker/engine.Dockerfile` (etapa `runtime`), `infra/docker-compose.yml`, `infra/.env.example`, `infra/Makefile`. Create: `docker/engine-entrypoint.sh`, `infra/e2e/engine-container-test.sh`.

**Interfaces:** Produces: servicio `engine`; variables `ENGINE_PORT` (7777), `ENGINE_WORLD_NAME` (`ValleMuerto`), `ENGINE_WORLD_SLUG` (`valle-muerto`), `ENGINE_DB_PASSWORD` (ya existe); volumen `engineworld` montado como `--user-dir`.

- [ ] **Step 1:** Prueba que falla (`make test-engine-container`): el servicio queda `healthy`; `compose stop engine` termina con código 0, registra `escritor detenido: lost=0` y tarda menos que el plazo; al volver a arrancar carga el mismo mundo (mismo marcador) sin crearlo de nuevo; tras `compose kill engine` arranca solo pese a `server.lock`.
- [ ] **Step 2:** `runtime`: `debian:*-slim`, usuario sin privilegios (UID 10001), solo binario, bibliotecas y `data/`.
- [ ] **Step 3:** El entrypoint crea el mundo con `--create-world` solo si no existe; quita `server.lock` solo cuando es seguro (un único contenedor por volumen, documentado); termina con `exec` para que las señales lleguen al motor.
- [ ] **Step 4:** Compose: `127.0.0.1:${ENGINE_PORT}:7777/udp`, `stop_signal: SIGINT`, `stop_grace_period: 90s`, `restart: unless-stopped`, `read_only: true` salvo el volumen y `/tmp`, `cap_drop: [ALL]`, `no-new-privileges`, rotación de logs, `DATABASE_URL` del rol `cdda_engine` y `TICKET_SECRET` por entorno. Healthcheck basado en la antigüedad del latido, no solo en que el proceso exista.
- [ ] **Step 5:** Commit `infra: containerized world engine service`.

### Task 7: Aceptación de I4

**Files:** Modify: `infra/e2e/e2e-engine.sh` (modo `--container`), `infra/db/backup.sh` o script nuevo `infra/world-backup.sh`, `infra/Makefile`, `docs/infra.md`.

- [ ] **Step 1:** Autotests con base de datos dentro del contenedor contra `cdda_test`: `--db-selftest`, `--characters-selftest`, `--admission-selftest`, `--persistence-selftest`, con los mismos guardas y limpieza que los scripts actuales.
- [ ] **Step 2:** `make e2e-engine-container`: el mismo recorrido de `e2e-engine` con el motor en compose y `cataclysm-probe.exe` en el anfitrión por UDP.
- [ ] **Step 3:** Reiniciar todo el stack (`compose restart`) conserva cuentas, personaje (misma versión o mayor) y mundo.
- [ ] **Step 4:** Copia del volumen del mundo junto al `pg_dump` (con el motor parado), y restauración probada en un volumen desechable.
- [ ] **Step 5:** Docs de I4 (español, con acentos): arranque, variables, parada, copias, límites y lo que queda para el cliente gráfico. Commit `infra: I4 acceptance and close-out`.

### Task 8: Gateway sobre una Alpine con soporte

**Files:** Modify: `infra/gateway/Dockerfile`.

- [ ] **Step 1:** Cambiar `alpine:3.20` por una versión con soporte, verificada en la fuente oficial en el momento de hacerlo.
- [ ] **Step 2:** `make test`, `make up` (healthy) y `make e2e` en PASS. Commit `infra: move the gateway runtime to a supported Alpine`.

---

## Fuera de I4

Cliente gráfico; Tasks 5-7 de la puerta de dos avatares; cifrado del canal y `jti`; cerrojo de mundo en la base; varios mundos.
