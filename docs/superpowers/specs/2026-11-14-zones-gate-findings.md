# Informe del gate de la entrega 1: varias zonas en el servidor sin ventana

Fecha: 2026-11-15. Rama `zones-delivery-1`. Plan: `docs/superpowers/plans/2026-11-14-delivery1-zones-gate.md`.
Diseño: `docs/superpowers/specs/2026-11-14-shared-world-zones-accounts-design.md`.

Este informe decide cómo se diseñan las entregas 2 y 3. Cada número sale de una salida real capturada en
esta tarea (líneas `[zones-selftest]`, `[zones-measure]` y `RESULT:`). Lo que no se pudo medir aparece como
**no ejecutado** o **no verificado**, con la causa. Las estimaciones van marcadas como tales.

## 0. Resumen ejecutivo

- **Veredicto del gate: PASS** (`--zones-selftest`, `--headless-selftest` y `--world-selftest` en `RESULT: PASS`,
  `exit=0`). Las comprobaciones B1-B4 del plan (dos `game` en un proceso, reloj
  único, mundo compartido, guardado y recarga de dos zonas) pasan.
- **La memoria no es el límite.** Cada zona extra cuesta unos 35 MB de working set (826 MB con 1 zona,
  931 MB con 4). La rampa llegó a 4 zonas sin acercarse al tope de 5500 MB.
- **El tiempo por turno cabe de sobra en 1 s**, aunque el coste no crece de forma lineal: con zonas limpias,
  `step_all()` tarda de media 2,6 ms con 1 zona, 37 ms con 2, 52 ms con 3 y 60 ms con 4. Con 300 monstruos
  por zona, 35 ms con 1 zona y 86 ms con 2.
- **El guardado es lo caro y bloquea el bucle:** `save_all` tarda 1,4 s con 1 zona, 4,8 s con 2, 6,4 s con 3 y
  8,1 s con 4. Durante ese tiempo no hay turnos.
- **Solape:** con monstruos no hubo ningún duplicado a 140, 120, 90 ni 60 tiles, ni después de guardar. **Con
  un NPC sí:** un NPC dentro de la franja quedó activo **en las dos zonas a la vez** (el mismo objeto, el mismo
  `character_id`) durante los 30 turnos, después de guardar y después de destruir la zona B. Esto **contradice
  la regla del diseño** ("ninguna criatura puede ser simulada por dos zonas"): con el motor tal cual, dos zonas
  que solapan simulan dos veces al mismo NPC.
- **Sonidos:** con dos o más zonas se pierde todo sonido producido después de `process_sounds()`, también en
  la zona 0. En la medición se descartaron 2852 eventos de sonido en 960 fronteras de zona. Arreglarlo exige
  cambiar el motor (`sounds.cpp`).

## 1. Resultado del gate por paso

Una ejecución de cada autotest con el binario final y un `--user-dir` nuevo (`./z5s_dir/`, `./z5h_dir/`,
`./z5w_dir/`, borrados después).

**`--zones-selftest` (gate multi-zona): `RESULT: PASS`, `exit=0`; `debug.log` sin ningún ERROR.**

| Paso | Qué comprueba | Resultado |
|---|---|---|
| 1 | arranque + zona 0 registrada | PASS (`zones=1`) |
| 2 | crear la zona B a 480 tiles sin perder el mundo activo | PASS (`world_generator_same_object=yes`) |
| 3 | `zone_scope` cambia `g` y lo restaura, también con excepción | PASS |
| 4 | destruir y recrear B: el zombi vuelve exactamente una vez | PASS (`type=mon_zombie monsters_at_pos=1`, 29/29 monstruos de B) |
| 5 | reloj único: 60 `step_all()` = +60 turnos, B procesada en cada llamada | PASS |
| 6 | `step()` sobre la zona 0 sola: +60, B no procesada | PASS |
| 7 | independencia de zombis entre zonas | PASS (`cross_found=0/0`) |
| 7b | aislamiento de sonido entre zonas | PASS (`boundaries=242 sound_events_dropped=292`) |
| 8 | IDs únicos y contadores persistidos por encima | PASS |
| 9 | mundo compartido: terreno escrito en una zona visible desde la otra vía MAPBUFFER | PASS |
| 10 | clima `copy_anchor` | PASS |
| 10b | repetición de los efectos del cambio de clima en B | PASS (transparencia 0.038333 → 0.065167) |
| 11a | zona perdida al recargar (fallo forzado) | PASS |
| 11a-2 | zona perdida por la comprobación posterior a la carga | PASS |
| 11 | guardado con dos zonas | PASS (47 criaturas de B, NPC, entidad con nombre) |
| recarga (hijo) | todo vuelve desde disco, cada marcador una vez | PASS (`reload OK turn=5212986 zones=2 markers=2`) |

**Cobertura del vehículo (línea del paso 11): CUBIERTA en esta ejecución**: `vehicle: covered, still boarded after
save (in_vehicle=yes seat=yes passenger_is_avatar=yes vehicle_in_cache=yes)`. Depende del mundo generado: en
una ejecución del Task 4 salió `NOT COVERED: add_vehicle( car ) devolvió nulo`. El reembarque tras la recarga en
el proceso hijo no se comprueba.

**Paso 4 y Ruling 7:** el zombi del paso 4 ejecuta ahora `try_upgrade( false )` antes de `destroy()`, igual que el
paso 11, y la comprobación espera el tipo resultante (sigue fallando si el zombi se pierde o se duplica). En esta
ejecución el zombi no evolucionó (`type=mon_zombie`), así que la corrección **no se vio actuar**. Lo que la
justifica es que `try_upgrade()` itera hasta que el siguiente día de mejora queda en el futuro
(monster.cpp:488-492), así que el `on_load()` posterior no puede volver a cambiarlo el mismo día.

**Regresiones del Paso 1:**

- `--headless-selftest`: `RESULT: PASS`, `exit=0` (pasos 1-5 y recarga: `reload OK turn=5216400 avatar_in_map=yes`,
  marcador `t_metal_floor` + `mon_zombie`).
- `--world-selftest`: `RESULT: PASS`, `exit=0` (pasos 1-5: `turn_delta=60`, zombi de distancia 8 a 1,
  `steps=120`).

## 2. Medidas (`--zones-measure`)

Una sola ejecución: `./build-client/src/cataclysm-server.exe --zones-measure --user-dir ./z5_dir/` → `exit=0`,
`[zones-measure] RESULT: done zones_measured=4 ramp_aborted=no`. Mundo nuevo `ZonesMeasure`, ancla en
(2742,3702,0). El arranque del motor tardó 127 492 ms. Las zonas de la rampa se colocan a +480 tiles en x, en y
y en ambas desde el ancla, así que no solapan. La memoria se lee con `GetProcessMemoryInfo` (working set,
pico del working set y memoria privada comprometida). Los tiempos se miden con `steady_clock` y cuentan solo la
llamada medida. Antes de cada `step_all()` se cura a todos los avatares y sus moves se ponen a 0, fuera del
tiempo medido.

### 2.1 Memoria por número de zonas

| Zonas | Working set (MB) | Pico WS (MB) | Comprometida (MB) | Δ WS por zona |
|---|---|---|---|---|
| antes de arrancar | 19,18 | 19,18 | 9,95 | — |
| 1 (tras arrancar) | 825,82 | 848,52 | 957,05 | — |
| 2 | 860,88 | 884,43 | 1013,34 | +35,1 |
| 3 | 896,97 | 919,84 | 1069,49 | +36,1 |
| 4 | 930,61 | 953,12 | 1121,66 | +33,6 |
| 1 + 300 monstruos | 866,63 | 957,80 | 998,23 | — |
| 2 + 300 monstruos en cada una | 890,45 | 957,80 | 1040,31 | — |

- **Hasta cuántas zonas se midió:** 4, el máximo que pide el plan. La rampa **no se detuvo**: el working set
  máximo fue de 930,61 MB, lejos del límite de 5500 MB (Ruling 1). Pico de todo el proceso: 957,80 MB.
- Al destruir zonas se devuelve parte de la memoria: el working set baja unos 20-26 MB por zona destruida
  (de 930,71 MB con 4 zonas a 865,26 MB con 1).
- 300 monstruos ocupan poco: unos 1,4 MB en la zona 0 (865,26 → 866,63 MB).

### 2.2 Tiempo de `step_all()` (60 turnos por medida)

| Zonas | Monstruos | Media (ms) | Máximo (ms) | Monstruos antes → después |
|---|---|---|---|---|
| 1 | ninguno | 2,57 | 5,48 | 0 → 0 |
| 2 | ninguno | 37,06 | 49,71 | 0 → 0 |
| 3 | ninguno | 52,48 | 105,83 | 0 → 0 |
| 4 | ninguno | 60,44 | 81,58 | 0 → 0 |
| 1 | 300 | 35,39 | 148,96 | 300 → 300 |
| 2 | 300 + 300 | 86,00 | 129,53 | 600 → 600 |

Con 3 y 4 zonas no se midió con cientos de monstruos: el Ruling 1 lo limita a 1 y 2 zonas.
`false_returns=0` en todas las medidas: ninguna zona llegó a game over.

**Observación sin explicar:** pasar de 1 a 2 zonas limpias multiplica el tiempo por 14 (de 2,6 a 37 ms),
mientras que la 3.ª y la 4.ª zona solo añaden 15 y 8 ms. Con una zona, `step_all()` no corta los sonidos ni
copia el clima, pero eso no basta para explicar 35 ms. La causa **no se midió**: no hay un perfil por
zona ni por fase. Aun así queda muy por debajo del presupuesto de 800 ms del diseño.

### 2.3 Crear, destruir y guardar

| Operación | Zonas | Tiempo (ms) | Notas |
|---|---|---|---|
| `create` | 1→2 | 2361,99 | zona nueva, área sin generar; 7 monstruos al crearla |
| `create` | 2→3 | 2067,20 | 21 monstruos al crearla |
| `create` | 3→4 | 1891,00 | 3 monstruos al crearla |
| `create` | 1→2 | 3347,92 | segunda vez sobre un área ya generada (+480 x) |
| `create` (solape) | 1→2 | 4222,88 / 1216,42 / 1285,76 / 1013,34 / 1170,46 | a 140 / 120 / 90 / 60 / 60 (NPC) tiles |
| `destroy` | 4→3, 3→2, 2→1 | 6,41 / 7,56 / 8,43 | zonas limpias |
| `destroy` | 2→1 | 21,89 | zona con 300 monstruos |
| `destroy` (solape) | 2→1 | 8,46 / 10,41 / 11,36 / 7,90 / 7,15 | |
| `save_all` | 4 | 8077,82 | limpias, `disk_ok=yes lost_zones=0` |
| `save_all` | 3 | 6443,50 | limpias |
| `save_all` | 2 | 4842,89 | limpias |
| `save_all` | 1 | 1419,38 | equivale a `game::save()` |
| `save_all` | 2 | 4343,89 | 300 + 300 monstruos |
| `save_all` (solape) | 2 | 5011,65 / 2915,38 / 2891,57 | a 90 / 60 / 60 (NPC) tiles |

- **Coste del guardado por zona extra: entre 1,6 y 3,4 s** en estas medidas (1,42 → 4,84 → 6,44 → 8,08 s). Es
  el coste estructural que anticipó el revisor del Task 4: cada zona extra aparca su burbuja, la recarga desde
  disco (11×11×21 submapas, `actualize`, búsquedas de hordas, caché del mapa y regeneración de los quads
  uniformes) y recupera sus monstruos. Es del orden de un `create()` por zona en cada guardado. Con zonas
  solapadas, el guardado cuesta menos (2,9 s a 60 tiles), seguramente porque los quads dentro de la burbuja de
  la zona 0 no se liberan y B los recarga de memoria. Esta causa es una inferencia, **no está verificada**.
- `destroy` es barato (6-22 ms) porque no guarda en disco: deja los submapas en MAPBUFFER y los monstruos en
  las hordas.
- `create` cuesta 1-4 s, más cuando genera terreno nuevo o una ciudad con muchos monstruos (la zona a 140 tiles
  nació con 218).

## 3. Experimento de solape

Misma ejecución. Zona B con su avatar a 140, 120, 90 y 60 tiles al este del avatar de la zona 0. Las distancias
reales coincidieron con las pedidas (`avatar_dx` = 140/120/90/60, `avatar_dy=0`). La franja es la intersección
de las dos burbujas. Antes de cada prueba se vacían los monstruos de la zona 0. Después se colocan 12 zombis
en la franja desde cada zona y se ejecutan 30 `step_all()`. En cada turno se cuentan las criaturas presentes en
las dos zonas a la vez: misma posición absoluta (`same_pos`), mismo objeto `monster`/`npc` en los dos
trackers (`same_object`) y mismo `character_id` de NPC (`same_npc_id`). Al final se compara terreno y mueble de
cada casilla de la franja leída desde los dos mapas. A 90 y 60 tiles se hace además `save_all` y se vuelve a
contar. Por último hay una prueba aparte a 60 tiles con un NPC en la franja.

| Distancia | Franja (tiles) | Monstruos zona 0 / B al crear | En la franja 0 / B (t0 → t30) | Turnos con duplicados | Máx. same_pos / same_object / same_npc_id | Terreno distinto | Tras `save_all` |
|---|---|---|---|---|---|---|---|
| 140 | 0×0 (no solapan) | 0 / 218 | 0 / 0 → 0 / 0 | 0 de 30 | 0 / 0 / 0 | 0/0 | no se guardó |
| 120 | 12×132 | 12 / 190 | 12 / 12 → 6 / 11 | 0 de 30 | 0 / 0 / 0 | 0/1584 | no se guardó |
| 90 | 36×132 | 12 / 184 | 12 / 23 → 4 / 7 | 0 de 30 | 0 / 0 / 0 | 0/4752 | 0 / 0 / 0; zona 0 sigue con 12, B con 183 |
| 60 | 72×132 | 12 / 125 | 12 / 19 → 12 / 31 | 0 de 30 | 0 / 0 / 0 | 0/9504 | 0 / 0 / 0; zona 0 sigue con 12, B con 125 |
| 60 + NPC | 72×132 | 0 / 0 (vaciadas) + 1 NPC | NPC en las dos | **30 de 30** | **1 / 1 / 1** | 0/9504 | **1 / 1 / 1** |

Líneas clave:

```
[zones-measure] overlap dist=60 npc_run npc_added_to_zone0=13 zone0_has_it=1
[zones-measure] overlap dist=60 npc_run create_ms=1170.46 ... t0: zone0 monsters=0 npcs=1 in_strip=1 | zoneB monsters=0 npcs=1 in_strip=1 | same_pos=1 same_object=1 same_npc_id=1
[zones-measure] overlap dist=60 npc_run after_turns=30 turns_with_dups=30 max: same_pos=1 same_object=1 same_npc_id=1 ... npc_in_zone0=1
[zones-measure] overlap dist=60 npc_run after_save_all ms=2891.57 disk_ok=yes lost_zones=0 | same_pos=1 same_object=1 same_npc_id=1
[zones-measure] overlap dist=60 npc_run destroy_ms=7.15 destroyed=yes ... npc_in_zone0_after_destroy=1
```

**Qué significa:**

1. **Terreno:** sin ninguna inconsistencia (0 de 25 344 casillas comparadas en las cuatro pruebas con franja). Las dos zonas leen los
   mismos objetos submapa de MAPBUFFER. Es lo esperado.
2. **Monstruos:** ningún duplicado ni apilamiento en 90 turnos de franja ni después de dos `save_all`. Pero la
   muestra es pequeña (12 + 12 zombis por franja), y los zombis de la zona 0 estaban **vivos**, no en las
   hordas, así que no se ejercitaron los caminos que mueven criaturas de una zona a otra (ver 3.1). Que no
   aparecieran duplicados **no demuestra** que no los haya.
3. **NPC: duplicado confirmado.** `load_npcs()` de la zona B activa al NPC del `overmap_buffer` porque solo
   comprueba el tracker de B. El mismo `shared_ptr<npc>` queda en los dos trackers y **las dos zonas lo procesan
   en cada turno**. No hubo caída en 30 turnos ni en el guardado ni en la destrucción, pero el NPC actúa dos
   veces por turno (no se midió su velocidad efectiva). Además, `destroy(B)` le llamó `on_unload()` mientras
   seguía activo en la zona 0, que lo conservó.
4. **Errores en `debug.log` durante la medición:** tres. Todos con hora 03:36:48, dentro de la prueba a 140
   tiles (sin solape), en una zona B que nació con 218 monstruos: dos `server_world:monmove: zombie can't move
   to its location! ... field stone half-wall` y uno `magic_spell_effect.cpp:1386 spawn_summoned_monster:
   failed to place monster`. El tercero lo atribuyó la herramienta a la prueba del NPC porque el registro
   agrupa repeticiones y escribe la última línea más tarde. Su hora indica que pertenece a la prueba de 140
   tiles. Ninguno ocurrió en las pruebas con solape. No hubo caídas.

### 3.1 Hallazgos de solape heredados de las revisiones: medidos y no verificados

| Hallazgo | Estado |
|---|---|
| `load_npcs()` y el spawn de hordas deduplican solo contra el tracker del `game` actual: dos zonas solapadas activan el mismo NPC | **MEDIDO, confirmado** (prueba NPC a 60 tiles: same_object=1 durante 30/30 turnos, tras `save_all` y tras `destroy`) |
| `restore_bubble_monsters` (aparcar y recargar en `save_all`) mete en B toda entidad de horda de los submapas de B, sea de la zona que sea | **No reproducido** en las pruebas a 90 y 60 tiles con guardado: 0 duplicados y la zona 0 conservó sus 12 monstruos. Allí no había entidades de horda de la zona 0 en la franja, así que el mecanismo sigue siendo posible: **no verificado** |
| `place_critter_around` solo mira el tracker de B, así que puede apilar criaturas de dos zonas en una casilla | **No observado** (same_pos=0 en 90 turnos con 24 zombis por franja); **no verificado** como imposible |
| Los quads dentro de la burbuja de la zona 0 no se liberan al guardar y B los recarga de memoria | **No verificado** directamente; es coherente con que `save_all` cueste menos con solape (2,9 s a 60 tiles frente a 4,8 s sin solape) |
| Una tercera zona C que solape con B mueve criaturas entre B y C por las hordas (el total del mundo se conserva, el de cada zona no) | **No ejecutado** (la medición no crea tres zonas solapadas) |
| `npc::is_active()` mira el tracker del `g` actual: la zona A puede tratar como inactivo a un NPC vivo en B y llamar a `travel_overmap()` | **No verificado** (el NPC de la prueba estaba activo en las dos zonas, no en una sola) |
| `move_hordes`: la zona 0 va siempre primero, así que las entidades de horda dentro del área de B nunca se colocan en B (efecto persistente) | **No verificado** (no se midió el movimiento de hordas) |
| Al reiniciar, la carga de la zona 0 puede llevarse criaturas de B en el solape | **No ejecutado** (la medición no recarga en un proceso hijo) |

## 4. Política de IDs (Ruling 2) y compatibilidad con reinicio

- **Mecanismo elegido (Task 3): los contadores viajan con `g`.** Hay una única secuencia de
  `next_npc_id`/`next_mission_id`/`next_item_uid` para todo el proceso. En cada cambio de zona
  (`zone_scope`, `step_all`, `create`, `destroy`, `release_all`) se leen los contadores del juego que sale y se
  dan sin cambios al que entra (`unserialize_master` con solo esas tres claves). No hay rangos ni huecos, ni
  límite de zonas, y cubre también los IDs que reparte el motor por su cuenta.
- **Reinicio:** fuera de un `zone_scope`, `g` es la zona 0, así que `master.gsav` guarda los contadores
  compartidos, que están por encima de todo ID repartido. Para lo que se escribe fuera de `master.gsav` (los
  archivos de avatar de zona), la recarga llama a `raise_ids` con el máximo leído + 1 **antes** de crear zonas
  (Task 4). El autotest lo comprueba sin vacuidad: contadores subidos +1000/+1000/+1000000 tras escribir
  `master.gsav`, y el sabotaje que quita `raise_ids` falla.
- **Obligación para la entrega 2:** el escaneo de todos los archivos de personaje en el arranque y el
  `raise_ids` correspondiente deben ser obligatorios. Es lo que protege el Ruling 2 sea cual sea el orden de
  escritura.

## 5. Política de clima

- **`copy_anchor` (por defecto):** la zona 0 calcula el clima y, en `step_all()`, cada otra zona recibe antes y
  después de su turno el clima de nivel mundo del ancla: tipo, temperatura, viento, rayos, `weather_precise`,
  forzados y `nextweather`. No se copian `temperature_cache` ni `snow_depth_map`, que son por posición.
- **Repetición de efectos secundarios (arreglo del Task 3):** como B recibe siempre un `nextweather` futuro, su
  `update_weather()` no entraba nunca en la rama del cambio de clima. Ahora, si cambia `sight_penalty`, se
  ensucian los cachés de transparencia y visión de B. Si cambia el tipo de clima, se ejecuta
  `effect_on_conditions::process_reactivate()`. Comprobado en el paso 10b del autotest con el efecto real en la
  transparencia; la parte de EOC solo comprueba que se llamó.
- `per_zone` existe solo para medir (el autotest demuestra que sin la política el clima diverge).

## 6. Qué es por zona y qué es compartido

| Por instancia de `game` (por zona) | Global (compartido por todas las zonas) |
|---|---|
| `map` (burbuja de realidad, cachés, lista de vehículos) | `MAPBUFFER` (submapas) |
| avatar | `overmap_buffer` (overmaps, hordas, NPC inactivos, NPC activos como `shared_ptr`) |
| creature tracker (monstruos y NPC activos) | `calendar::turn` |
| olor | buffers de `sounds::` (`recent_sounds`, `sounds_since_last_turn`, `sound_markers`, en coordenadas de burbuja) |
| clima (`weather_manager`) | cola de explosiones `_explosions` (posiciones absolutas, puntero `source`) |
| facciones (`faction_manager`) | `world_generator` (`game::game()` lo reemplaza: TRAMPA 1, resuelta en `create`) |
| variables globales de EOC (`global_variables_instance`) | datos estáticos cargados (JSON, mods) |
| `unique_npcs` | |
| eventos temporizados | |
| misiones (registro por instancia; `world_missions` se recorren en cada zona) | |
| `event_bus`, estadísticas, logros, mensajes | |
| contadores de ID (copias obsoletas en los juegos aparcados; los auténticos viajan con `g`) | |

**Estado global oculto encontrado** (por qué importa):

1. `world_generator`, sustituido por `game::game()` (Task 1, resuelto).
2. `MAPBUFFER.save()` libera todo submapa fuera de la burbuja del `g` **actual** (Task 4). Cualquier
   `game::save()` con zonas vivas deja punteros colgantes y pierde criaturas. Resuelto con `save_all`, que obliga
   a que todo guardado pase por él con `g` = zona 0.
3. Buffers de `sounds::`: archivo-estáticos y en coordenadas de burbuja, filtran sonidos fantasma entre zonas
   (Task 3, cortados en cada frontera; ver sección 7).
4. Cola global de explosiones (Task 2/3): **no tratada ni ejercitada**.
5. `map::~map` puede llamar a `g->load_npcs()` (Task 1, desactivado antes de liberar una zona).
6. `npc::is_active()`, `load_npcs()` y el spawn de hordas consultan el tracker del `g` actual (base del
   duplicado de NPC de la sección 3).
7. `monster::on_load()` llama a `try_upgrade()`: el tipo de un monstruo puede cambiar en cualquier recarga
   (Task 4; ver sección 9).
8. `avatar::create` escribe una plantilla "Last Character" en cada creación de zona, y cada `create` construye y
   tira un `worldfactory`/`mod_manager` que reescanea los directorios de mods (Task 1, coste de rendimiento).

## 7. Sonidos: pérdida confirmada

En cuanto existen dos zonas, `step_all()` vacía los buffers globales de `sounds::` antes de cada zona. Si no se
vaciaran, la zona siguiente oiría en sus coordenadas de burbuja los sonidos de otra zona: el sabotaje S3 del
Task 3 lo demostró con `wandf=150`. Consecuencia: **todo sonido producido después de `process_sounds()` se
descarta, también en la zona 0.** Eso incluye `monmove()` (ataques de monstruos, acciones de NPC, disparos),
`u.process_turn()` y lo emitido entre llamadas a `step_all()`. En la práctica, monstruos y NPC dejan de
reaccionar a la mayor parte del ruido de combate. Medido aquí: `boundaries=960 with_sounds=277
sound_events_dropped=2852` (el contador solo ve `recent_sounds`, así que se queda corto). Hacerlo bien exige
buffers por zona, es decir, **cambiar el motor en `sounds.cpp`**.

## 8. Explosiones, facciones, EOC y `unique_npcs`

- **Explosiones:** la cola `_explosions` es global. Una explosión encolada por la zona A después de su
  `process_explosions()` estalla durante el turno de B, puede cargar un mapa temporal que solape submapas vivos
  de A, y su puntero `source` puede ser de otra zona. **No tratada y no ejercitada.**
- **Facciones, variables globales de EOC y `unique_npcs`:** son copias por zona y solo se guarda la de la zona 0.
  Una zona nueva copia las facciones del ancla al crearse y arranca con las variables globales de EOC vacías.
  En 182 turnos no divergieron (Task 3), pero nada impide que lo hagan. Compartir las facciones apuntando al
  ancla **no es seguro**: los NPC guardan `faction*` hacia el mapa de facciones de su propio `game`, y la
  asignación de `std::map` reutiliza nodos, así que un NPC podría acabar apuntando a otra facción.
- **Misiones:** `mission::process_all` recorre todas las `world_missions` en cada zona y `is_complete()` juzga
  con el avatar de esa zona. Como la zona 0 va primero, su avatar puede completar misiones de B y quedarse la
  recompensa. Hay que filtrar por `player_id`.
- **Otros duplicados por zona:** `process_mongroups` decae dos veces para overmaps que eligen dos zonas,
  `perhaps_add_random_npc` escala con el número de zonas y `move_nemesis` corre una vez por zona.

## 9. Costes de comportamiento de cada guardado (con varias zonas)

Cada `save_all` aparca y recarga la burbuja de cada zona extra. Consecuencias:

- Un avatar de zona **montado se desmonta y no se vuelve a montar** (la montura queda como monstruo libre).
- Al desembarcar se **pierde el control del vehículo**: un vehículo en marcha seguiría sin conductor tras un
  autoguardado. El avatar solo se reembarca si hay una parte BOARDABLE.
- Agarres y actividades que guardan `item_location` en el mapa de B **no se tratan**.
- Vehículos con `tracking_on` en una zona extra: el overmap guarda un puntero a un vehículo que
  `MAPBUFFER.save()` libera. **No verificado ni ejercitado.**
- **`try_upgrade`:** como `on_load()` ejecuta `try_upgrade()`, los monstruos recargados pueden evolucionar en
  cada guardado o recreación. Hacía intermitente el paso 4 del autotest (Ruling 7, corregido en esta tarea:
  el test ejecuta `try_upgrade` sobre el zombi antes de `destroy` y espera el tipo resultante).
- Hay `debugmsg` del motor vistos en algunas ejecuciones: `vehicle::remove_part ... out of map bounds` en el
  mapgen de vehículos (1 de 5 ejecuciones en el Task 3, no repetido aquí) y `monmove: zombie can't move to its
  location` (Task 4, y 2 veces en esta medición, en una zona sin solape). Ninguno es fatal con `test_mode`.
  Su relación con las zonas **no está verificada**.

**No persistido por zona extra:** facciones, variables globales de EOC, `unique_npcs`, EOC en cola, estadísticas y
mensajes. Los avatares de zona **solo los guarda el autotest**: el servidor real no los guarda todavía
(entrega 2).

## 10. Máximo recomendado de zonas simultáneas

- **Por memoria:** unos 35 MB por zona extra. Con 4,4 GB libres en esta máquina, la memoria permitiría decenas
  de zonas. Esto es una extrapolación lineal de 4 puntos, **no medida** más allá de 4 zonas.
- **Por tiempo de turno:** 60 ms con 4 zonas limpias y 86 ms con 2 zonas con 300 monstruos cada una. El
  presupuesto de 800 ms deja margen para las 8 zonas que permite `--players 8` (extrapolación, no medida).
- **Por guardado (el límite real):** 8,1 s con 4 zonas. Extrapolando 1,6-3,4 s por zona extra, 8 zonas
  tardarían unos 15-25 s por guardado (estimación, no medida), y todo ese tiempo el mundo está parado.
- **Recomendación: un máximo de 8 zonas simultáneas** (igual a `--players`), y **4 como valor por defecto
  verificado**. El límite lo fija el tiempo de guardado, no la memoria.

## 11. Recomendaciones para las entregas 2 y 3

**(a) Franja de solape (120 a 132 tiles).** Lo medido obliga a descartar "tolerar el solape sin más". Con el
motor tal cual, cualquier NPC dentro de la franja queda activo en las dos zonas: el mismo objeto se procesa dos
veces por turno y se descarga desde una zona mientras sigue vivo en la otra. Los monstruos no se duplicaron en
la muestra, pero hay al menos cinco caminos conocidos (hordas, `place_critter_around`, `move_hordes`, recarga al
reiniciar, tercera zona) que no se pudieron descartar. Mecanismo recomendado: **no permitir nunca dos burbujas
solapadas.** Cuando dos grupos se acercan a menos de 132 tiles (más un margen de histéresis), **se fusionan**
en una sola zona con un centrado que sacrifica visión trasera. Si los avatares no caben en 132 tiles, la zona
sigue al grupo y el avatar que sale del borde provoca la división, que solo ocurre a ≥ 144 tiles (un submapa de
margen). Así la franja de 120-132 tiles se resuelve como una zona con centrado compartido, no como dos zonas.
Tolerar el solape con propiedad exclusiva de las criaturas de la franja también es posible, pero exige filtrar
`load_npcs`, el spawn de hordas, `restore_bubble_monsters`, `place_critter_around` y `npc::is_active` por zona
propietaria, y varios de esos están en el motor (ver (e)). Si se elige ese camino, la prueba propia de la franja
tiene que cubrir NPC y entidades de horda, no solo monstruos vivos.

**(b) ¿Hace falta un cambio mayor en "una burbuja por grupo" de la entrega 3?** No para la memoria ni para el
tiempo de turno, que sobran. **Sí para el guardado.** Cada guardado recarga la burbuja de cada zona extra (1,6-
3,4 s por zona) y además desmonta avatares, les quita el control del vehículo y no trata agarres ni actividades.
Con jugadores reales eso se nota en cada autoguardado. La fusión y la división también costarán lo que un
`create` + `destroy` (1-4 s). El diseño debe asumir que fusión, división y guardado son pausas de varios
segundos visibles para todos, o invertir en el cambio de motor de `mapbuffer::save()` (ver (e)).

**(c) Sonidos.** Hay que decidir explícitamente entre dos opciones. **Aceptar la pérdida:** con dos o más zonas,
los monstruos y NPC no oyen la mayor parte del combate, también en la zona 0, y la jugabilidad co-op cambia de
forma perceptible (sigilo y llamada de hordas). **Cambiar el motor:** buffers de sonido por zona en `sounds.cpp`,
guardados y restaurados por `zone_scope`. Mi recomendación es cambiar el motor antes de la entrega 3. Es un
cambio acotado a un archivo y sin él la experiencia con dos grupos separados es peor que con uno.

**(d) Programación del guardado.** Con 4,8 s para 2 zonas y 8,1 s para 4, el autoguardado no puede ir en cada
turno ni de forma frecuente. Recomendaciones: autoguardado por tiempo real, no por turno (el valor actual de 10
minutos es razonable); hacerlo siempre entre pasos con un aviso previo a los clientes; no acumular turnos
atrasados después (ya lo dice el diseño); guardar también al fusionar o dividir solo si es imprescindible. Los
personajes (entrega 2) se escriben antes de `g->save()` dentro del mismo `save_all`, con escritura atómica. Si
la pausa resulta inaceptable, la solución es el cambio de motor de (e).

**(e) Cambios de motor que quitarían cada limitación** (para sopesar; ninguno se hizo):

| Limitación | Cambio de motor |
|---|---|
| Guardado caro y destructivo (recarga de burbujas, desmontar, vehículo sin control, `item_location`) | `mapbuffer::save()` con un conjunto de burbujas protegidas (no liberar los quads de ninguna zona viva), y guardado de los monstruos activos de cada zona sin despawn. Quitaría el aparcado y la recarga |
| Pérdida de sonidos | buffers de `sounds::` por zona (`sounds.cpp`), intercambiados en `zone_scope` |
| NPC activo en dos zonas; criaturas que pasan entre zonas por las hordas | `load_npcs()`, `overmapbuffer::spawn_monster`, `place_critter_around` y `npc::is_active()` con noción de zona propietaria (o un registro global de "criatura activa en zona N") |
| Explosiones entre zonas | cola de explosiones por `game` (o vaciarla en cada frontera, procesándola en su zona) |
| Facciones, EOC globales y `unique_npcs` divergentes y no guardados | moverlos a estado de mundo (fuera de `game`) o un gestor compartido con punteros estables |
| Misiones completadas por el avatar equivocado | `mission::process_all` filtrando por `player_id` |
| `move_hordes`, `process_mongroups`, `overmap_npc_move` y `perhaps_add_random_npc` por zona | pasarlos al reloj de mundo (una vez por turno) y que cada zona solo materialice |
| `step_all` depende de un flag local porque `game.h` solo hace amigo a `server_world::step()` | amistad o función compartida en `game.h` (recompila unos 500 objetos) |
| `try_upgrade` en `on_load()` | aceptable como comportamiento del motor; solo afecta a los tests |
| Coste fijo de `create` (`worldfactory`/`mod_manager` nuevos, plantilla "Last Character") | un constructor de `game` que no reemplace `world_generator` |

## 12. Lo que contradice el diseño (sin suavizar)

1. **"Ninguna criatura puede ser simulada por dos zonas"** no se cumple si las zonas solapan: medido con un NPC
   (30 de 30 turnos en las dos zonas). El motor no lo impide.
2. **"Fusión y división son costosas y raras"** es cierto, pero el **guardado** es igual de costoso y no es raro:
   8,1 s con 4 zonas, en cada autoguardado. Además tiene efectos de jugabilidad (montura, vehículo).
3. **Hipótesis de memoria del diseño** ("cada zona carga 132×132, el Paso 1 usa ~840 MB"): la memoria por zona
   extra es pequeña (~35 MB). El riesgo 3 del diseño queda descartado como límite y el límite pasa a ser el
   tiempo de guardado.
4. **"El clima debe ser único"**: se cumple con `copy_anchor`. Facciones, eventos temporizados con efecto de
   mundo y EOC globales **siguen sin política**: son copias por zona y solo se guarda la del ancla.
