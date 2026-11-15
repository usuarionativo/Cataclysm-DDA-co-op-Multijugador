# E1-G · Auditoría de `test_mode` → `headless_mode` (Task 2)

Fecha: 2026-11-15 · Rama `stage1-gate` · Base: 84e3304 (Task 1: `headless_mode` y `ui_disabled()` en `src/cached_options.h`).

## Resumen

- **Objetivo:** que el servidor sin ventana arranque con `headless_mode = true` y `test_mode = false`. `headless_mode` solo quita la presentación (ventanas, sonido, animaciones, menús, popups, interfaz de carga, lectura de teclado); **no cambia ninguna regla del juego**. `test_mode` conserva su significado para `cata_test`.
- **Regla aplicada:** (P) presentación → `ui_disabled()` (= `test_mode || headless_mode`, idéntico a hoy bajo `test_mode` y sin cambio con `headless_mode == false`); (R) regla o atajo de prueba → se queda en `test_mode` (el servidor ya no lo activa); (D) dudoso → decisión justificada, conservadora.
- **Recuento** (`grep -rn test_mode src` en la base 84e3304: **96 líneas**; antes de la Task 1, en 0d2b14e, eran 93 (el plan decía 91) y la Task 1 añadió 3 en `cached_options.h`: líneas 53, 60 y 63). Cada línea tiene su fila en la tabla de abajo:

| Clase | Líneas | Acción |
|---|---|---|
| P (presentación) | 61 | `test_mode` → `ui_disabled()` |
| P sin cambio | 1 | `main.cpp:794` (cliente; ahí `headless_mode` nunca vale `true`) |
| D → P | 1 | `advanced_inv.cpp:2344` → `ui_disabled()` |
| R (regla / atajo / lint de prueba) | 13 | sin cambio |
| D → R | 4 | sin cambio (`activity_actor.cpp:8486`, `map.cpp:8587`, `translation_manager_impl.cpp:136`, `uilist.cpp:438`) |
| Declaraciones, comentarios, escritura del flag, identificadores ajenos, servidor | 16 | sin cambio, salvo el servidor (`server_headless.cpp:278`, `server_headless.h:13`) y el comentario de `advanced_inv.cpp:2342` |

- **Semántica nueva implementada solo para `headless_mode`** (no afecta a `test_mode` ni al juego normal):
  - `uilist::query()` (`src/uilist.cpp`): con `headless_mode` devuelve `UILIST_CANCEL` de inmediato (`ret_act = "UILIST.QUIT"`), registra con `debugmsg` "uilist::query called in headless mode (menu "…"); returning cancelled" y devuelve `nullptr` (el mismo valor que ya devuelve cuando `query_setup()` falla). Sustituye, para el servidor, al `cata_assert( !test_mode )` de `uilist::init()`, que con NDEBUG no hace nada.
  - `debugmsg` (`src/debug.cpp:542`, P): escribe en `debug.log` y vuelve; ya no acumula avisos pendientes de mostrar. Beneficio real en el servidor (build curses): sin `catacurses::stdscr`, el camino antiguo ya volvía sin bloquear, pero metía cada aviso en el estático `buffered_prompts()` (debug.cpp:563), que crecía sin límite en un servidor de larga ejecución; ahora no se acumula nada.
  - `query_popup::query_once()` (`src/popup.cpp:288`, P): devuelve `{false, "ERROR"}` sin ventana → `query_yn` devuelve su respuesta por defecto ("no", el cursor por defecto está en NO).
  - Lectura de teclado (`input_manager::get_input_event`, P en `ncurses_def.cpp`, `wincurse.cpp`, `sdltiles.cpp`): lanza `std::runtime_error` en lugar de esperar una tecla que nunca llega; `pump_events` no hace nada.
  - **Límite de la semántica "las preguntas devuelven su respuesta por defecto":** solo vale para `query_popup`/`query_yn`. `query_int` y `string_input_popup` no tienen guarda propia: bajo headless llegan a `get_input_event` y lanzan `std::runtime_error` (exactamente igual que con el antiguo `test_mode`); el paso del servidor la captura como error del paso. No se cambia en esta tarea.
  - `liquid_handler::handle_all_liquid` (`src/handle_liquid.cpp:115`, Ruling 6): con `headless_mode`, cuando `handle_liquid` devuelve `false` (menú cancelado), el resto del líquido se vierte en el suelo en la casilla del personaje (el mismo camino que `handle_npc_liquid` cuando no cabe en ningún recipiente). Sin esto el bucle no terminaba nunca. El jugador y `cata_test` no cambian (la rama solo existe con `headless_mode`).
- **El servidor** (`src/server_headless.cpp`, `boot_impl`): fija `headless_mode = true` y `test_mode = false` (antes `test_mode = true`). La variable `boot_with_test_mode` solo existe para el paso 7 del autotest (medir el arranque antiguo en un proceso hijo). Ningún otro archivo `src/server_*` usa `test_mode` (comprobado: `server_world_step.cpp`, `server_zone.cpp`, `net_*`: 0 usos).
- **Tiempo de arranque** medido por el autotest: ver "Medición" al final.

## Diferencias reales de comportamiento del servidor (test_mode → headless_mode)

Son las consecuencias de que los sitios (R) dejen de activarse en el servidor; son intencionadas (el servidor juega con las reglas normales):

1. `map_memory::load_submap` vuelve a leer la memoria de mapa del avatar desde disco (antes devolvía nulo).
2. `Character::dispose_item` construye su menú; sin nadie que responda, el menú se cancela y devuelve `false` (antes devolvía `false` sin menú). `handle_liquid` construye el menú de líquidos, que se cancela (antes: acción fija de los tests, `spill_all`). **Caso peligroso encontrado en la revisión:** `liquid_handler::handle_all_liquid` repite `handle_liquid` mientras quede líquido e ignora su resultado; con el menú cancelado no terminaba nunca (cuelgue silencioso del bucle del mundo; cada pasada añadía "Never mind." al registro de mensajes). Es alcanzable desde crafting.cpp (791, 1551, 3034, 3103, vía `handle_all_or_npc_liquid` para avatares), butchery.cpp:871, `heat_activity_actor::finish` (activity_actor.cpp:11978, 11985) e iuse.cpp:7576. Arreglo (Ruling 6): respaldo solo-headless que vierte el resto en el suelo en la casilla del personaje; lo comprueba el paso 5 del autotest (y su sabotaje, que lo hace colgarse y lo para el watchdog). `consume_liquid` y los demás llamadores de `handle_liquid` siguen cancelando (correcto para ellos).
   Otros bucles revisados que reintentan sobre un resultado que puede venir de un menú cancelado: `get_liquid_target` (handle_liquid.cpp:429, sale con `return false` al cancelar), `consume_liquid` (:240, sale al recibir `false`), item_pocket.cpp:822 (sale al recibir `false`), crafting.cpp:3313 (`while( selected >= 1 )`, sale con cancelado < 0), debug_menu.cpp:2831 (sale con `UILIST_CANCEL`), veh_shape.cpp:191 y vehicle_use.cpp:254/425/2684 (`while( menu.query() )`: `veh_menu::query` devuelve `false` al cancelar), y los que ya revisó el revisor (avatar.cpp:658/680, character.cpp:4308, character_guns.cpp:277, iexamine.cpp:486): todos terminan. No hay `while( !query_yn( … ) )` en `src`.
3. Preguntas: `iuse::blech_because_unclean` y `activity_actor.cpp:8486` ya no aplican el atajo "sí" de los tests; preguntan con `query_yn` y reciben la respuesta por defecto ("no"): no se come comida sucia y la actividad sin cargas no continúa.
4. `Character::get_group_available_recipes` vuelve a usar su caché por turno (los tests la desactivan).
5. Se dejan de ejecutar las comprobaciones de estilo de texto, de plurales irregulares y de planos de construcción al cargar JSON, el aviso de mapgen con `uniform_terrain` y el de ataques de monstruo sobrescritos; no se cargan los `.mo` de los mods `TEST_DATA`; no se registra el aviso informativo de mapas superpuestos de `map::load`; `set_proficiency_practice` vuelve a ser un no-op.

## Tabla de auditoría (una fila por línea de `grep -rn test_mode src`, base 84e3304)

**Los números de línea son los de la base 84e3304.** En HEAD solo se desplazan en tres archivos: `uilist.cpp` (+1 por el `#include "debug.h"`: `uilist.cpp:438` es `:439`), `handle_liquid.cpp` (+8 desde la línea 123 por el respaldo de Ruling 6: `handle_liquid.cpp:274-280` son `:282-288`) y `advanced_inv.cpp`/demás archivos con sustituciones de una línea por otra (sin desfase). `server_headless.cpp:278` se convirtió en un bloque de comentario y dos asignaciones.

**Ediciones no compiladas en el build del servidor (CURSES, `-DIMTUI`):** sdltiles.cpp (3), animation.cpp (5, las de `#if defined(TILES)`), map.cpp (2, TILES), sounds.cpp (21) y sdlsound.cpp (7) (`SDL_SOUND`), wincurse.cpp (2, excluido por `TUI`). Las de TILES y SDL_SOUND se compilaron aparte en la fix round 1 (ver el informe de la tarea); las de wincurse.cpp se aceptan por revisión.

| # | Archivo:línea | Qué hace | Clase | Decisión | Motivo |
|---|---|---|---|---|---|
| 1 | activity_actor.cpp:8486 | `query_yn(...) \|\| test_mode`: continúa la actividad aunque la herramienta no tenga cargas | D→R | sin cambio | Atajo de test que fuerza un "sí"; en headless la pregunta recibe su respuesta por defecto ("no") y la actividad se detiene como haría un jugador que no confirma. No activar reglas con headless. |
| 2 | activity_actor.cpp:13470 | `g->set_zoom` + `mark_main_ui_adaptor_resize` al acabar la ordenación de zonas | P | `!ui_disabled()` | Solo zoom de la vista. |
| 3 | activity_actor.cpp:13492 | ídem en `restore_viewport` | P | `!ui_disabled()` | Solo vista. |
| 4 | activity_actor.cpp:13533 | ídem en `stage_init` | P | `!ui_disabled()` | Solo vista. |
| 5 | activity_actor.cpp:14147 | ídem al recalcular el encuadre | P | `!ui_disabled()` | Solo vista. |
| 6 | advanced_inv.cpp:2342 | comentario del sitio siguiente | — | comentario actualizado | Acompaña al cambio de la fila 7. |
| 7 | advanced_inv.cpp:2344 | sin UI usa la cantidad máxima en lugar de `query_int` | D→P | `ui_disabled()` | Es una pregunta: en headless debe devolver su respuesta por defecto sin bloquear; el valor por defecto de `query_int` aquí es la capacidad del destino, que acaba recortada a `possible_max`: el mismo valor que toma la rama sin UI. La pantalla de inventario avanzado no se usa en el servidor. |
| 8 | animation.cpp:290 | `draw_explosion` vuelve sin dibujar | P | `ui_disabled()` | Animación (dentro de `#if defined(TILES)`: no se compila en el build CURSES; compilado aparte en build-coop-tiles, ver fix round 1). |
| 9 | animation.cpp:336 | `draw_custom_explosion` | P | `ui_disabled()` | Animación (fuera de `#if defined(TILES)`: el único de los 6 que se compila en el build CURSES). |
| 10 | animation.cpp:513 | `game::draw_bullet` | P | `ui_disabled()` | Animación (dentro de `#if defined(TILES)`; ídem). |
| 11 | animation.cpp:593 | `game::draw_hit_mon` | P | `ui_disabled()` | Animación (dentro de `#if defined(TILES)`; ídem). |
| 12 | animation.cpp:627 | `game::draw_hit_player` | P | `ui_disabled()` | Animación (dentro de `#if defined(TILES)`; ídem). |
| 13 | animation.cpp:898 | `draw_line`/animación de trayectoria | P | `ui_disabled()` | Animación (dentro de `#if defined(TILES)`; ídem). |
| 14 | cached_options.h:42 | comentario de `test_mode` | — | sin cambio | Cabecera (Task 1). |
| 15 | cached_options.h:44 | `extern bool test_mode;` | — | sin cambio | Declaración. |
| 15b | cached_options.h:45 | `enum class test_mode_spilling_action_t` | — | sin cambio | Identificador ajeno (atajo de handle_liquid). |
| 15c | cached_options.h:49 | `extern test_mode_spilling_action_t test_mode_spilling_action;` | — | sin cambio | Identificador ajeno. |
| 16 | cached_options.h:53 | comentario de `headless_mode` (Task 1) | — | sin cambio | Línea nueva de la Task 1. |
| 17 | cached_options.h:60 | comentario de `ui_disabled()` (Task 1) | — | sin cambio | Línea nueva de la Task 1. |
| 18 | cached_options.h:63 | `return test_mode \|\| headless_mode;` (Task 1) | — | sin cambio | Definición de `ui_disabled()`. |
| 19 | cached_options.cpp:7 | `bool test_mode;` | — | sin cambio | Definición. |
| 19b | cached_options.cpp:19 | definición de `test_mode_spilling_action` | — | sin cambio | Identificador ajeno. |
| 20 | cata_utility.cpp:308 | error al escribir un archivo: `DebugLog` en vez de `popup` | P | `ui_disabled()` | Popup. |
| 21 | cata_utility.cpp:338 | ídem (variante con `fs::path`) | P | `ui_disabled()` | Popup. |
| 22 | character.cpp:7197 | `set_zoom` al cancelar la ordenación de zonas | P | `!ui_disabled()` | Solo vista. |
| 23 | character_crafting.cpp:188 | los tests desactivan la caché de recetas por turno | R | sin cambio | Recetas. |
| 24 | character_inventory.cpp:874 | `dispose_item` devuelve `false` sin menú | R | sin cambio | Regla (Review Focus 2); en headless sigue su camino normal y el menú se cancela (autotest paso 4). |
| 25 | character_proficiency.cpp:120 | `set_proficiency_practice` solo funciona en tests | R | sin cambio | API de test. |
| 26 | debug.cpp:542 | `debugmsg` vuelve tras escribir en el log (sin aviso en pantalla) | P | `ui_disabled()` | Popup de error; en headless solo registro. |
| 27 | do_turn.cpp:237 | `handle_key_blocking_activity` no lee teclado | P | `ui_disabled()` | Lectura de teclado para interrumpir actividades (Ruling 2: único cambio en do_turn.cpp, idéntico con `headless_mode == false`). |
| 28 | handle_liquid.cpp:274 | acción de derrame fija de los tests (`test_mode_spilling_action`) | R | sin cambio | Atajo de test; en headless el menú de líquidos se cancela. NO se activa `spill_all` en headless (derramaría también en llamadores donde cancelar es lo correcto, p. ej. `consume_liquid`); el bucle de `handle_all_liquid` recibe en su lugar un respaldo solo-headless (Ruling 6, ver "Diferencias reales" n.º 2). |
| 29 | handle_liquid.cpp:275 | `switch( test_mode_spilling_action )` | — | sin cambio | Identificador ajeno (parte de la fila 28). |
| 30 | handle_liquid.cpp:276 | `case test_mode_spilling_action_t::spill_all` | — | sin cambio | Identificador ajeno. |
| 31 | handle_liquid.cpp:280 | `case test_mode_spilling_action_t::cancel_spill` | — | sin cambio | Identificador ajeno. |
| 32 | game.cpp:415 | sin popup de logro | P | `ui_disabled()` | Popup. |
| 33 | game.cpp:3321 | `game::draw` vuelve sin dibujar | P | `ui_disabled()` | Ventana. |
| 34 | game.cpp:6484 | `set_zoom` del encuadre de ordenación | P | `!ui_disabled()` | Solo vista. |
| 35 | iuse.cpp:1108 | come comida sucia sin preguntar ("a test told us to") | R | sin cambio | Atajo de test que cambia el resultado; en headless `query_yn` → "no". |
| 36 | loading_ui.cpp:220 | `loading_ui::show` no dibuja | P | `ui_disabled()` | Interfaz de carga. |
| 37 | main.cpp:350 | `--check-mods` pone `test_mode = true` | — | sin cambio | Escritura del flag en el cliente. |
| 38 | main.cpp:794 | el cliente no inicializa curses si `test_mode` | P | sin cambio | Presentación, pero en `main.cpp` del cliente, donde `headless_mode` nunca vale `true`; cambiarlo no aporta nada y el servidor no usa este `main`. |
| 39 | map.cpp:7508 | marca sucia la caché de dibujo de tiles (TILES) | P | `!ui_disabled()` | Dibujo. |
| 40 | map.cpp:8587 | aviso informativo de mapa no principal superpuesto | D→R | sin cambio | Diagnóstico pensado para los tests; el prototipo de zonas carga mapas superpuestos a propósito y llenaría el log. No es presentación. |
| 41 | map.cpp:10483 | ídem caché de dibujo (TILES) | P | `!ui_disabled()` | Dibujo. |
| 42 | map_memory.cpp:365 | `load_submap` devuelve nulo | R | sin cambio | Memoria de mapa (trampa conocida): en headless se carga normal. |
| 43 | monstergenerator.cpp:1295 | aviso de ataque sobrescrito | R | sin cambio | Lint de datos. |
| 44 | ncurses_def.cpp:388 | `pump_events` no hace nada | P | `ui_disabled()` | Teclado. |
| 45 | ncurses_def.cpp:415 | `get_input_event` lanza excepción | P | `ui_disabled()` | Teclado: mejor una excepción que un `getch` sin terminal. |
| 46 | output.cpp:2937 | sin texto de combate flotante | P | `ui_disabled()` | Animación. |
| 47 | overmap_terrain.cpp:905 | aviso de `uniform_terrain` incompatible | R | sin cambio | Lint de terreno del overmap. |
| 48 | popup.cpp:288 | `query_once` devuelve `ERROR` sin ventana | P | `ui_disabled()` | Popup: las preguntas devuelven su respuesta por defecto. |
| 49 | recipe.cpp:782 | comprobación de requisitos de planos | R | sin cambio | Lint de recetas. |
| 50 | recipe_dictionary.cpp:481 | no sondea el teclado (QUIT) durante la búsqueda de recetas | P | `!ui_disabled()` | Teclado; si no, `handle_input` llegaría a `get_input_event`. |
| 51 | sdltiles.cpp:535 | `refresh_display` no presenta | P | `ui_disabled()` | Ventana (en este build CURSES sin TILES el archivo queda fuera por `#if defined(TILES)`). |
| 52 | sdltiles.cpp:4020 | `pump_events` | P | `ui_disabled()` | Teclado (fuera de este build: TILES). |
| 53 | sdltiles.cpp:4035 | `get_input_event` lanza excepción | P | `ui_disabled()` | Teclado (fuera de este build: TILES). |
| 54 | server_headless.h:13 | comentario "Relies on … `test_mode`" | — | comentario actualizado | Ruling 1. |
| 55 | server_headless.cpp:278 | el servidor fija `test_mode = true` | servidor | `test_mode = boot_with_test_mode; headless_mode = !boot_with_test_mode;` | Objetivo de la tarea (`boot_with_test_mode` solo para el paso 6). |
| 56-62 | sdlsound.cpp:378, 404, 482, 498, 962, 995, 1034 | música y efectos: `play_music_file`, `musicFinished`, `stop_music`, `update_music_volume`, `play_variant_sound` ×2, `play_ambient_variant_sound` | P | `ui_disabled()` | Sonido (fuera de este build: `#if defined(SDL_SOUND)`, SOUND=OFF). |
| 63-83 | sounds.cpp:830, 838, 846, 854, 864, 872, 889, 1028, 1131, 1312, 1410, 1515, 1558, 1581, 1644, 1706, 1738, 1750, 1907, 1947, 1962 | `sfx::*` (fade, canales, volumen, motor de vehículo, ambiente, disparo, impacto, muerte, música de peligro, estamina, sordera, pasos, obstáculos, sonidos de actividad) | P | `ui_disabled()` | Sonido; todas dentro de `#if defined(SDL_SOUND)` (fuera de este build). Ninguna toca estado de juego. |
| 84 | text_style_check_reader.cpp:32 | comprobación de estilo de texto | R | sin cambio | Lint. |
| 85 | uilist.cpp:438 | `cata_assert( !test_mode )` en `uilist::init` | D→R | sin cambio + salida nueva solo para headless en `uilist::query` | El assert es para `cata_test`; para el servidor se añade comportamiento real (cancelar y registrar) controlado por `headless_mode` únicamente. |
| 86 | translation_manager_impl.cpp:136 | no carga `.mo` de mods `TEST_DATA` fuera de tests | D→R | sin cambio | Contenido de prueba, no presentación. |
| 87 | translation.cpp:90 | detección de plurales irregulares | R | sin cambio | Lint de traducción. |
| 88 | translation.cpp:134 | estilo de texto en `translation::deserialize` (cadena) | R | sin cambio | Lint. |
| 89 | translation.cpp:201 | ídem (objeto) | R | sin cambio | Lint. |
| 90 | wincurse.cpp:687 | `pump_events` | P | `ui_disabled()` | Teclado (no se compila en NINGÚN build configurado: build-client define `-DIMTUI`, `cursesport.h` define entonces `TUI` y todo lo que sigue a `#ifndef TUI` en wincurse.cpp:8 queda excluido; aceptado por revisión: idéntico a ncurses_def.cpp y `cached_options.h` se incluye en wincurse.cpp:12 dentro del mismo bloque). |
| 91 | wincurse.cpp:702 | `get_input_event` lanza excepción | P | `ui_disabled()` | Teclado (no se compila en NINGÚN build configurado: build-client define `-DIMTUI`, `cursesport.h` define entonces `TUI` y todo lo que sigue a `#ifndef TUI` en wincurse.cpp:8 queda excluido; aceptado por revisión: idéntico a ncurses_def.cpp y `cached_options.h` se incluye en wincurse.cpp:12 dentro del mismo bloque). |
| 92 | ui_manager.cpp:365 | `redraw_invalidated` no dibuja | P | `ui_disabled()` | Ventana. |
| 93 | ui_manager.cpp:501 | `background_pane` no se registra en la pantalla | P | `!ui_disabled()` | Ventana. |

(Las filas 56-62 y 63-83 agrupan 7 y 21 líneas idénticas en forma y clase: con las filas 15b, 15c y 19b la tabla cubre las 96 líneas.)

## Medición

Paso 7 de `--headless-mode-selftest` (paso 6 antes de la fix round 1): arranque completo de un mundo nuevo (`boot()`: datos, mundo, overmap, burbuja), primero con `headless_mode` en el propio proceso y después con `test_mode` (arranque antiguo) en un proceso hijo, en el mismo `--user-dir`. Solo informa; no es una aserción. El segundo arranque lee `data/` con la caché de archivos del sistema caliente, lo que favorece al arranque antiguo.

| Ejecución | headless_mode (ms) | test_mode (ms) | Diferencia |
|---|---|---|---|
| 1 | 121 814 | 123 130 | −1 316 ms (−1,1 %) |
| 2 (tras los sabotajes de la Task 2) | 123 815 | 121 728 | +2 087 ms (+1,7 %) |
| 3 (fix round 1, antes de sus sabotajes) | 121 454 | 121 456 | −2 ms (0,0 %) |
| 4 (fix round 1, final) | 120 164 | 121 622 | −1 458 ms (−1,2 %) |

Conclusión: **sin diferencia apreciable** (≈ ±2 %, dentro del ruido entre ejecuciones). Las comprobaciones de estilo y plurales que `headless` ya no hace no pesan en el arranque de esta máquina; cargar la memoria de mapa tampoco (mundo nuevo). Ruido de referencia: los nueve arranques medidos en esta sesión por este autotest (con uno u otro modo, incluidos los de prueba previa y sabotaje) oscilaron entre 118,9 y 127,0 s.

## Verificación

- `--headless-mode-selftest`: `RESULT: PASS` (7/7 pasos tras la fix round 1; temporizador de seguridad por paso: 60 s en los pasos 1-5, 120 s en el 6, 900 s en el arranque y 960 s en la medición).
- **Paso 1 (debugmsg) — limitación:** su mitad "vuelve sin bloquear" NO discrimina en el build curses del servidor: sin `catacurses::stdscr` el `debugmsg` antiguo ya volvía de inmediato (encolaba el aviso en `buffered_prompts()`). Solo la mitad "llega al registro" puede fallar; la línea de salida del paso lo dice. El beneficio real del cambio es que ya no se acumulan avisos sin límite.
- Paso 5 (Ruling 6): `liquid_handler::handle_all_liquid` con 5 cargas de `water_clean` termina, el suelo gana +5 cargas y el personaje no conserva ninguna.
- Regresión con `headless_mode` y sin `test_mode`: `--headless-selftest`, `--world-selftest` y `--zones-selftest` en `RESULT: PASS` (incluidas sus fases de recarga en proceso hijo).
- Sabotaje (a), `uilist::query` sin la salida inmediata: `FAIL step 3: excepción: input_manager::get_input_event called in test mode` (la lectura de teclado, ahora P, lanza en vez de esperar).
- Sabotaje (b), `dispose_item` clasificado como (P): `FAIL step 4: dispose_item no llegó a su menú (…): tomó el atajo de test_mode`.
- Sabotaje (c), sin el respaldo de `handle_all_liquid`: `FAIL step 5: WATCHDOG: el paso no terminó en 60 s (bloqueado esperando entrada o colgado); se aborta el proceso` (código 3).
- Sabotaje (d), `realDebugmsg` sin la escritura `DebugLog`: `FAIL step 1: el mensaje de debugmsg no aparece en …/config/debug.log`.
- Compilación de las ediciones que el build del servidor no compila: objetos TILES (`sdltiles.cpp`, `animation.cpp`, `map.cpp`) en `build-coop-tiles` con 0 warnings y 0 errores; `sounds.cpp` y `sdlsound.cpp` con `-DSDL_SOUND -fsyntax-only` con 0 errores y 0 warnings; `wincurse.cpp` aceptado por revisión.
- Antes de implementar (autotest escrito primero, motor sin clasificar): el paso 2 (`query_yn`) acaba en `SIGSEGV` con `headless_mode` y sin `test_mode`.
