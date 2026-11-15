# Etapa 1 · Prueba previa (gate E1-G): indicador `headless` y dos avatares en un mismo `game`

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Demostrar, en el servidor sin ventana, que (a) el servidor puede dejar de depender de `test_mode` usando un indicador `headless` propio que no altera las reglas del juego, y (b) **dos avatares humanos caben en un mismo `game`**: ambos se procesan cada turno, los monstruos tratan al segundo como objetivo, y los dos se guardan y se recargan.

**Architecture:** Un indicador `headless_mode` (nuevo, en `cached_options`) desactiva solo ventanas, sonido y menús, y el servidor deja de activar `test_mode`. Para el segundo avatar se añade una indirección de accesores (`current_avatar` / `swap_avatar`, espejo de `swap_map` en `src/current_map.h`) más un registro `all_avatars()` en `game`. El código interno de `game` usa la referencia `u` directamente (≈ 800 usos en `game.cpp`, 71 en `do_turn.cpp`) y **siempre se refiere al avatar primario**; por eso el procesado por avatar del servidor se escribe con el avatar como parámetro explícito, y `monster::plan()` pasa a evaluar a todos los avatares. Las pruebas son autotests del propio binario `cataclysm-server`, con fase de recarga en proceso hijo.

**Tech Stack:** C++17, CMake + Ninja (MSYS2 UCRT64), motor completo (`cataclysm-common`), autotests del servidor (el motor no corre bien dentro de `cata_test` sin ventana).

**Spec:** `docs/superpowers/specs/2026-11-15-two-stage-engine-changes-design.md` (Etapa 1, "Paso previo" y trabajo 1), con el contexto de `2026-11-14-zones-gate-findings.md`.

## Global Constraints

- Compilar sin errores ni warnings nuevos (`-Werror` activo; línea base 0) en `cataclysm` y `cataclysm-server`.
- **Se pueden editar los archivos del motor de la lista nominal del spec** (`game.h`, `game.cpp`, `game_io.cpp`, `savegame*.cpp`, `do_turn.cpp`, `handle_action.cpp`, `monster.cpp`, `monmove.cpp`, `npc.cpp`, `npcmove.cpp`, `character*.cpp`, `avatar.*`, `cached_options.*` y los puntos de uso de `test_mode`, `map.cpp`, `map.h`, `level_cache.h`, `mapbuffer.cpp`, `overmap*.cpp`, `overmapbuffer.cpp`, `sounds.cpp`, `explosion.cpp`, `mission.cpp`, `weather.cpp`, `sdltiles.cpp`, `cata_tiles.cpp`, `main.cpp`, `CMakeLists.txt`). Cualquier otro archivo del motor se vuelve a consultar al usuario.
- **El juego de un solo jugador no cambia de comportamiento:** todo cambio del motor queda detrás de `headless_mode` o del registro de avatares con un solo avatar; `headless_mode` vale `false` por defecto; `test_mode` conserva su significado para `cata_test`.
- **Cada cambio de cabecera recompila un bloque grande del motor** (con el cambio de `game.h` del gate anterior fueron 171 objetos con `-j1`). **Todas las ediciones de cabeceras de este plan se hacen juntas en la Task 1**; las tareas siguientes tocan solo `.cpp`.
- Compilar **siempre con `-j1`** (como mucho `-j2`): máquina de 8,9 GB de RAM y 4 núcleos, y el sistema ya mató builds por memoria. El arranque del motor tarda ~2-3,5 min y cada autotest con recarga ~7 min: ejecútalos lo mínimo y espera la línea `RESULT:` con un bucle acotado, nunca con `sleep` fijos.
- Entorno en cada comando: `export PATH=/c/msys64/ucrt64/bin:$PATH MSYSTEM=UCRT64 MSYSTEM_PREFIX=C:/msys64/ucrt64`.
- Los `--user-dir` de prueba se crean nuevos y se borran antes de commitear.
- **El gate es bloqueante:** si alguna comprobación de las Tasks 3-6 falla por razones del motor, se detiene el plan, se reporta el fallo exacto con lo intentado y la recomendación, y **no se rebaja el objetivo por cuenta propia**.
- Mantener el patrón de salida del servidor (`shutdown()` + `fflush` + `std::_Exit( rc )`).
- Todo test debe poder fallar: cada comprobación nueva se acompaña de un sabotaje temporal revertido que la haga fallar.
- Configuración de ejecución: continuar en el worktree `.claude/worktrees/coop-step1-server` (tiene `build-client` compilado), sobre una rama nueva `stage1-gate` creada desde `zones-delivery-1`. La decisión del usuario sobre integrar `zones-delivery-1` en `master` sigue pendiente y este trabajo no la bloquea.

## Hechos verificados en el árbol (no re-derivar)

| Hecho | Dónde |
|---|---|
| 91 usos de `test_mode` en 33 archivos del motor (los más cargados: `sounds.cpp` 21, `sdlsound.cpp` 7, `animation.cpp` 6, `activity_actor.cpp` 5, `handle_liquid.cpp` 4) | `grep -rn test_mode src` |
| Trampas conocidas de `test_mode` en el servidor: `map_memory::load_submap` devuelve nulo; `query_yn` responde "no" sin bloquear; `Character::dispose_item` siempre falla; `cata_assert( !test_mode )` en `uilist::init` se compila a nada con NDEBUG (un `uilist` colgaría el bucle) | `src/map_memory.cpp`, `src/popup.cpp:288`, `src/character_inventory.cpp:874`, `src/uilist.cpp:438` |
| `get_avatar()`, `get_player_character()` y `get_player_view()` devuelven `g->u` (la referencia miembro `avatar &u`, ligada a `*u_ptr`) | `src/game.cpp:11482-11495`, `src/game.h:1148, 1165` |
| El código interno de `game` usa `u` directamente: 802 usos en `game.cpp`, 71 en `do_turn.cpp`, 31 en `game_io.cpp`, 9 en `handle_action.cpp`; solo 10 usos de `g->u` en total | `grep` por archivo |
| Patrón de indirección ya existente: `current_map` / `swap_map` | `src/current_map.h`, `src/current_map.cpp` |
| `monster::plan()` considera primero `get_player_character()` y después recorre `g->all_npcs()`; el resto de `monmove.cpp` (10 usos) y `monster.cpp` (18 usos) también usan `get_player_character()` / `get_avatar()` | `src/monmove.cpp:511-640`, `src/monster.cpp` |
| `avatar` admite asignación por movimiento (`get_avatar() = avatar()` se usa en el arranque del servidor) y existen `avatar::serialize/deserialize` | `src/server_headless.cpp`, `src/savegame_json.cpp:1601-1697` |
| El autotest del servidor sigue el patrón fase 1 + proceso hijo (`--zones-selftest`, `--headless-selftest`); los contadores de ID se elevan con `raise_ids`/`give_ids` | `src/server_headless.cpp`, `src/server_zone.cpp` |

## Review Focus

Condiciones que el diseño implica y que ninguna tarea nombra explícitamente; cada una tiene su prueba en la tarea indicada.

1. **`headless` bloqueando por error:** `debugmsg`, `popup`, `query_yn` y `uilist` no deben bloquear nunca el servidor (Task 2).
2. **Un sitio de `test_mode` que altera reglas se activa por error con `headless`:** debe seguir sin activarse (Task 2, tabla de auditoría).
3. **`u` primario contaminado:** al procesar el avatar B no debe cambiar el avatar A ni quedar `g` / accesores apuntando al avatar equivocado, tampoco ante excepciones (Task 3 y 4).
4. **El monstruo ignora al segundo avatar cuando el primero está lejos o ve a los dos (objetivo más cercano):** debe atacar a B (Task 5).
5. **Guardar un solo avatar pierde al otro, o repite IDs tras recargar** (Task 6).

---

### Task 1: Cabeceras y esqueleto (el único gran recompilado del plan)

**Files:**
- Modify: `src/cached_options.h`, `src/cached_options.cpp`, `src/game.h`, `src/game.cpp` (solo los tres accesores y los miembros nuevos)
- Create: `src/current_avatar.h`, `src/current_avatar.cpp`
- Modify si hace falta: `src/CMakeLists.txt` (si el glob no recoge los archivos nuevos)

**Interfaces:**
- Consumes: nada.
- Produces:
  - `extern bool headless_mode;` y `inline bool ui_disabled() { return test_mode || headless_mode; }` en `cached_options.h` (por defecto `false`).
  - `class current_avatar` con `avatar &get_avatar()`, y `class swap_avatar { explicit swap_avatar( avatar &a ); ~swap_avatar(); }` (RAII, restaura incluso ante excepción), espejo de `swap_map`. `game` guarda el puntero actual; `get_avatar()`, `get_player_character()` y `get_player_view()` devuelven el avatar actual (por defecto `u`, el primario).
  - En `game`: `avatar &add_avatar( std::unique_ptr<avatar> )`, `void remove_avatar( avatar & )`, `std::vector<avatar *> all_avatars()` (siempre incluye el primario en primer lugar; con un solo avatar, comportamiento idéntico al actual).
- [ ] **Step 1:** Crear la rama `stage1-gate` desde `zones-delivery-1` en el worktree. Verificar que `build-client` está al día (`ninja: no work to do`).
- [ ] **Step 2:** Hacer **todas** las ediciones de cabeceras del plan de una vez: las de arriba. Implementaciones mínimas que compilen (los cuerpos reales y las pruebas llegan en Tasks 2-3). No dejar para tareas posteriores ninguna edición de cabecera: si durante el trabajo aparece otra necesidad, anótala en el informe y agrúpala en una segunda pasada controlada con `-j1`, avisando de su coste.
- [ ] **Step 3:** Compilar y comprobar 0 warnings: `cmake --build build-client --target cataclysm cataclysm-server -j1 2>&1 | tee /tmp/e1g1.log | tail -5; grep -c "warning:" /tmp/e1g1.log` (recompilado grande; en segundo plano y con espera acotada).
- [ ] **Step 4:** Regresión: `--headless-selftest` y `--world-selftest` en `RESULT: PASS` con directorios nuevos (con `headless_mode` todavía `false` y el servidor aún con `test_mode`: nada cambia de comportamiento).
- [ ] **Step 5:** Commit: `engine: add headless_mode flag and current_avatar/swap_avatar skeleton (headers batch)`.

---

### Task 2: `headless` en lugar de `test_mode`

**Files:**
- Modify: los 33 archivos con `test_mode` que correspondan según la auditoría (solo `.cpp`), `src/server_headless.cpp`
- Create: `docs/superpowers/specs/2026-11-15-e1g-headless-audit.md` (la tabla de auditoría, en español)

**Interfaces:**
- Consumes: `headless_mode` y `ui_disabled()` (Task 1).
- Produces: un servidor que arranca con `headless_mode = true` y `test_mode = false`; semántica definida: **sin ventanas, sin sonido y sin menús; las preguntas devuelven su respuesta por defecto; `uilist::query` devuelve "cancelado" de inmediato y registra un error; `debugmsg` solo escribe en el registro; las reglas del juego no cambian.**

- [ ] **Step 1: Auditar los 91 usos.** Para cada uno, tabla con archivo:línea, qué hace y clasificación: **(P) presentación** (ventana, sonido, animación, menú, popup, carga de interfaz) → pasa a `ui_disabled()`; **(R) regla o atajo de prueba** (generación, crafteo, recetas, progreso de actividades, `dispose_item`, comprobaciones de estilo y traducción, `map_memory`) → **no** se activa con `headless`; **(D) dudoso** → decisión justificada. Revisar con especial cuidado `activity_actor.cpp` (5 usos), `handle_liquid.cpp` (4), `map.cpp` (3), `game.cpp` (3), `do_turn.cpp`, `character*.cpp`, `iuse.cpp`, `advanced_inv.cpp`.
- [ ] **Step 2: Escribir primero las comprobaciones** como pasos del autotest nuevo `--headless-mode-selftest` (fallan hasta implementar): con `headless_mode = true` y `test_mode = false`: (1) `debugmsg( … )` vuelve sin bloquear; (2) `query_yn( … )` vuelve sin bloquear con la respuesta por defecto; (3) `uilist` devuelve cancelado sin bloquear y registra el error (Review Focus 1); (4) `Character::dispose_item` funciona con normalidad sobre un objeto real (regla (R), Review Focus 2); (5) el arranque del servidor completo termina (`boot` + mapa + un paso) con `test_mode = false`; (6) tiempo de arranque medido y comparado con el actual (informar la diferencia; no es una aserción).
- [ ] **Step 3: Implementar** la clasificación: cambios (P) a `ui_disabled()`; el servidor fija `headless_mode = true` y deja de fijar `test_mode`; `uilist::query` con `headless_mode` devuelve cancelado y registra el error, en lugar del `cata_assert` que se borra con NDEBUG.
- [ ] **Step 4: Compilar y ejecutar.** 0 warnings; `--headless-mode-selftest` PASS; regresión `--headless-selftest`, `--world-selftest` y `--zones-selftest` en PASS (ahora sin `test_mode`; vigilar que el mundo nuevo y los guardados siguen comportándose igual).
- [ ] **Step 5: Sabotajes revertidos:** (a) `uilist` sin la salida inmediata → el paso 3 debe fallar o colgarse con tiempo límite (el autotest tiene un temporizador de seguridad que aborta con un mensaje claro); (b) clasificar `dispose_item` como (P) → el paso 4 debe fallar. Pegar las salidas.
- [ ] **Step 6: Commit:** `engine: replace test_mode with headless_mode in the server (presentation sites only)`.

---

### Task 3: `swap_avatar` y registro de avatares

**Files:**
- Modify: `src/current_avatar.cpp`, `src/game.cpp` (implementaciones de `add_avatar`, `remove_avatar`, `all_avatars`, accesores), `src/server_headless.cpp` (autotest), `src/server_main.cpp` (flag)
- Create: `docs/superpowers/specs/2026-11-15-e1g-primary-avatar-inventory.md` (inventario, en español)

**Interfaces:**
- Consumes: lo producido en Task 1.
- Produces: `add_avatar` crea un segundo avatar real (`character_type::NOW`, nombre dado, ID único de la secuencia del `game`) y lo coloca en una casilla libre; `swap_avatar` cambia a qué responden los tres accesores; autotest `--avatars-selftest` (se amplía en las Tasks 4-6).

- [ ] **Step 1: Escribir primero el autotest** (falla: no está implementado). Pasos `[avatars-selftest] step N/M OK …`: (1) `boot` y comprobar `all_avatars().size() == 1` y que `get_avatar()` es el primario; (2) `add_avatar( "Juan", pos )`: `size() == 2`, ID de personaje distinto, posición libre, y el primario no cambió (comparación campo a campo antes y después: posición, HP, nombre, nº de objetos); (3) dentro de `swap_avatar s( B )`: `get_avatar().name == "Juan"`, `get_player_character()` y `get_player_view()` también; al salir, de vuelta al primario; con anidado y con excepción lanzada dentro del ámbito (Review Focus 3); (4) `remove_avatar( B )` y recrearlo sin dejar rastro (conteo de avatares, IDs, y que no queda ninguna referencia colgante en `all_avatars()`).
- [ ] **Step 2: Implementar** las firmas de la Task 1.
- [ ] **Step 3: Inventario de suposiciones de "un solo avatar" (entregable).** Leyendo el código de `game.cpp` (802 usos de `u`), `do_turn.cpp` (71), `game_io.cpp` (31), `handle_action.cpp` (9) y los usos de `get_avatar()` en el servidor, escribir el documento de inventario: qué grupos de usos se refieren al **avatar primario por construcción** y qué consecuencias tiene para un segundo avatar (centrado de la burbuja con `update_map( u )`, cachés de visión, `cleanup_dead` y la muerte, `load_npcs`, `mon_info_update`, procesado de objetos y propiedad, mensajes, `Messages`, `uistate`). Para cada grupo: ¿afecta al servidor de la Etapa 1? ¿qué cambio de motor haría falta? Este documento condiciona el resto de la Etapa 1.
- [ ] **Step 4: Compilar y ejecutar** `--avatars-selftest` (PASS; 0 warnings).
- [ ] **Step 5: Sabotaje revertido:** hacer que `swap_avatar` no restaure el avatar al salir → el paso 3 debe fallar. Pegar la salida.
- [ ] **Step 6: Commit:** `engine: avatar registry and swap_avatar accessors, avatars selftest, primary-avatar inventory`.

---

### Task 4: Procesado por avatar en el paso del servidor

**Files:**
- Modify: `src/server_world_step.cpp`, `src/server_world_step.h`, `src/server_headless.cpp` (autotest)

**Interfaces:**
- Consumes: Task 3 y el espejo actual de `do_turn` en `server_world::step()` (con sus notas SYNC al commit 81309a5).
- Produces: `step()` y `process_zone()` recorren `all_avatars()`: los bloques que hoy asumen un solo avatar (`update_body`, actividades, sonidos, olor, `process_turn`, bodytemp/humedad/moral, clima, vehículos y objetos del avatar) se ejecutan **por avatar** mediante una función con el avatar como parámetro explícito (`process_avatar( avatar & )`), y los bloques del mundo se ejecutan una sola vez. **Con un solo avatar el resultado es idéntico al actual.** Política mínima para avatares sin control: curación y `set_moves( 0 )` (provisional, como en el gate anterior).

- [ ] **Step 1: Escribir primero los pasos del autotest** (fallan hasta implementar): (5) con dos avatares y 60 `step()`: el calendario avanza **exactamente 60** (el reloj no se avanza una vez por avatar), `process_avatar` se ejecutó para ambos en cada turno (contador por avatar), el avatar primario no cambió salvo por los efectos esperables del turno (hambre, sed), y B recibe los mismos efectos; (6) con un solo avatar el resultado es idéntico al actual: comparar el estado del avatar tras 60 turnos con y sin el registro (mismas semillas) o, si no es reproducible, comparar la lista de llamadas ejecutadas.
- [ ] **Step 2: Implementar.** Mantener y actualizar las notas SYNC: indicar qué bloques pasaron a `process_avatar` y que el mirror de `do_turn` sigue siendo copia manual. No tocar `do_turn.cpp`.
- [ ] **Step 3: Compilar y ejecutar** `--avatars-selftest` (pasos 1-6 PASS), y la regresión `--world-selftest` (el caso de un solo avatar).
- [ ] **Step 4: Sabotaje revertido:** no ejecutar `process_avatar` para B → el paso 5 debe fallar.
- [ ] **Step 5: Commit:** `server: per-avatar processing in the world step`.

---

### Task 5: Los monstruos tratan a todos los avatares como objetivo

**Files:**
- Modify: `src/monmove.cpp`, `src/monster.cpp` (y los puntos que resulten necesarios según el análisis), `src/server_headless.cpp` (autotest)
- Create: `docs/superpowers/specs/2026-11-15-e1g-monster-targeting.md` (análisis, en español)

**Interfaces:**
- Consumes: `all_avatars()` y `swap_avatar` (Tasks 1 y 3); el recorrido de `monster::plan()` (`monmove.cpp:511-640`).
- Produces: `monster::plan()` evalúa a **cada** avatar visible como objetivo candidato (misma lógica que hoy aplica al avatar primario: `sees`, `rate_target`, `is_fleeing`, ira) y conserva el comportamiento con un solo avatar. Documento con los demás usos de `get_player_character()` / `get_avatar()` en `monster.cpp` (18) y `monmove.cpp` (10), clasificados en: necesarios para el objetivo y el ataque (se cambian aquí) frente a efectos secundarios que se quedan en el avatar primario (se listan como hallazgos).

- [ ] **Step 1: Analizar** `monster::plan()`, `monster::move()`, `monster::attack_target()`, `monster::attitude()` y los 28 usos: qué cambia para dos avatares y qué no. Escribir el documento antes de tocar código.
- [ ] **Step 2: Escribir primero los pasos del autotest** (fallan hasta implementar): (7) un zombi colocado adyacente a B y **fuera del rango de visión de A**, con A lejos: tras ≤ 20 turnos B pierde salud por ese zombi (objetivo = B; **Review Focus 4**); (8) un zombi con A y B ambos visibles: ataca al más cercano (distancia menor), y al cambiar las distancias cambia de objetivo; (9) con un solo avatar, comportamiento sin cambios (la regresión del Step 3 de la Task 4 sigue pasando); (10) el segundo avatar mata al zombi con el ataque cuerpo a cuerpo que ya existe (`melee_attack`), y A no es el objetivo del ataque.
- [ ] **Step 3: Implementar** en `monster::plan()` un recorrido por `all_avatars()` que reutilice el bloque del avatar primario; ajustar el resto de usos que el análisis marque como necesarios.
- [ ] **Step 4: Compilar y ejecutar** `--avatars-selftest` (pasos 1-10 PASS; 0 warnings).
- [ ] **Step 5: Sabotaje revertido:** volver a dejar el recorrido solo con el avatar primario → el paso 7 debe fallar (B no pierde salud). Pegar la salida.
- [ ] **Step 6: Commit:** `engine: monsters target every avatar, not only the primary one`.

---

### Task 6: Guardado y recarga de dos avatares

**Files:**
- Modify: `src/server_headless.cpp` (autotest y `save_world`), `src/server_main.cpp` (flag oculto de la fase hija), y los `.cpp` del motor que haga falta para persistir el segundo avatar

**Interfaces:**
- Consumes: Tasks 3-5; el patrón de recarga en proceso hijo y `raise_ids`/`give_ids` de `server_zone.cpp`.
- Produces: el avatar primario se guarda con el guardado normal; el segundo se guarda en su propio JSON (`avatar::serialize`) **antes** de `g->save()`; al arrancar, `raise_ids` sobre todos los archivos de avatar **antes** de crear ningún avatar (regla de IDs del gate anterior); recarga con `add_avatar` + `avatar::deserialize`. Autotest `--avatars-selftest` con fase de recarga en proceso hijo.

- [ ] **Step 1: Escribir primero la comprobación** (falla): en la fase 1, dar a B un objeto reconocible en la mochila, dañarlo (HP < 100), situarlo en una posición conocida; guardar; relanzar el binario como hijo; la fase 2 arranca el mundo, recrea a B desde su JSON y comprueba **leyendo del disco**: HP, posición, nombre, objeto y que el avatar primario conserva también su estado; que los dos avatares siguen dentro del mapa; que los IDs nuevos asignados tras recargar no chocan con ningún ID guardado (Review Focus 5). El resultado final del padre depende del código de salida del hijo.
- [ ] **Step 2: Implementar.**
- [ ] **Step 3: Compilar y ejecutar** el autotest completo (PASS; 0 warnings).
- [ ] **Step 4: Sabotajes revertidos:** (a) borrar el JSON de B entre fases → `FAIL` que lo identifique; (b) quitar `raise_ids` de la fase 2 → el chequeo de IDs debe fallar (con contadores subidos a propósito, como en el gate anterior, para que no sea una comprobación vacía).
- [ ] **Step 5: Commit:** `server: save and reload a second avatar, raise ids before creating avatars`.

---

### Task 7: Regresión, informe del gate E1-G y veredicto

**Files:**
- Create: `docs/superpowers/specs/2026-11-15-e1g-gate-findings.md` (en español)

**Interfaces:**
- Consumes: todo lo anterior.
- Produces: el informe que decide si la Etapa 1 es viable tal como está escrita y qué cambios de motor hacen falta para el resto.

- [ ] **Step 1: Regresión completa:** `cataclysm` y `cataclysm-server` con 0 warnings; `--headless-selftest`, `--world-selftest`, `--zones-selftest`, `--headless-mode-selftest` y `--avatars-selftest` en `RESULT: PASS`; `git diff` frente a la base de `do_turn.cpp` (esperado: sin diferencias) y lista de archivos del motor tocados (todos deben figurar en la lista nominal del spec); `git status` limpio.
- [ ] **Step 2: Escribir el informe** con: resultado del gate por paso (PASS o el fallo exacto); tabla de auditoría de `test_mode` (resumen y enlace al documento); diferencia de tiempo de arranque con y sin `test_mode`; el inventario de suposiciones de avatar primario (resumen y qué impone al resto de la Etapa 1); el análisis de objetivos de monstruos y NPC (qué se cambió, qué usos quedan en el avatar primario, y el caso de los NPC aliados y hostiles, que **no** se trató); costes medidos de procesar dos avatares frente a uno; lista de archivos del motor tocados; y una **recomendación explícita** para el resto de la Etapa 1 (cuentas, protocolo, acciones, cliente delgado) con los cambios de motor adicionales que el gate haya revelado. Si algún resultado contradice el diseño de dos etapas, decirlo sin suavizar.
- [ ] **Step 3: Veredicto en lenguaje llano** para el usuario: qué significa que el gate pase y qué no significa.
- [ ] **Step 4: Commit:** `docs: stage 1 gate E1-G findings`.

---

## Self-review

- **Cobertura del spec (Etapa 1, paso previo y trabajo 1):** `headless` en lugar de `test_mode` con auditoría (Task 2); `swap_avatar` espejo de `swap_map` (Tasks 1 y 3); procesado por avatar (Task 4); monstruos con el segundo avatar como objetivo, el punto más incierto, con su sabotaje (Task 5); guardado y recarga de los dos avatares con la regla de IDs (Task 6); informe y veredicto (Task 7). Quedan fuera, por diseño, cuentas, protocolo, acciones y cliente delgado (trabajos 3 a 5 de la Etapa 1), que se planifican **después** de leer el informe de este gate.
- **Decisiones del plan, a revisar:** el segundo avatar se procesa con el avatar como parámetro explícito y no con un intercambio del contenido de `u` (porque `game` usa `u` ≈ 800 veces directamente); todas las cabeceras se editan en la Task 1 para pagar un solo recompilado grande; `headless` clasifica los 91 usos en presentación frente a reglas por auditoría; los NPC aliados y hostiles quedan sin tratar en este gate y se listan como hallazgo.
- **Consistencia de nombres:** `headless_mode`, `ui_disabled`, `current_avatar`, `swap_avatar`, `add_avatar`, `remove_avatar`, `all_avatars` (Task 1) se usan igual en Tasks 2-6; `process_avatar` (Task 4) en Tasks 5-7; flags `--headless-mode-selftest` y `--avatars-selftest`.
- **Proporción:** el plan fija firmas, aserciones, sabotajes y comandos; los cuerpos los decide el implementador porque dependen de comportamientos del motor que el propio gate debe descubrir.
