# Gate E1-G · Inventario de suposiciones de "un solo avatar primario"

Fecha: 2026-11-15 · Rama `stage1-gate` · Task 3 del plan
`docs/superpowers/plans/2026-11-15-stage1-gate-headless-two-avatars.md`.

Este documento condiciona las Tasks 4-7 y el resto de la Etapa 1. Inventaría
los sitios del motor que suponen que hay un único avatar humano, los agrupa
por lo que suponen y, para cada grupo, dice (i) a qué avatar se refieren,
(ii) qué consecuencia tiene para un segundo avatar y (iii) si afecta al
servidor de la Etapa 1 (una sola zona, grupo atado a ≈ 50 casillas) y qué
cambio de motor haría falta.

Los números de línea son de `53c10ef` más los cambios de esta tarea (solo
`game.cpp` se desplaza unas 25 líneas a partir de ≈ 10730). Lo marcado
**[no verificado]** se infirió por nombre o por lectura parcial y no se trazó
de punta a punta.

## 0. Dos tipos de "u" que hay que distinguir

Esto es lo más importante del inventario: el nombre `u` significa dos cosas
distintas según el archivo.

| Forma | Dónde | A qué avatar se refiere con `swap_avatar` vivo |
|---|---|---|
| Miembro `game::u` (referencia a `*u_ptr`) | `game.cpp` (≈ 817 apariciones de la palabra `u`, 706 de `u.`), `game_io.cpp` (32), `handle_action.cpp` (9) — todo método de `game` | SIEMPRE el **primario**, por construcción (`game.h:1194`; `swap_avatar` no lo cambia, `current_avatar.h:36-40`) |
| Local `avatar &u = get_avatar();` | `do_turn.cpp` (72 apariciones; locales en `do_turn.cpp:115`, `:240`, `:283`, `:419`, `:506`), `server_world_step.cpp:80`, `:221`, `:397` | el avatar **actual**: sigue al swap |
| `get_avatar()` / `get_player_character()` / `get_player_view()` | ≈ 1.500 sitios del resto del motor (`lightmap.cpp`, `monmove.cpp`, `handle_liquid.cpp`, `creature_tracker.cpp`, …) | el avatar **actual**: sigue al swap |

Consecuencia directa: dentro de un `swap_avatar s( B )`, el código de
`do_turn.cpp` y de `server_world::step()` trabaja sobre B, pero cualquier
método de `game` al que llame (`update_map`, `walk_move`, `place_player`,
`vertical_move`, `mon_info_update`, `is_game_over`, `critter_by_id`,
`shared_from`, …) sigue trabajando sobre el primario. Hay código que MEZCLA
las dos formas en la misma función: `game::do_regular_action( act, avatar
&player_character, … )` recibe al jugador por parámetro y aun así consulta
`u.has_effect( effect_incorporeal )` y `u.has_flag( …NO_HANDS )`
(`handle_action.cpp:2328`, `:2333`) y `vertical_move( …, u.has_flag(
json_flag_PHASE_MOVEMENT ) )` (`:2566`, `:2599`, `:2613`).

**Regla para el servidor (Tasks 4-6):** las acciones de B solo se pueden
ejecutar por funciones que reciban al personaje por parámetro o que lean el
avatar actual (`get_avatar()`), y siempre dentro de `swap_avatar( B )`. Los
métodos de `game` que usan el miembro `u` NO sirven para B sin cambio de
motor (grupos 2 y 3).

## 1. Burbuja de realidad centrada en el primario (`update_map( u )`)

- Sitios: `game.cpp:1005` (`update_map( u )` al empezar la partida),
  `game.cpp:8252` (`place_player`: `update_map( u, z_level_changed )` tras
  cada paso del jugador), `game.cpp:9589` (escaleras), `game_io.cpp:432` (al
  cargar). `game::update_map( Character &p, … )` (`game.cpp:10161`) usa la
  posición de `p` para calcular el desplazamiento, pero luego hace
  `u.setpos( … )` (`game.cpp:10192` y `:10238`) y
  `u.shift_destination( -shift_ms )` (`:10215`): **llamar a
  `update_map( B )` TELETRANSPORTA AL PRIMARIO** a la casilla relativa de B.
- (i) primario por construcción.
- (ii) La burbuja (`MAPSIZE` × `MAPSIZE` submapas) sigue al primario. La
  posición de los `Creature` es absoluta (`creature.h:809`, `tripoint_abs_ms
  location`), así que B no se corrompe cuando la burbuja se desplaza; pero el
  estado de B en coordenadas de burbuja (destino de auto-movimiento,
  `grab_point` es relativo y no se toca) no se desplaza con `shift_destination`
  (solo se aplica a `u`). Si B se aleja más de ≈ `HALF_MAPSIZE_X` (≈ 60
  casillas) del primario, sale de la burbuja y `map` deja de tener sus
  casillas cargadas.
- (iii) Afecta a la Etapa 1, pero queda CONTENIDO por la regla de grupo atado
  a ≈ 50 casillas (dentro de la burbuja de 132 casillas centrada en el
  primario). Cambio necesario: (a) que el servidor mueva a B solo con
  funciones que no llamen a `update_map` (o una variante de `walk_move` /
  `place_player` parametrizada por personaje, en `game.cpp`, sin cabecera si
  se hace como función estática nueva); (b) que el ancla de la burbuja sea
  el primario (o el centroide del grupo) y que el tether impida a B salir.
  Para un mundo abierto sin tether (Etapa 2) haría falta una burbuja por
  grupo (zonas de `server_zone`) o una burbuja multi-ancla (cambio grande).

## 2. Movimiento y acciones del jugador escritas contra `u`

- Sitios: `game::walk_move` (`game.cpp:7555-7928`: `u.pos_bub`,
  `u.grab_point`, `u.mod_moves`, `u.make_footstep_noise`,
  `cata_event_dispatch::avatar_moves( …, u, … )` en `:7859`), `place_player`
  (`:8080`), `vertical_move` (`:9265`), `autopulp_or_butcher( avatar &u )`
  (`:7929`, este sí por parámetro), `handle_action.cpp` (sección 0).
- (i) primario.
- (ii) Con un swap a B, `walk_move` mueve y cobra movimientos al PRIMARIO.
- (iii) Afecta a la Etapa 1 ("primer juego mínimo": mover, esperar, atacar
  cuerpo a cuerpo). Cambio: un camino de movimiento por personaje para el
  servidor (p. ej. `Character::move_to`-like o portar el núcleo de
  `walk_move` a una función que reciba `avatar &`), solo en `.cpp` del
  servidor o `game.cpp`. Esperar (`set_moves`/`mod_moves` sobre B) no tiene
  problema. El ataque cuerpo a cuerpo (`Character::melee_attack`) recibe el
  objetivo por parámetro **[no verificado de punta a punta: mensajes y
  `get_player_view()` dentro de `melee.cpp`]**.

## 3. Búsqueda de criaturas: B "no existe" para el motor

- Sitios: `creature_tracker::creature_at` (`creature_tracker.cpp:326-330`:
  compara solo con `get_avatar()`); `game::is_empty` (`game.cpp:4840-4853`,
  vía `creature_at`); `game::critter_by_id` (`game.cpp:4372-4380`: solo
  `u.getID()` y luego NPCs); `game::shared_from` (`game.cpp:4342-4363`: solo
  `u_shared_ptr`, monstruos y NPCs: para B devuelve `nullptr`);
  `game::Creature_range` (`game.cpp:10700-10707`: monstruos, NPCs y `u`);
  `game::num_creatures` (`game.cpp:4555`, "+1 for the player").
- (i) `creature_at` usa el avatar ACTUAL; el resto, el primario.
- (ii) Fuera de un swap: un monstruo no ve a B como ocupante de su casilla
  (puede entrar en ella), B no es objetivo de `creature_at`, `all_creatures()`
  no lo recorre (ni efectos de área, ni explosiones, ni campos que iteran
  criaturas **[no verificado sitio a sitio]**), `critter_by_id( B.id )`
  devuelve `nullptr` (misiones, monturas `game.cpp:1772`, `passenger_id` de
  vehículos) y `shared_from( B )` devuelve `nullptr` (monturas `:1779`,
  `mon_info_update` `:3921`, objetivos de ataque que guardan `weak_ptr`).
  Dentro de un swap a B, `creature_at` ve a B pero deja de ver al PRIMARIO.
  `add_extra_avatar` (Task 3) ya salta explícitamente las casillas de todos
  los avatares porque `is_empty` no los conoce.
- (iii) Afecta a la Etapa 1 de lleno (los zombis deben atacar a B y no
  atravesarlo). Cambios, todos solo-`.cpp`: `creature_tracker.cpp`
  (aprobado para la Task 5) recorriendo `g->all_avatars()`;
  `critter_by_id`, `shared_from` (los avatares extra ya son
  `shared_ptr_fast`, `game.h:1284`) y `Creature_range` en `game.cpp`;
  `num_creatures` en `game.cpp`. Coste: `all_avatars()` reserva memoria en
  cada llamada (Important #2 de la Task 1) → la vista sin reserva va en la
  segunda pasada de cabeceras.

## 4. Visión, luz y cachés de visibilidad

- Sitios: `lightmap.cpp:257`, `:556` (`apply_character_light(
  get_player_character() )`: solo la luz que lleva el avatar actual), `:884`,
  `:898-899`, `:960`, `:1013`, `:1351` (caché de visibilidad / `seen_cache`
  desde el avatar actual); `game::mon_info_update` (`game.cpp:3783-3960`:
  `u.get_mon_visible()`, `u.get_visible_creatures`, `u.view_offset`);
  `game::update_overmap_seen` (`game.cpp:10262-10265`: `u.pos_abs_omt()`);
  `do_turn.cpp:682` y `server_world_step.cpp` (`m.build_map_cache( levz,
  true )`).
- (i) `lightmap.cpp` usa el avatar actual; `mon_info_update` y
  `update_overmap_seen`, el primario.
- (ii) La linterna de B solo ilumina si la caché de luz se construye con B
  como avatar actual; la caché de visibilidad es UNA por mapa: sirve a un
  solo observador. `mon_info_update` alimenta los avisos de "monstruo a la
  vista" que interrumpen actividades (`uistate.distraction_hostile_spotted`,
  `game.cpp:3959`) solo para el primario. El overmap visto solo se revela
  para el primario.
- (iii) Afecta a la Etapa 1 en la PRESENTACIÓN (qué ve el cliente de B) y en
  las interrupciones. Cambio: el servidor calcula la visión de cada jugador
  bajo `swap_avatar` (reconstruir la caché de visibilidad por avatar cuando
  se le envía su vista; coste de CPU por jugador) o un cálculo de FOV propio
  del servidor para el cliente delgado; la luz de todos los avatares en
  `lightmap.cpp` (archivo FUERA de la lista nominal → consultar al usuario).
  Las reglas de juego no dependen de la caché de visibilidad del jugador
  salvo `Character::sees` **[no verificado: si `sees` de un monstruo hacia
  B usa la caché del avatar actual]**.

## 5. IA de monstruos y NPC: un solo jugador como objetivo

- Sitios: `monster::plan` (`monmove.cpp:511-522`: `Character
  &player_character = get_player_character()`; `monmove.cpp:270-271`
  compara el destino con `get_player_character().pos_abs()`), `npcmove.cpp`
  (29 usos de los accesores), `monster.cpp` (18), `do_turn.cpp:338-357`
  (alarma biónica y despertar solo de `u`), `server_world_step.cpp:76-211`
  (copia de `monmove()`).
- (i) avatar actual.
- (ii) Si `monmove()` corre sin swap, los monstruos planifican contra el
  primario; verificado: `monster::plan` evalúa `player_character`
  (`monmove.cpp:525-529`) y luego `g->all_npcs()` (`monmove.cpp:570`); B
  no está en ninguna de las dos, así que `plan` nunca lo elige como objetivo
  (otras rutas de ataque, p. ej. efectos especiales o un monstruo que entra
  en su casilla, **[no verificadas]**).
- (iii) Afecta a la Etapa 1: con B invisible para la IA, los zombis lo
  ignoran. Cambio: además del grupo 3, que `monster::plan` considere todos
  los avatares (`monmove.cpp`, en la lista nominal), o ejecutar `monmove()`
  una vez con cada avatar como actual (NO: movería a los monstruos N veces).
  Es trabajo de la Task 5.

## 6. Muerte, `cleanup_dead` y fin de partida

- Sitios: `game::is_game_over` (`game.cpp:2816-2880`: solo
  `u.is_dead_state()` y `uquit`); `game::cleanup_dead` (`game.cpp:4007-4040`:
  muertos de monstruos y NPCs; `get_avatar().get_mon_visible()` del avatar
  actual); `Character::die` (`character_health.cpp:473`);
  `do_turn.cpp:116` (`uquit == QUIT_DIED`); `server_world_step.cpp:420`.
- (i) primario (`is_game_over`); avatar actual (`cleanup_dead`).
- (ii) Si B muere: no hay fin de partida ni limpieza; B queda en el registro
  con `is_dead_state()` verdadero, sin cadáver ni drop de objetos
  **[no verificado: qué hace `Character::die` para un `avatar` que no es
  `u`]**. Si muere el PRIMARIO, `is_game_over()` devuelve true y el paso del
  mundo del servidor se detiene para todos (`server_world_step.cpp:420`).
- (iii) Afecta a la Etapa 1. Cambio: el servidor gestiona la muerte de cada
  avatar (detectar `is_dead_state()`, soltar objetos/cadáver, quitar con
  `remove_avatar` o pasar a espectador), y el primario NO debe ser el
  personaje de un jugador mientras `is_game_over()` dependa de él (hoy es el
  marcador de posición, que el servidor mantiene vivo en
  `server_world_step.cpp:411-416`). Recomendación: mantener el placeholder
  como primario-ancla invisible y que TODOS los jugadores sean avatares
  extra.

## 7. `load_npcs` y la carga de NPC alrededor del jugador

- Sitios: `game::load_npcs` (`game.cpp:1120-1230`:
  `overmap_buffer.get_npcs_near_player( radius )`, límites de la burbuja),
  `do_turn.cpp:419-427` (NPC nuevos a `SEEX*2` de `u`), `do_turn.cpp:460`,
  `:500`; `server_world_step.cpp:461`.
- (i) primario (el radio es el de la burbuja, centrada en él).
- (ii) Los NPC del overmap se cargan alrededor de la burbuja, no alrededor
  de B. `perhaps_add_random_npc` y el `rl_dist( u, npc ) > SEEX*2` usan al
  avatar actual o al primario según el sitio.
- (iii) Con el tether de 50 casillas, B siempre está dentro de la burbuja:
  efecto nulo para la Etapa 1. Sin tether haría falta el mismo cambio que el
  grupo 1.

## 8. Procesado de objetos, actividades y propiedad

- Sitios: `Character::process_turn` → `process_items` (`character.cpp:2254`,
  `:2285`); `server_world_step.cpp:479` (`u.update_body()`), `:488-489`
  (`u.activity.do_turn( u )`), `:544` (`u.process_turn()`), `:552-571`
  (temperatura, humedad, moral, energía biónica); `map::process_items`
  (`map.cpp:6288`); propiedad: `vehicle::is_owned_by( const Character & )`
  (`vehicle.cpp:5054-5063`, por facción), `handle_potential_theft( u )`
  (`do_turn.cpp:511`, `game.cpp:7665`, `:7682`).
- (i) `server_world::step()` procesa SOLO al avatar actual (su local `u`).
- (ii) Si nadie llama a `B.process_turn()`, `B.update_body()`,
  `B.activity.do_turn( B )`, etc., B no tiene hambre, no se le curan
  heridas, sus objetos activos no se procesan (comida que no se pudre,
  linterna que no gasta) y sus actividades no avanzan. Los objetos en el
  suelo (`map::process_items`) se procesan una vez por mapa, sin problema.
  La propiedad va por facción: B tiene la facción por defecto del avatar
  **[no verificado: si `faction_manager` asigna "your_followers" a cualquier
  avatar o solo a `u`]**; para los NPC, B es "un jugador" porque
  `is_avatar()` es verdadero para todo `avatar` (`avatar.h:124`).
- (iii) Afecta a la Etapa 1: es exactamente la Task 4 (`process_avatar( B )`
  bajo `swap_avatar( B )` con las llamadas por avatar de `step()`, sin
  repetir las de una vez por mundo: clima, `process_items` del mapa,
  `monmove`, hordas). Usa solo API pública.

### 8.1 PRECAUCIÓN: `heat_activity` y `handle_all_liquid` (heredado de la Task 2)

`liquid_handler::handle_all_liquid( item, radius )` no recibe personaje y
trabaja sobre `get_player_character()` (`handle_liquid.cpp:128`, y todo el
camino `handle_liquid`: `:281`, `:569`, `:614`, `:722`); el respaldo
headless vierte en `get_player_character().pos_bub()`
(`handle_liquid.cpp:128`). `heat_activity_actor::finish` tiene un `Character
&p` pero llama a `handle_all_liquid` directamente (`activity_actor.cpp:11978`,
`:11985`) e ignora `p` para el líquido.

Qué significa para una actividad de B:

1. Si la actividad de B termina DENTRO de `swap_avatar( B )` (que es como
   la Task 4 debe ejecutar `B.activity.do_turn( B )`), el líquido va a B: el
   paso 6 de `--avatars-selftest` lo demuestra (bajo `swap_avatar( B )` el
   agua cae junto a B, a ≥ 6 casillas del primario, y no junto al primario).
2. Si se ejecutara SIN el swap, el líquido de B caería en la casilla del
   primario (y en un solo jugador, el menú de líquidos sería del primario).
3. Lo mismo vale para cualquier otra ruta de `handle_liquid` (crafteo
   `crafting.cpp:791`, `:3034`, `:3103`, carnicería `butchery.cpp:871`,
   `iuse.cpp:7576`): todas suponen que el personaje que actúa es el avatar
   actual.

Regla: **toda acción y actividad de B se ejecuta dentro de
`swap_avatar( B )`**. Arreglo de raíz (fuera de la Etapa 1, cambio de
cabecera): un parámetro `Character &` en `handle_all_liquid`, o hacer que
`heat_activity_actor::finish` pase por `handle_all_or_npc_liquid( p, … )`.

## 9. Mensajes (`Messages`) y `uistate`

- Sitios: `Character::add_msg_if_player` y `add_msg_player_or_npc`
  (`character.cpp:814-822`: van al registro GLOBAL `Messages`;
  `messages.cpp:424`, `messages_impl player_messages`, uno por proceso);
  `Messages::display_messages` (`do_turn.cpp:261`, `game.cpp:2899`);
  `Messages::clear_messages` (`game.cpp:708`); `uistate` global
  (`game.cpp:2275`, `:3959`, `:6114`, …).
- (i) Ni primario ni actual: un único registro y un único `uistate` por
  proceso (compartidos también entre las zonas de `server_zone`).
- (ii) Los mensajes de B y del primario se mezclan en el mismo registro y se
  guardan con la partida del primario; un "You hit the zombie" de B es
  indistinguible de uno del primario. `uistate` (filtros, última opción de
  menú, distracciones) es uno para todos.
- (iii) Afecta a la Etapa 1 en la presentación (el cliente de cada jugador
  debe recibir sus mensajes). Cambio sin tocar el motor: el servidor lee
  `Messages::recent_messages` justo después de procesar a cada avatar (bajo
  su swap) y los atribuye a ese avatar; los mensajes que genera el mundo
  (`monmove`) son de "todos". Cambio con motor (más adelante): un sumidero de
  mensajes por avatar. `uistate`: no afecta a las reglas en headless
  (sin menús); ignorarlo en la Etapa 1.

## 10. Guardado y carga (`game_io.cpp`)

- Sitios: `game_io.cpp:251` (prefijo de archivos con `u.get_save_id()`),
  `:352-477` (carga: `u = avatar()`, mapa de memoria, diario, `update_map(
  u )`, ID), `:625-694` (guardar memoria de mapa, diario, logros con
  `u.name`), `:765-769` (`.pt`, `add_save`), `:921-928`.
- (i) primario.
- (ii) `game::save()` solo guarda al primario; B se pierde al reiniciar.
- (iii) Afecta a la Etapa 1 (persistencia de cuentas): es la Task 6, que
  usará `avatar::serialize/deserialize` públicas desde el servidor y
  `add_avatar` al cargar (decidido en el ledger, ítems de la Task 1).

## 11. Otros sitios menores

- `scent` (`do_turn.cpp:661-665`, `server_world_step.cpp`): un solo rastro
  de olor, el del avatar actual. Etapa 1: B no deja olor → los zombis que
  siguen olor no lo rastrean. Cambio: llamar a `scent.set( B.pos_bub(), … )`
  en el procesado por avatar (Task 4, sin motor).
- `sounds::process_sound_markers( &u )` (`server_world_step.cpp`): los
  sonidos que oye el jugador se consumen para el actual. B no "oye" (solo
  afecta a la presentación y a despertarse). **[no verificado: si
  `Character::wake_up` por ruido depende de esto]**.
- `game::cleanup_dead` usa `get_avatar().get_mon_visible()`: con swap vivo
  limpia la lista de B, no la del primario (inocuo: se recalcula en
  `mon_info_update`).
- Logros, estadísticas y eventos (`cata_event_dispatch::avatar_moves`,
  `get_achievements()`): uno por proceso, atribuidos al primario
  **[no verificado]**.

## Resumen para las Tasks 4-7

| # | Grupo | Afecta a Etapa 1 | Cambio | Dónde |
|---|---|---|---|---|
| 0 | Miembro `u` vs. accesores | sí (regla) | ejecutar todo lo de B bajo `swap_avatar( B )` y solo por funciones que lean el avatar actual o lo reciban | servidor |
| 1 | Burbuja en el primario | contenido por el tether | no llamar a `update_map` para B; tether ≤ 50 casillas | servidor |
| 2 | Movimiento contra `u` | sí | camino de movimiento por personaje | servidor / `game.cpp` |
| 3 | Búsqueda de criaturas | sí | `creature_at`, `critter_by_id`, `shared_from`, `Creature_range` | `creature_tracker.cpp` (T5), `game.cpp` |
| 4 | Visión y luz | presentación | visión por avatar bajo swap; luz de todos | servidor; `lightmap.cpp` (consultar) |
| 5 | IA contra un jugador | sí | `monster::plan` con todos los avatares | `monmove.cpp` (T5) |
| 6 | Muerte y fin de partida | sí | muerte por avatar en el servidor; primario = ancla | servidor |
| 7 | `load_npcs` | no (tether) | — | — |
| 8 | Procesado por avatar | sí | `process_avatar( B )` bajo swap | servidor (T4) |
| 9 | Mensajes / `uistate` | presentación | atribuir mensajes tras cada avatar | servidor |
| 10 | Guardado | sí | persistir extras con `serialize` | servidor (T6) |
