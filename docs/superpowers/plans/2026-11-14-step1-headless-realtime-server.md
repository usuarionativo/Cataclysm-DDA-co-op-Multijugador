# Paso 1 — Servidor headless con reloj real y mundo persistente

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `cataclysm-server --world NOMBRE` arranca el motor real de CDDA sin ventana, carga (o crea) un mundo, avanza 1 turno por segundo de reloj real aunque no haya clientes, y guarda el mundo periódicamente y al cerrar.

**Architecture:** `cataclysm-server` pasa a linkear `cataclysm-common` (el motor completo). El arranque sin ventana reutiliza el guard existente `test_mode` y la secuencia de `tests/test_main.cpp:93-172`. `do_turn()` NO se toca (se bloquea esperando input del avatar en `handle_action()`); el servidor tiene su propio `server_world::step()` que ejecuta solo la parte de mundo de `do_turn` (`src/do_turn.cpp:468-860`) en el mismo orden. Un `realtime_clock` puro (sin motor) decide cuándo toca el siguiente paso.

**Tech Stack:** C++17, CMake + Ninja (MSYS2), ENet (ya integrado, sin cambios en este paso), Catch2 (`tests/`).

**Spec:** `docs/superpowers/specs/2026-11-14-persistent-coop-server-design.md`

## Global Constraints

- Compilar sin errores ni warnings nuevos en `cataclysm`, `cataclysm-tiles` y `cataclysm-server` (`CLAUDE.md`, regla 8).
- Single-player sin `--connect` idéntico a hoy: **`src/do_turn.cpp` no se modifica** y los únicos cambios a archivos del motor son aditivos (una línea `friend` en `src/game.h`).
- Reloj real: **1 turno por segundo**, sin acumular turnos atrasados (un paso por iteración).
- Solo el servidor lee y escribe el save. Un mundo por proceso (ver Task 4).
- Los mensajes de `net_protocol.h` no cambian en este paso; el relay actual de `PLAYER_STATE` sigue funcionando.
- Fuera de alcance: cuentas, registro de personajes, muerte, protocolo nuevo, cliente delgado, selector de mundos, seguridad.
- **Task 1 es un gate bloqueante.** Si falla, no se ejecuta ninguna tarea posterior: se reporta el `FAIL` exacto al usuario.

## Hechos verificados en el árbol (no re-derivar)

| Hecho | Dónde |
|---|---|
| `cataclysm-server` hoy NO linkea el motor: solo `server_main.cpp` + `net_server.cpp` + `net_client.cpp` + `enet` | `src/CMakeLists.txt:293-316` |
| Con `NET=ON`, `net_server.cpp`, `net_client.cpp` y `net_coop.cpp` ya entran en `CATACLYSM_DDA_SOURCES` (y por tanto en `cataclysm-common`); listarlos otra vez en el ejecutable duplica símbolos | `src/CMakeLists.txt:37-48, 65` |
| `messages.cpp` se excluye de la librería común; cada ejecutable lo compila | `src/CMakeLists.txt:4, 47, 220, 231` |
| `test_mode` (`src/cached_options.cpp:7`) desactiva ventanas/popups en el motor | `src/cached_options.h:44` |
| La secuencia de arranque probada es `init_global_game_state`; **incluye crear un avatar, `create_custom_overmap` y `templatedir`** | `tests/test_main.cpp:93-172` |
| `do_turn` es `friend` de `game` (accede a privados como `npcs_dirty`, `gamemode`); `server_world::step` necesita el mismo acceso | `src/game.h:194` |
| `do_turn` bloquea en `g->handle_action()` mientras el avatar tenga movimientos | `src/do_turn.cpp:~570` |
| Los mundos de CDDA viven en `PATH_INFO::savedir()` (= `<user_dir>/save/<mundo>`); `g` y `world_generator->active_world` son globales → **un mundo por proceso** | `tests/test_main.cpp:131-140` |
| Ya existe el directorio de build `build-client` (Ninja, `NET=ON`, `CURSES=ON`, `TESTS=OFF`, Release) | `build-client/CMakeCache.txt` |
| `tests/` enumera sus fuentes con `file(GLOB ...)`: un `tests/*.cpp` nuevo entra solo | `tests/CMakeLists.txt:4` |

## Review Focus

Entradas/condiciones que el spec no nombra y que más probablemente muerden. Cada una tiene su prueba en la tarea indicada.

1. **Servidor lanzado desde un directorio sin `data/`** → debe fallar con mensaje claro y código ≠ 0, no crashear (Task 1).
2. **El avatar provisional es atacado hasta "morir"** → el servidor no debe caerse ni terminar (Task 3).
3. **Un paso tarda más de 1 s o el reloj salta atrás** → sin ráfaga de pasos ni bloqueo (Task 2).
4. **Ctrl+C a mitad de un paso** → guarda una sola vez, de forma consistente, y sale con 0; al reiniciar el mundo carga (Task 4).
5. **Dos servidores sobre el mismo mundo** → el segundo se niega a arrancar en vez de corromper el save (Task 4).
6. **`--world` inexistente** → no crea nada salvo con `--create-world`; lista los mundos disponibles (Task 4).

---

## Estructura de archivos

| Archivo | Responsabilidad |
|---|---|
| `src/server_headless.h/.cpp` (nuevo) | Arranque sin ventana, carga/creación de mundo, guardado, apagado, listado de mundos |
| `src/realtime_clock.h` (nuevo, solo cabecera, sin dependencias del motor) | Decide cuándo toca el siguiente turno |
| `src/server_world_step.h/.cpp` (nuevo) | Un turno de mundo sin input ni UI |
| `src/server_main.cpp` (modificar) | Argumentos, bucle principal, señales, bloqueo de mundo |
| `src/CMakeLists.txt:293-316` (modificar) | El servidor linkea el motor |
| `src/game.h:194` (modificar, 1 línea) | `friend bool server_world::step();` |
| `tests/realtime_clock_test.cpp` (nuevo) | Pruebas Catch2 del reloj |

Verificación de los pasos con motor: autotests del propio binario (`--headless-selftest`, `--world-selftest`), porque `cata_test` no es un buen lugar para un proceso que debe correr sin ventana.

---

### Task 1: Servidor headless sobre el motor completo (GATE — Riesgo 1)

**Files:**
- Create: `src/server_headless.h`, `src/server_headless.cpp`
- Modify: `src/CMakeLists.txt:293-316`, `src/server_main.cpp`

**Interfaces:**
- Consumes: nada.
- Produces (namespace `server_headless`):
  - `bool boot( const std::string &world_name, const std::string &user_dir, bool create_if_missing, std::string &err )` — `user_dir` termina en `/`. Deja el motor listo con un **avatar provisional** en el mapa. En fallo devuelve `false` y llena `err`; nunca lanza ni llama a `exit`.
  - `bool save_world( std::string &err )`
  - `void shutdown()` — seguro aunque `boot` no se llamó.
  - `std::vector<std::string> list_worlds( const std::string &user_dir )`
  - `int run_selftest( const std::string &user_dir )`
- Flags nuevos en `server_main`: `--user-dir DIR` (default `./server_user_dir/`), `--headless-selftest`.

- [ ] **Step 1: Cambiar el bloque `cataclysm-server` en `src/CMakeLists.txt`.** Debe: elegir `cataclysm-common` (o `cataclysm-tiles-common` si es el único target), fallar con `FATAL_ERROR` si `NET=ON` sin motor, compilar solo `${SERVER_MAIN_CPP}` + `${MESSAGES_CPP}` (quitar `${NET_SERVER_SOURCES}`), mantener `NET_ENABLED`, `get_version` como dependencia, `enet`, hilos y `ws2_32 winmm` en WIN32. `server_headless.cpp` entra solo por el glob de `CATACLYSM_DDA_SOURCES`.

- [ ] **Step 2: Implementar `boot` en `src/server_headless.cpp`.** Seguir `init_global_game_state` (`tests/test_main.cpp:93-172`) en el mismo orden, con estas diferencias deliberadas:
  - `test_mode = true` antes de cualquier otra cosa.
  - Antes de arrancar, comprobar que existe `data/` relativo al cwd; si no, `err = "no se encuentra el directorio data/ (ejecutar desde la raíz del repo)"` y `false` (Review Focus 1).
  - Crear `user_dir`, `config_dir`, `savedir` y `templatedir` con `assure_dir_exist`; fallo → `err`, no `cata_fatal`.
  - Mundo: si `world_generator->has_world( world_name )` usar `get_world`; si no y `create_if_missing`, `make_new_world( world_name, {mod_id("dda")} )`; si no y no `create_if_missing`, `err` con el nombre y la lista de mundos existentes.
  - Si el mundo existía, cargar su estado guardado (calendario y overmaps) en vez de iniciar uno nuevo; si es nuevo, `create_custom_overmap` como el test.
  - Avatar provisional: `create( character_type::NOW )`, `setID( g->assign_npc_id(), false )`, nombre `"__server_placeholder__"`, `move_to` en el origen del mapa. Es temporal: el Paso 2 lo sustituye por el registro de personajes.
  - Todo dentro de `try/catch( const std::exception & )` → `err`.

- [ ] **Step 3: Implementar `save_world`, `shutdown`, `list_worlds`.** `save_world` guarda mapa, overmaps y `MAPBUFFER` (como el plan viejo, `here.save(); overmap_buffer.save(); MAPBUFFER.save();`) más lo que guarde el motor para el calendario y el avatar provisional; `list_worlds` inicializa `world_generator` y devuelve los nombres de mundo.

- [ ] **Step 4: Implementar `run_selftest`.** Cinco pasos que imprimen `[selftest] step N/5 OK ...` o `[selftest] FAIL step N: <razón>` y devuelven distinto de 0:
  1. `boot( "ServerSelfTest", user_dir, true, err )` y que existan más de 1 tipo de terreno.
  2. Cargar el mapa en `tripoint_abs_sm( 180, 180, 0 )` y que al menos un tile muestreado ≠ `t_null`.
  3. Que el submap exista en `MAPBUFFER`.
  4. Avanzar `calendar::turn += 1_hours` y comprobar que la diferencia es 3600.
  5. `save_world` sin error; luego `shutdown` y `RESULT: PASS`.

- [ ] **Step 5: Añadir `--headless-selftest` y `--user-dir` a `src/server_main.cpp`** (con `print_usage` actualizado). `--headless-selftest` llama a `server_headless::run_selftest( user_dir )` y devuelve su código antes de abrir el puerto de red.

- [ ] **Step 6: Compilar la línea base de warnings.**
```bash
cmake --build build-client --target cataclysm cataclysm-server 2>&1 | tee build-client-baseline.log
grep -c "warning:" build-client-baseline.log
```
Anotar el número. Ninguna tarea posterior puede superarlo.

- [ ] **Step 7: Ejecutar el gate, desde la raíz del repo.**
```bash
./build-client/src/cataclysm-server.exe --headless-selftest; echo "exit=$?"
```
**PASA** si y solo si salen, en orden, `step 1/5 OK terrain_types=<N>` con N>1, `step 2/5 OK sampled_non_null_tiles=<M>` con M>0, `step 3/5 OK`, `step 4/5 OK` con diferencia 3600, `step 5/5 OK`, `RESULT: PASS`, `exit=0`, y la terminal no se limpia ni dibuja pantalla curses.
**NO PASA** si hay `FAIL`, crash, cuelgue esperando input o pantalla curses → **DETENER el plan** y reportar al usuario el paso y el mensaje exactos (spec, Riesgo 1).

- [ ] **Step 8: Prueba del Review Focus 1.**
```bash
cd /tmp && "<repo>/build-client/src/cataclysm-server.exe" --headless-selftest; echo "exit=$?"
```
Esperado: mensaje `no se encuentra el directorio data/`, `exit` distinto de 0, sin crash.

- [ ] **Step 9: Commit**
```bash
git add src/server_headless.h src/server_headless.cpp src/server_main.cpp src/CMakeLists.txt
git commit -m "server: link full engine and add --headless-selftest gate

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 2: Reloj real (lógica pura, TDD)

**Files:**
- Create: `src/realtime_clock.h`, `tests/realtime_clock_test.cpp`

**Interfaces:**
- Consumes: nada (no depende del motor).
- Produces: clase `realtime_clock` en `src/realtime_clock.h`:
  - `using time_point = std::chrono::steady_clock::time_point;`
  - `explicit realtime_clock( std::chrono::milliseconds period = std::chrono::milliseconds( 1000 ) )`
  - `void start( time_point now )` — el primer paso vence en `now + period`.
  - `bool due( time_point now )` — devuelve `true` como mucho **una vez por llamada** y reprograma: si el retraso es menor que `period`, mantiene la cadencia (`next += period`); si es `>= period`, `next = now + period` (sin ráfaga de recuperación).
  - `std::chrono::milliseconds until_next( time_point now ) const` — nunca negativo ni mayor que `period`.

- [ ] **Step 1: Escribir las pruebas** en `tests/realtime_clock_test.cpp`, `TEST_CASE( "realtime_clock", "[server_clock]" )`, con `SECTION`s y un `time_point` base manual:
  - `no_due_before_period`: tras `start( t0 )`, `due( t0 + 999ms )` es `false`.
  - `due_exactly_once_at_period`: `due( t0 + 1000ms )` es `true` y una segunda `due( t0 + 1000ms )` es `false`.
  - `keeps_cadence_when_slightly_late`: con `due( t0 + 1300ms )` → `true`, luego `due( t0 + 1999ms )` → `false` y `due( t0 + 2000ms )` → `true`.
  - `no_burst_after_long_stall` (Review Focus 3): con `due( t0 + 5000ms )` → `true`, luego `due( t0 + 5001ms )` → `false`, `due( t0 + 5999ms )` → `false`, `due( t0 + 6000ms )` → `true`.
  - `backward_clock_is_safe` (Review Focus 3): tras `start( t0 + 10s )`, `due( t0 )` es `false` y `until_next( t0 )` es `<= 1000ms` y `>= 0ms`.
  - `until_next_never_negative`: `until_next( t0 + 5000ms )` antes de cualquier `due` es `0ms`.

- [ ] **Step 2: Configurar y compilar el directorio de tests y ver que falla.**
```bash
cmake -S . -B build-tests -G Ninja -DCMAKE_BUILD_TYPE=Release -DNET=ON -DCURSES=ON -DTILES=OFF -DTESTS=ON
cmake --build build-tests --target cata_test 2>&1 | tail -20
```
Esperado: error de compilación por `realtime_clock` no definido. (La primera compilación del motor es larga.)

- [ ] **Step 3: Implementar `realtime_clock` en `src/realtime_clock.h`** (solo cabecera, `#pragma once` + guard `CATA_SRC_REALTIME_CLOCK_H`, solo `<chrono>`). Aplicar la regla de reprogramación descrita en Interfaces.

- [ ] **Step 4: Ejecutar y ver que pasa.**
```bash
cmake --build build-tests --target cata_test && ./build-tests/tests/cata_test "[server_clock]"
```
Esperado: `All tests passed`.

- [ ] **Step 5: Commit**
```bash
git add src/realtime_clock.h tests/realtime_clock_test.cpp
git commit -m "server: add realtime_clock (1 turn/s, no catch-up bursts)

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 3: Turno de mundo sin input ni UI

**Files:**
- Create: `src/server_world_step.h`, `src/server_world_step.cpp`
- Modify: `src/game.h:194` (añadir una línea), `src/server_headless.cpp` (autotest), `src/server_main.cpp` (flag)

**Interfaces:**
- Consumes: de Task 1, `server_headless::boot`, `shutdown`.
- Produces: `namespace server_world { bool step(); }` — avanza exactamente 1 turno de mundo; devuelve `false` si el motor pide terminar (`g->is_game_over()`), `true` en caso contrario. No bloquea, no dibuja, no abre popups. Y `int server_headless::run_world_selftest( const std::string &user_dir )`, expuesto con `--world-selftest`.

- [ ] **Step 1: Declarar la `friend`.** En `src/game.h`, justo después de `friend bool do_turn();`, añadir `friend bool server_world::step();` con la declaración adelantada `namespace server_world { bool step(); }` arriba. Es el único cambio a un archivo del motor.

- [ ] **Step 2: Escribir primero el autotest `run_world_selftest`** (falla porque `step` no existe). Pasos que imprimen `[world-selftest] step N/5 OK` o `FAIL`:
  1. `boot( "ServerWorldTest", user_dir, true, err )`.
  2. Colocar un zombi (`mon_zombie`) a 8 tiles del avatar provisional con `g->place_critter_at`, y guardar su posición.
  3. Ejecutar 60 llamadas a `server_world::step()`; el calendario debe avanzar exactamente 60 turnos.
  4. La posición del zombi debe haber cambiado (los monstruos se mueven sin que nadie actúe).
  5. **Review Focus 2:** ejecutar otros 120 pasos con el zombi adyacente al avatar; el proceso debe seguir vivo y `step()` seguir devolviendo `true`. El autotest cura el avatar provisional al máximo antes de cada paso (temporal; lo reemplaza el Paso 2).

- [ ] **Step 3: Implementar `server_world::step()`** en `src/server_world_step.cpp`. Ejecuta, en el **mismo orden** que `src/do_turn.cpp:468-860`, solo lo que no depende de input ni de UI: `gamemode->per_turn()`, `calendar::turn += 1_turns`, recarga de NPCs si `npcs_dirty`, `timed_events.process()`, `mission::process_all()`, `process_mongroups` diario, `move_hordes`, `update_body`, clima y caché de luz, `perhaps_add_random_npc`, actividades del avatar, procesado de sonidos, `scent`, `build_floor_caches`, `process_falling`, `vehmove`, `process_fields`, `process_items`, explosiones, `build_map_cache`, `monmove()`, `overmap_npc_move` cada `time_between_npc_OM_moves`, emisiones cada 10 s, `u.process_turn()`, efectos de clima, `update_bodytemp`/humedad/moral. **Omitir** todo lo de música/sfx, `ui_manager::redraw`, `wait_popup`, `handle_action`, `handle_key_blocking_activity`, `CoopSession::tick`, autosave de `g->autosave()` (el servidor guarda con `save_world`) y `take_screenshot`. Nota para el implementador: copiar el orden, no refactorizar `do_turn`.

- [ ] **Step 4: Añadir `--world-selftest` a `server_main`** y ejecutarlo.
```bash
cmake --build build-client --target cataclysm-server 2>&1 | tee /tmp/b.log; grep -c "warning:" /tmp/b.log
./build-client/src/cataclysm-server.exe --world-selftest; echo "exit=$?"
```
Esperado: los 5 pasos `OK`, `RESULT: PASS`, `exit=0`, y el número de warnings ≤ la línea base de Task 1.

- [ ] **Step 5: Comprobar que single-player no cambió.**
```bash
git diff --stat HEAD~1 -- src/do_turn.cpp src/game.h
```
Esperado: `src/do_turn.cpp` ausente del diff; `src/game.h` con 2 líneas añadidas (la declaración adelantada y la `friend`).

- [ ] **Step 6: Commit**
```bash
git add src/server_world_step.h src/server_world_step.cpp src/game.h src/server_headless.cpp src/server_main.cpp
git commit -m "server: add headless server_world::step (one world turn, no input/UI)

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 4: Bucle principal en tiempo real, guardado y mundo único

**Files:**
- Modify: `src/server_main.cpp`, `src/server_headless.h/.cpp` (bloqueo del mundo)

**Interfaces:**
- Consumes: `server_headless::boot/save_world/shutdown/list_worlds` (Task 1), `realtime_clock` (Task 2), `server_world::step()` (Task 3), `NetServer` existente (`start`, `poll`, `stop`).
- Produces: flags `--world NOMBRE` (obligatorio salvo `--list-worlds`), `--create-world`, `--list-worlds`, `--autosave-minutes N` (default 10). Y `bool server_headless::lock_world( const std::string &user_dir, const std::string &world_name, std::string &err )` / `void unlock_world()`.

- [ ] **Step 1: Bloqueo de mundo** (Review Focus 5). `lock_world` crea `<user_dir>/save/<mundo>/server.lock` con creación exclusiva; si ya existe devuelve `false` con `err = "el mundo ya está en uso por otro servidor (o quedó un server.lock de un cierre sucio: bórralo si estás seguro)"`. `unlock_world` lo borra. Se llama tras `boot` y antes del bucle; se libera en el apagado limpio.

- [ ] **Step 2: Reescribir el bucle de `server_main`.** Orden: parsear flags → `--list-worlds` imprime nombres y sale con 0 → `boot` → `lock_world` → `NetServer::start` → bucle. En cada iteración: `server.poll( 0 )`; si `clock.due( now )` entonces `server_world::step()` (y si devuelve `false`, apagar) y, si pasó `--autosave-minutes` de reloj real, `save_world`; luego dormir `min( clock.until_next( now ), 10ms )`. Cada 10 s de reloj real imprimir un latido `[server] turn=<N> clients=<K> avg_step_ms=<X> max_step_ms=<Y>`. El manejador de señal solo pone `g_running = false`; la salida ocurre **entre pasos** (Review Focus 4): tras el bucle, `save_world` una sola vez, `server.stop()`, `unlock_world()`, `shutdown()` y `return 0`. Si `save_world` falla, imprimir el error y devolver 1.

- [ ] **Step 3: Probar Review Focus 6 (mundo inexistente).**
```bash
./build-client/src/cataclysm-server.exe --user-dir ./tmp_srv/ --world NoExiste; echo "exit=$?"
ls ./tmp_srv/save
```
Esperado: mensaje con el nombre y los mundos disponibles, `exit` ≠ 0, y `./tmp_srv/save/NoExiste` **no** existe.

- [ ] **Step 4: Probar el reloj sin clientes.**
```bash
./build-client/src/cataclysm-server.exe --user-dir ./tmp_srv/ --world Prueba --create-world > /tmp/srv.log &
sleep 35; kill -INT %1; wait %1; echo "exit=$?"
grep "\[server\] turn=" /tmp/srv.log
```
Esperado: `exit=0`; hay al menos 3 latidos; entre latidos consecutivos `turn` sube 10 ± 1; `clients=0`; `avg_step_ms` bien por debajo de 1000.

- [ ] **Step 5: Probar persistencia y bloqueo.**
```bash
./build-client/src/cataclysm-server.exe --user-dir ./tmp_srv/ --world Prueba > /tmp/srv2.log &
sleep 12; head -3 /tmp/srv2.log; grep "\[server\] turn=" /tmp/srv2.log | head -1
# segundo servidor sobre el mismo mundo, mientras el primero corre:
./build-client/src/cataclysm-server.exe --user-dir ./tmp_srv/ --world Prueba --port 7778; echo "exit=$?"
kill -INT %1; wait %1; ls ./tmp_srv/save/Prueba/server.lock
```
Esperado: el primer latido de `/tmp/srv2.log` muestra un `turn` **mayor** que el último del Step 4 (el calendario no se reinició); el segundo servidor sale con `exit` ≠ 0 y el mensaje de "ya está en uso"; tras el Ctrl+C no queda `server.lock`.

- [ ] **Step 6: Probar que el relay actual sigue funcionando.** Arrancar el servidor y conectar con dos instancias de `build-client/src/cataclysm.exe --connect 127.0.0.1` según `Guia.txt`; el handshake debe completar y cada cliente seguir viendo el `@` del otro. (Verificación manual; anotar el resultado.)

- [ ] **Step 7: Commit**
```bash
git add src/server_main.cpp src/server_headless.h src/server_headless.cpp
git commit -m "server: real-time 1 turn/s loop, autosave, world lock and --list-worlds

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 5: Verificación de cierre del Paso 1

**Files:**
- Modify: `Guia.txt` (sección del servidor nuevo)

**Interfaces:** Consumes todo lo anterior. Produce el criterio de aprobación del Paso 1 para el usuario.

- [ ] **Step 1: Compilar los tres targets y comparar warnings con la línea base.**
```bash
cmake --build build-client --target cataclysm cataclysm-server 2>&1 | grep -c "warning:"
cmake -S . -B build-tiles -G Ninja -DCMAKE_BUILD_TYPE=Release -DNET=ON -DCURSES=OFF -DTILES=ON -DSOUND=OFF -DTESTS=OFF
cmake --build build-tiles --target cataclysm-tiles 2>&1 | grep -c "warning:"
```
Esperado: ambos números ≤ la línea base de Task 1; los tres targets compilan sin errores. (Si `build-tiles` no existe aún, el número de warnings de `cataclysm-tiles` se anota como nueva línea base, indicándolo.)

- [ ] **Step 2: Correr todas las comprobaciones** de Tasks 1, 3 y 4 de una vez y el test `[server_clock]`; todas deben pasar.

- [ ] **Step 3: Prueba de carga básica (Riesgo 3).** Con el servidor corriendo y la partida de la Task 4, dejarlo 10 minutos y revisar el último latido. Esperado: `max_step_ms` < 1000 y `avg_step_ms` < 200. Anotar los valores reales en el mensaje del commit.

- [ ] **Step 4: Single-player.** Arrancar `build-client/src/cataclysm.exe` sin `--connect`, crear/cargar un personaje, caminar unos pasos y salir guardando. Esperado: sin diferencias respecto a antes (`git diff HEAD~5 -- src/do_turn.cpp` vacío).

- [ ] **Step 5: Documentar en `Guia.txt`:** arranque `cataclysm-server --world NOMBRE [--create-world] [--user-dir DIR] [--autosave-minutes N]`, `--list-worlds`, el reloj de 1 turno/s, el `server.lock`, y la nota de que este paso aún no tiene cuentas ni personajes por cliente.

- [ ] **Step 6: Commit**
```bash
git add Guia.txt
git commit -m "docs: document headless real-time server (step 1 of co-op server)

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

## Self-review

- **Cobertura del spec (Paso 1):** motor headless con gate (Task 1), reloj real de 1 turno/s y NPC/monstruos activos con 0 clientes (Tasks 2-4), carga de mundo y guardado por servidor único (Tasks 1, 4), no-acumulación de turnos (Task 2), `--worlds`/carpeta de mundos resuelto como un mundo por proceso + `--list-worlds` (Task 4), 3 targets sin warnings nuevos y single-player intacto (Task 5). Cuentas, muerte, protocolo y cliente delgado quedan para los Pasos 2-4.
- **Decisiones mías, a revisar:** un mundo por proceso (`g` y `active_world` son globales); avatar provisional invulnerable hasta el Paso 2; `server.lock` con borrado manual si hubo cierre sucio; autosave cada 10 min de reloj real; `--create-world` explícito.
- **Consistencia de tipos:** `boot` lleva `create_if_missing` desde Task 1 y así lo usan Tasks 3-4; `server_world::step()` lo declara Task 3 y lo consume Task 4; `realtime_clock::due/until_next` coinciden entre Task 2 y Task 4.
- **Riesgo conocido, fuera de este plan:** el motor solo simula en teselas el área alrededor del avatar (reality bubble). Con el avatar provisional, el servidor simula **un** área; los NPC lejos de ahí se mueven solo en el overmap (`overmap_npc_move`). Con varios jugadores lejos entre sí, el motor único (`get_map()`) no puede tener varias áreas cargadas a la vez sin un mecanismo adicional. El Paso 2 debe resolverlo antes de prometer "los NPC se mueven aunque nadie pase por ahí" en todo el mundo.
