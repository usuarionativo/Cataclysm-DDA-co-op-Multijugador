# Entrega 1 — Prueba de viabilidad de varias zonas (GATE)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Demostrar, en el servidor sin ventana, que varias instancias de `game` (zonas) pueden coexistir en un proceso con su propio avatar, mapa y monstruos, compartiendo `MAPBUFFER`, `overmap_buffer` y el calendario, y producir un informe con las medidas y los riesgos reales que condicionan las entregas 2 y 3.

**Architecture:** Un módulo `server_zone` mantiene un registro de zonas (cada una es una instancia de `game`). La global `g` (`std::unique_ptr<game>`) se intercambia con la instancia de la zona que se procesa mediante un RAII (`zone_scope`, espejo de `swap_map` en `src/current_map.h`). `server_world::step()` se divide en avanzar el reloj **una vez** y procesar **cada zona**. La prueba es un autotest del propio binario `cataclysm-server` con fase de recarga en proceso hijo, igual que el gate del Paso 1.

**Tech Stack:** C++17, CMake + Ninja (MSYS2 UCRT64), motor completo (`cataclysm-common`), autotests del servidor (sin Catch2: el motor no corre bien dentro de `cata_test` sin ventana).

**Spec:** `docs/superpowers/specs/2026-11-14-shared-world-zones-accounts-design.md` (entrega 1) y, de fondo, `2026-11-14-persistent-coop-server-design.md`.

## Global Constraints

- Compilar sin errores ni warnings nuevos (`-Werror` activo; línea base 0) en `cataclysm` y `cataclysm-server`.
- **No editar ninguna cabecera del motor** (en especial `src/game.h`): recompilaría ~500 objetos. Solo se tocan `src/server_zone.{h,cpp}` (nuevos), `src/server_world_step.{h,cpp}`, `src/server_headless.{h,cpp}`, `src/server_main.cpp` y, si hace falta, `src/CMakeLists.txt` (solo para añadir el archivo nuevo si el glob no lo recoge).
- `src/do_turn.cpp` no se modifica. El juego de un solo jugador no cambia.
- El servidor y los autotests existentes del Paso 1 (`--headless-selftest`, `--world-selftest`) deben seguir pasando tras la refactorización de `step()`.
- Un mundo por proceso; un solo calendario global avanzado **una vez por turno**, no una vez por zona.
- Mantener `test_mode = true` y la salida por `shutdown()` + `fflush` + `std::_Exit( rc )` del Paso 1 (Ruling 9).
- **El gate es bloqueante:** si alguna de las comprobaciones B1-B4 falla, se detiene el plan, no se escribe ningún plan de las entregas 2 y 3, y se reporta al usuario el fallo exacto, lo intentado y la recomendación (volver a una zona por grupo con jugadores atados, u otra). **No se rebaja el objetivo por cuenta propia.**
- Entorno: `export PATH=/c/msys64/ucrt64/bin:$PATH MSYSTEM=UCRT64 MSYSTEM_PREFIX=C:/msys64/ucrt64` en cada comando. Compilar **siempre con `-j1`** (como mucho `-j2`): la máquina tiene 8,9 GB de RAM y 4 núcleos, y el sistema ya mató builds por memoria. El arranque del motor tarda ~2-3,5 min y cada autotest con recarga ~7 min: ejecútalos lo mínimo y espera la línea de resultado con un bucle acotado, nunca con `sleep` fijos.
- Configuración de ejecución: el worktree `.claude/worktrees/coop-step1-server` ya tiene `build-client` compilado y al día con `master`; se trabaja ahí sobre una rama nueva `zones-delivery-1` creada desde `master`. Una rama o worktree nuevo exigiría recompilar todo el motor.

## Hechos verificados en el árbol (no re-derivar)

| Hecho | Dónde |
|---|---|
| Todas las rutas globales pasan por `g->`: `get_map()` → `g->current_map.get_map()`, `get_avatar()` → `g->u`, `get_creature_tracker()` → `*g->critter_tracker`, `get_weather()` → `g->weather` | `src/game.cpp:11482-11520` |
| Por instancia de `game`: mapa, avatar, `critter_tracker`, olor, clima, eventos temporizados, gestor de facciones, `event_bus`, estadísticas, logros. Globales compartidos: `MAPBUFFER`, `overmap_buffer`, `calendar::turn` | `src/game.h:1146-1285`, `src/mapbuffer.h:95`, `src/overmapbuffer.h:747`, `src/calendar.h:142` |
| `game::events()` es un método de instancia: las suscripciones del constructor van al `event_bus` de la propia instancia | `src/game.h:1170`, `src/game.cpp:2934` |
| **TRAMPA 1:** el constructor `game::game()` hace `world_generator = std::make_unique<worldfactory>();` → construir una segunda zona **reemplaza la global `world_generator`** y pierde el mundo activo | `src/game.cpp:450-481` (última sentencia) |
| **TRAMPA 2:** `next_npc_id`, `next_mission_id`, `next_item_uid` son contadores **por instancia** (inicializados a 1): dos zonas asignarían los mismos IDs a NPC y avatares | `src/game.cpp:450-470`, `g->assign_npc_id()` |
| `unserialize_master` es público y lee solo las claves presentes (así se fijó la semilla en el Paso 1) | `src/server_headless.cpp:171-186` |
| El arranque de un mundo nuevo (`start_fresh_state`) y la colocación del avatar en una casilla transitable ya existen y funcionan | `src/server_headless.cpp:132-218` |
| `server_world::step()` avanza el calendario y procesa a la vez; está documentado como espejo de `do_turn` 468-797 con notas SYNC al commit 81309a5 | `src/server_world_step.cpp` |
| Un avatar que muere dentro de un paso no debe llamar a `game::is_game_over()` (abre pantallas) | revisión final del Paso 1 (I4) |
| La burbuja de realidad es de 11×11 submapas de 12 tiles (~132 tiles) | `src/map_scale_constants.h:11` |

## Review Focus

Condiciones que el spec implica y que ninguna tarea nombra explícitamente; cada línea tiene su prueba en la tarea indicada.

1. **El constructor de la zona pierde `world_generator`** (TRAMPA 1): tras crear una zona, el mundo activo y las rutas de guardado deben seguir siendo los mismos (Task 1).
2. **Una excepción dentro de una zona deja `g` apuntando a la zona equivocada:** `zone_scope` debe restaurar `g` también al lanzar (Task 1).
3. **IDs de NPC/avatar repetidos entre zonas** (TRAMPA 2): deben ser únicos en todo el proceso (Task 3).
4. **El calendario se avanza una vez por zona** en lugar de una vez por turno (Task 2).
5. **Destruir una zona pierde o duplica sus criaturas:** descargar y recrear una zona debe devolver cada criatura exactamente una vez (Task 1).

---

### Task 1: Módulo `server_zone`: crear, intercambiar y destruir zonas

**Files:**
- Create: `src/server_zone.h`, `src/server_zone.cpp`
- Modify: `src/server_headless.h`, `src/server_headless.cpp` (autotest `--zones-selftest`), `src/server_main.cpp` (flag y usage)

**Interfaces:**
- Consumes: de `server_headless`: `boot`, `shutdown`, `save_world`, el arranque de mundo nuevo (`start_fresh_state` y `pick_start_tile`, hoy en un namespace anónimo: exponer lo mínimo necesario en un namespace interno del módulo o moverlo a una función compartida, sin cambiar su comportamiento).
- Produces (namespace `server_zone`):
  - `using zone_id = int;`
  - `bool init( std::string &err )` — registra la instancia `g` actual (zona ancla) como zona 0. Idempotente solo si no hay otras zonas.
  - `zone_id create( const std::string &avatar_name, const tripoint_abs_ms &avatar_pos, std::string &err )` — construye una instancia nueva de `game` **preservando `world_generator`** (mover la global antes de construir y restaurarla después), la deja lista (avatar con `character_type::NOW` y nombre dado, ID único, mapa cargado centrado en `avatar_pos`, criaturas generadas) y devuelve su id, o `-1` y rellena `err`. No cambia `g` al terminar.
  - `bool destroy( zone_id id, std::string &err )` — guarda en `MAPBUFFER` las criaturas de la zona y libera su `game`. La zona 0 no se puede destruir.
  - `class zone_scope { explicit zone_scope( zone_id id ); ~zone_scope(); }` — mientras vive, `g` es la instancia de esa zona; el destructor restaura la anterior, **incluso si se sale por excepción**. No copiable.
  - `int count()` y `game *get( zone_id id )`.
- Autotest: `int server_headless::run_zones_selftest( const std::string &user_dir, const std::string &self_exe )`, con la fase de recarga en proceso hijo (se completa en Task 4).

- [ ] **Step 1: Escribir primero las comprobaciones del autotest (fallan: el módulo no existe).** `run_zones_selftest` con pasos que imprimen `[zones-selftest] step N/M OK …` o `[zones-selftest] FAIL step N: <razón>` (exit ≠ 0), siguiendo el patrón de `run_world_selftest`:
  1. `boot( "ZonesSelfTest", user_dir, true, err )` y `server_zone::init( err )`; `server_zone::count() == 1`.
  2. Guardar `game *g0 = g.get()` y `worldfactory *wg = world_generator.get()` y `WORLD *aw = world_generator->active_world`. Crear la zona B con `server_zone::create( "zoneB", pos, err )` donde `pos` está **al menos 400 tiles** (en x) de la posición del avatar de la zona 0. Comprobar: `count() == 2`, `g.get() == g0`, `world_generator->active_world == aw` y no nulo (si `world_generator.get()` cambió, debe seguir apuntando al mismo mundo activo; Review Focus 1).
  3. Dentro de `{ zone_scope s( id ); }`: `get_avatar().name == "zoneB"`, y `get_map().get_abs_sub()` es distinto del de la zona 0; al salir, `g.get() == g0` y el avatar vuelve a ser el de la zona ancla. Repetir con una excepción lanzada dentro del ámbito y capturada fuera: `g.get() == g0` después (Review Focus 2).
  4. Ida y vuelta de descarga (Review Focus 5): dentro de la zona B colocar un `mon_zombie` en una posición absoluta conocida libre; `destroy( id )`; recrear la zona B con la misma posición de avatar; dentro de su ámbito contar los monstruos con posición absoluta igual a la del zombi: **exactamente 1**.

- [ ] **Step 2: Compilar y ver que falla.**
```bash
cmake --build build-client --target cataclysm-server -j1 2>&1 | tail -20
```
Esperado: error de compilación por `server_zone` inexistente.

- [ ] **Step 3: Implementar el módulo** en `src/server_zone.cpp` con las firmas de arriba. Enfoque de `create`: `auto keep = std::move( world_generator ); auto zone = std::make_unique<game>(); world_generator = std::move( keep );` y después, con `zone_scope`, repetir la parte por-zona del arranque de un mundo nuevo (avatar, centrado, `load_npcs`, `spawn_monsters`, clima) **sin** recargar datos estáticos del motor (`load_static_data`, `load_core_data` y `load_world_modfiles` ya se hicieron una vez y son globales). Asignar a la zona nueva contadores de ID que no choquen con los de la zona 0 (ver Task 3). `zone_scope` intercambia con `std::swap` el `unique_ptr` global `g` con la ranura del registro; su destructor deshace el intercambio. `destroy` descarga las criaturas con el mismo camino que usa el motor al abandonar una burbuja (`map::save`, `g->unload_npcs()` o equivalente) y solo después libera el `game`. Documentar en un comentario las partes de `game` que se asumen por zona y las que se comparten.

- [ ] **Step 4: Añadir `--zones-selftest`** a `src/server_main.cpp` (con `usage`), que llama a `run_zones_selftest( user_dir, argv[0] )` antes de abrir red, igual que los otros autotests.

- [ ] **Step 5: Compilar y ejecutar.**
```bash
cmake --build build-client --target cataclysm cataclysm-server -j1 2>&1 | tee /tmp/z1.log | tail -5
grep -c "warning:" /tmp/z1.log
./build-client/src/cataclysm-server.exe --zones-selftest --user-dir ./z1_dir/; echo "exit=$?"
```
Esperado: 0 warnings; `step 1/4 OK` a `step 4/4 OK` y `RESULT: PASS`, `exit=0`. Borrar `./z1_dir/` antes de repetir. **Si falla un paso, no es un error a "arreglar" con un parche: es información para el gate.** Anota el error exacto y qué intentaste.

- [ ] **Step 6: Demostrar que las comprobaciones pueden fallar.** Un sabotaje temporal y revertido: por ejemplo, quitar la restauración de `world_generator` en `create` → el paso 2 debe dar `FAIL`; revierte y pega ambas salidas.

- [ ] **Step 7: Commit**
```bash
git add src/server_zone.h src/server_zone.cpp src/server_headless.h src/server_headless.cpp src/server_main.cpp
git commit -m "server: add server_zone (multiple game instances, scope swap, create/destroy)

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 2: Reloj único y procesado por zona

**Files:**
- Modify: `src/server_world_step.h`, `src/server_world_step.cpp`, `src/server_zone.h`, `src/server_zone.cpp`, `src/server_headless.cpp` (autotest)

**Interfaces:**
- Consumes: `server_zone::zone_scope`, `count`, `get` (Task 1); el cuerpo actual de `server_world::step()`.
- Produces:
  - `void server_world::advance_world_clock()` — avanza el calendario global **un turno** y todo lo que en `step()` es global y debe ocurrir una sola vez por turno (según el análisis de la tarea; el resto se queda por zona).
  - `bool server_world::process_zone()` — procesa un turno de la zona actual (`g`) **sin avanzar el calendario**; devuelve `false` solo si el motor pide terminar.
  - `bool server_world::step()` — se conserva con el mismo contrato: `advance_world_clock()` + `process_zone()` sobre la zona actual (el bucle del Paso 1 y `--world-selftest` no cambian de comportamiento).
  - `bool server_zone::step_all()` — `advance_world_clock()` una vez y, para cada zona, `zone_scope` + `process_zone()`. Devuelve `false` si alguna zona pide terminar. Si una zona lanza una excepción, la propaga (el llamador captura, como hoy con `step()`).
- Mantener las notas SYNC y el orden del espejo de `do_turn`; documentar en un comentario qué se movió a `advance_world_clock()` y por qué.

- [ ] **Step 1: Añadir al autotest los pasos nuevos (fallan: `step_all` no existe).**
  5. Con las dos zonas del Task 1 vivas, 60 llamadas a `server_zone::step_all()`; `to_turn<int>( calendar::turn )` debe avanzar **exactamente 60** (no 120; Review Focus 4) y cada llamada devuelve `true`.
  6. `server_world::step()` sobre la zona 0 aislada sigue avanzando exactamente 1 turno por llamada (60 llamadas = +60).

- [ ] **Step 2: Compilar y ver que falla.** `cmake --build build-client --target cataclysm-server -j1 2>&1 | tail -20` → error por símbolos inexistentes.

- [ ] **Step 3: Implementar la separación.** Identificar en `step()` qué ocurre una vez por turno de mundo (calendario, hordas del mapa general, `process_mongroups`, `move_hordes`, `overmap_npc_move` de nivel de mapa general, temporizadores globales) y qué es por zona (avatar, monstruos, NPC activos, campos, vehículos, olor, clima). El criterio es el estado global vs el de `game`: lo que toca `overmap_buffer`/`calendar` va una vez, lo que toca `g->`/`get_map()`/`get_avatar()` va por zona. Cualquier duda sobre un efecto dudoso se anota en el informe del Task 5.

- [ ] **Step 4: Compilar y ejecutar.**
```bash
cmake --build build-client --target cataclysm cataclysm-server -j1 2>&1 | tee /tmp/z2.log | tail -5; grep -c "warning:" /tmp/z2.log
./build-client/src/cataclysm-server.exe --zones-selftest --user-dir ./z2_dir/; echo "exit=$?"
./build-client/src/cataclysm-server.exe --world-selftest --user-dir ./z2w_dir/; echo "exit=$?"
```
Esperado: 0 warnings; los pasos 1-6 `OK` y `RESULT: PASS`; `--world-selftest` sigue en `RESULT: PASS` (regresión del Paso 1). Borrar los directorios después.

- [ ] **Step 5: Demostrar que el paso 5 puede fallar.** Sabotaje temporal: hacer que `step_all` llame a `advance_world_clock()` dentro del bucle por zona → el paso 5 debe dar `FAIL … 120 != 60`. Revertir y pegar la salida.

- [ ] **Step 6: Commit**
```bash
git add src/server_world_step.h src/server_world_step.cpp src/server_zone.h src/server_zone.cpp src/server_headless.cpp
git commit -m "server: split step() into world clock and per-zone processing, add step_all

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 3: Independencia de las zonas, IDs y mundo compartido

**Files:**
- Modify: `src/server_zone.cpp`, `src/server_headless.cpp` (autotest)

**Interfaces:**
- Consumes: `server_zone::create/destroy/zone_scope/step_all` (Tasks 1-2).
- Produces: contadores de ID globales y únicos entre zonas (mecanismo a elegir y justificar: por ejemplo, tras crear cada zona, fijar sus `next_npc_id`, `next_mission_id` y `next_item_uid` con `unserialize_master` a partir de un contador compartido del servidor, o separar rangos por zona); y una política de clima documentada.

- [ ] **Step 1: Añadir al autotest (fallan o no existen).**
  7. **Independencia:** un `mon_zombie` a 6 tiles del avatar en cada zona (A y B); 60 `step_all()`; cada zombi cambió de posición y **ninguna zona contiene al zombi de la otra** (comparar por posición absoluta y por zona).
  8. **IDs únicos (Review Focus 3):** crear un NPC o avatar adicional en cada zona y comprobar que ningún `character_id` se repite entre las dos zonas y el avatar ancla; comprobar también `next_item_uid`.
  9. **Mundo compartido:** en la zona A, cambiar el terreno de una casilla conocida a `t_metal_floor` y hacer `get_map().save()` (o el camino de guardado de la burbuja que use el motor); en la zona B, cargar el mapa de modo que cubra esa casilla (acercar B solo para leer, o usar `MAPBUFFER` directamente) y comprobar que el terreno es `t_metal_floor`.
  10. **Clima (informe, no aserción):** imprimir el tipo de clima y la temperatura de cada zona tras los 60 turnos. Si divergen, probar la política "la zona 0 manda y las demás copian su `weather_manager` cada turno" y comprobar que no divergen; imprimir qué política funcionó.

- [ ] **Step 2: Compilar y ver fallos.** Los pasos 8 (IDs repetidos por TRAMPA 2) y, si aplica, el 10 deberían revelar el problema. Pega la salida del fallo.

- [ ] **Step 3: Implementar la solución de IDs** y la política de clima en `server_zone.cpp`, con comentarios que expliquen qué estado de `game` se ha tratado como compartido.

- [ ] **Step 4: Compilar y ejecutar.**
```bash
cmake --build build-client --target cataclysm-server -j1 2>&1 | tee /tmp/z3.log | tail -5; grep -c "warning:" /tmp/z3.log
./build-client/src/cataclysm-server.exe --zones-selftest --user-dir ./z3_dir/; echo "exit=$?"
```
Esperado: 0 warnings, pasos 1-9 `OK`, el 10 imprime las líneas del informe, `RESULT: PASS`.

- [ ] **Step 5: Demostrar que los pasos 7 y 8 pueden fallar** con sabotajes temporales y revertidos (por ejemplo, forzar `next_npc_id = 1` en la zona B → el paso 8 debe fallar; colocar el zombi de B también en A → el paso 7 debe fallar). Pegar las salidas.

- [ ] **Step 6: Commit**
```bash
git add src/server_zone.cpp src/server_headless.cpp
git commit -m "server: unique ids across zones, weather policy, independence and shared-world checks

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 4: Guardado y recarga de varias zonas

**Files:**
- Modify: `src/server_zone.h/.cpp`, `src/server_headless.h/.cpp`, `src/server_main.cpp`

**Interfaces:**
- Consumes: Tasks 1-3; el patrón fase 1 + proceso hijo del gate del Paso 1 (`run_selftest`, `run_selftest_phase2`).
- Produces:
  - `bool server_zone::save_all( std::string &err )` — guarda `MAPBUFFER`, el mapa general y, para cada zona, su mapa y sus criaturas, entre pasos y sin dejar un estado inconsistente.
  - `int server_headless::run_zones_selftest_phase2( const std::string &user_dir, const std::string &expect )` con el flag oculto `--zones-selftest-phase2 --expect-zones <datos>`.
  - Los avatares de prueba se serializan con `avatar::serialize` a un archivo JSON dentro de `user_dir` (formato libre; la persistencia real de cuentas es de la entrega 2).

- [ ] **Step 1: Añadir al autotest el guardado y la recarga (fallan).** En la fase 1, antes de guardar, colocar un marcador **por zona**: un cambio de terreno y un `mon_zombie` en posiciones absolutas conocidas; `server_zone::save_all`; escribir el JSON del avatar de cada zona; `shutdown()`; relanzar el binario con `--zones-selftest-phase2` pasando las posiciones y turnos esperados (`std::system`, como en el Paso 1). La fase 2 arranca el mundo (carga existente), recrea las dos zonas con los avatares guardados y comprueba, **leyendo del disco y no de memoria**: `calendar::turn` igual al guardado, ambos terrenos marcadores, ambos zombis y los dos avatares dentro de sus mapas. El resultado final del padre depende del código de salida del hijo.
  11. paso de recarga: `reload OK turn=… zones=2 markers=2`.

- [ ] **Step 2: Compilar y ver que falla** (símbolos nuevos inexistentes).

- [ ] **Step 3: Implementar `save_all` y la fase 2.** Respetar el orden y las guardas del Paso 1 (`finish()` sigue guardando una sola vez); `save_world` del servidor debe llamar a `save_all` cuando existan varias zonas (con una sola zona, el comportamiento es el de hoy).

- [ ] **Step 4: Compilar y ejecutar.**
```bash
cmake --build build-client --target cataclysm cataclysm-server -j1 2>&1 | tee /tmp/z4.log | tail -5; grep -c "warning:" /tmp/z4.log
./build-client/src/cataclysm-server.exe --zones-selftest --user-dir ./z4_dir/; echo "exit=$?"
```
Esperado: 0 warnings; `reload OK` con los dos marcadores, `RESULT: PASS`, `exit=0`.

- [ ] **Step 5: Demostrar que la recarga puede fallar:** borrar el submapa de la zona B entre fases (o el JSON del avatar) → `FAIL` con un mensaje que lo identifique y `exit=1`. Revertir y pegar la salida.

- [ ] **Step 6: Commit**
```bash
git add src/server_zone.h src/server_zone.cpp src/server_headless.h src/server_headless.cpp src/server_main.cpp
git commit -m "server: save/reload multiple zones with persistence markers (child-process reload)

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

### Task 5: Medidas, solape de zonas e informe del gate

**Files:**
- Modify: `src/server_headless.cpp` (modo de medición), `src/server_main.cpp` (flag)
- Create: `docs/superpowers/specs/2026-11-14-zones-gate-findings.md`

**Interfaces:**
- Consumes: todo lo anterior.
- Produces: `--zones-measure` en el servidor (solo mide e imprime, no hace aserciones) y el informe `zones-gate-findings.md`, que es **lo que condiciona los planes de las entregas 2 y 3**.

- [ ] **Step 1: Implementar `--zones-measure`.** Imprime líneas `[zones-measure] key=value` para: memoria del proceso con 1, 2, 3 y 4 zonas (`working set` y pico; en Windows con la API del sistema, sin dependencias nuevas pesadas); tiempo medio y máximo de `step_all()` con 1, 2, 3 y 4 zonas durante 60 turnos, **con y sin** monstruos (zona limpia frente a una con cientos de monstruos); tiempo de `create` y de `destroy` de una zona; y tiempo de `save_all`.

- [ ] **Step 2: Experimento de solape.** En el mismo modo: crear dos zonas con avatares a distancias de 140, 120, 90 y 60 tiles; para cada una, contar durante 30 turnos los monstruos y NPC que aparecen **en las dos zonas a la vez** (misma posición absoluta o mismo `monster`/`character_id`), detectar caídas o errores en `debug.log` y reportar si hay duplicados o inconsistencias de terreno. Es un **informe**, no una aserción: el objetivo es documentar qué pasa realmente en la franja de solape.

- [ ] **Step 3: Ejecutar** las mediciones y los experimentos una vez, con `-j1` para el build y con `--user-dir` nuevos.
```bash
./build-client/src/cataclysm-server.exe --zones-measure --user-dir ./z5_dir/ 2>&1 | tee /tmp/z5.log | grep "\[zones-measure\]"
```

- [ ] **Step 4: Escribir `docs/superpowers/specs/2026-11-14-zones-gate-findings.md`** (en español) con: resultado del gate (PASS o el fallo exacto de cada paso), la tabla de medidas (memoria y tiempo por número de zonas, con y sin monstruos), el resultado del experimento de solape, la política de clima e IDs elegida, qué partes de `game` resultaron ser por zona y cuáles compartidas (y cualquier estado global oculto encontrado), el límite recomendado de zonas simultáneas según la memoria medida, **y una recomendación explícita** para las entregas 2 y 3 (qué mecanismo usar para la franja de solape y qué ajustes de diseño exige lo medido). Si algún resultado contradice el diseño, decirlo sin suavizarlo.

- [ ] **Step 5: Regresión final y limpieza.**
```bash
cmake --build build-client --target cataclysm cataclysm-server -j1 2>&1 | tee /tmp/z5b.log | tail -3; grep -c "warning:" /tmp/z5b.log
./build-client/src/cataclysm-server.exe --headless-selftest --user-dir ./z5h_dir/; echo "exit=$?"
./build-client/src/cataclysm-server.exe --world-selftest --user-dir ./z5w_dir/; echo "exit=$?"
git diff master -- src/do_turn.cpp src/game.h
git status --short
```
Esperado: 0 warnings; ambos autotests del Paso 1 en `RESULT: PASS`; `do_turn.cpp` y `game.h` sin diferencias respecto a `master`; sin archivos sueltos (borrar todos los `./z*_dir/`).

- [ ] **Step 6: Commit**
```bash
git add src/server_headless.cpp src/server_main.cpp docs/superpowers/specs/2026-11-14-zones-gate-findings.md
git commit -m "server: add --zones-measure and the delivery-1 gate findings report

Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>"
```

---

## Self-review

- **Cobertura del spec (entrega 1):** dos zonas con avatares y monstruos independientes sobre un mundo compartido (Tasks 1 y 3); calendario avanzado una vez (Task 2); guardado y recarga de las dos zonas con marcadores (Task 4); medidas de memoria y tiempo, solape documentado, clima y IDs (Tasks 3 y 5); gate bloqueante y "no se rebaja el objetivo sin consultar" (Global Constraints). Cuentas, zonas dinámicas, acciones y fusión/división quedan para las entregas 2 y 3, **cuyos planes se escriben después de leer el informe de este gate**.
- **Decisiones del plan, a revisar:** se ejecuta en el worktree existente para no recompilar el motor; el autotest vive en el propio binario del servidor (no en `cata_test`); los experimentos de solape y las mediciones son informes, no aserciones; la política de IDs y de clima se elige durante la ejecución con pruebas que pueden fallar.
- **Consistencia de nombres:** `zone_id`, `init`, `create`, `destroy`, `zone_scope`, `count`, `get` (Task 1) se usan igual en Tasks 2-5; `advance_world_clock`, `process_zone`, `step`, `step_all` (Task 2) en Tasks 3-5; `save_all` (Task 4) en Task 5; flags `--zones-selftest`, `--zones-selftest-phase2`, `--zones-measure`.
- **Proporción:** el plan describe firmas, aserciones y comandos; los cuerpos los decide el implementador porque dependen de comportamientos del motor que el propio gate debe descubrir.
