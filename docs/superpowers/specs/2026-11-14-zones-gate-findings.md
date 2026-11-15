# Informe del gate de la entrega 1: varias zonas en el servidor sin ventana

Fecha: 2026-11-15 (revisado en la ronda de correcciones 1). Rama `zones-delivery-1`.
Plan: `docs/superpowers/plans/2026-11-14-delivery1-zones-gate.md`.
Diseño: `docs/superpowers/specs/2026-11-14-shared-world-zones-accounts-design.md`.

Este informe decide cómo se diseñan las entregas 2 y 3. Cada número sale de una salida real capturada. Los logs
completos están en `.superpowers/sdd/2026-11-14-delivery1-zones-gate/` (no se commitean):

- `task-5-run1-zones-measure.log` y `task-5-run1-zones-measure-debug.log`: la medición.
- `task-5-run1-*-selftest.log`: primera ejecución del gate.
- `task-5-fix1-*-selftest.log`: re-ejecución de la ronda 1.

**Trazabilidad:** esos logs NO están commiteados. La trazabilidad vive con ese espacio de trabajo del worktree
(`.superpowers/sdd/2026-11-14-delivery1-zones-gate/`) y muere con él si se borra. Archivos citados:
`task-5-run1-zones-measure.log`, `task-5-run1-zones-measure-debug.log`, `task-5-run1-zones-selftest.log`,
`task-5-run1-zones-selftest-debug.log`, `task-5-run1-headless-selftest.log`, `task-5-run1-world-selftest.log`,
`task-5-fix1-zones-selftest.log`, `task-5-fix1-zones-selftest-debug.log`, `task-5-fix1-world-selftest.log`.

Lo que no se pudo medir aparece como **no ejecutado** o **no verificado**, con la causa. Lo que se deduce leyendo
código lleva la etiqueta **inferencia de código**. Las extrapolaciones están marcadas como tales. **Todas las
medidas de tiempo y memoria son n=1** (una sola ejecución): no hay repeticiones ni barras de error.

## 0. Resumen ejecutivo

- **Veredicto del gate: PASS.** `--zones-selftest` y `--world-selftest` terminan en `RESULT: PASS`, `exit=0`, en
  dos ejecuciones cada uno, y `--headless-selftest` en su única ejecución. Las comprobaciones B1-B4 del plan pasan: dos `game` en un
  proceso, reloj único, mundo compartido, y guardado y recarga de dos zonas.
- **La memoria no es el límite.** Cada zona extra suma unos 35 MB de working set y 52-56 MB de memoria
  comprometida (privada). Con 4 zonas el pico del proceso fue de 957,80 MB, lejos del tope de 5500 MB.
- **Tiempo por turno con avatares inactivos:** con zonas limpias, `step_all()` tarda de media 2,6 ms con 1 zona,
  37 ms con 2, 52 ms con 3 y 60 ms con 4. Con 300 monstruos por zona, 35 ms con 1 zona y 86 ms con 2. Cabe en
  1 s, pero **estas cifras no incluyen jugadores que se mueven** (desplazamiento de burbuja y carga de submapas):
  no se midieron.
- **El guardado es el límite real.** `save_all` tarda 1,4 s con 1 zona, 4,3-5,0 s con 2, 6,4 s con 3 y 8,1 s
  con 4, y bloquea el único hilo del servidor, incluida la red. Con el timeout por defecto de ENet (mínimo 5 s;
  el código no lo cambia), una pausa de más de unos 5 s puede desconectar a los clientes. Esto es inferencia de
  código, no está probado. Con el código actual, **solo 1 zona cabe con margen en una pausa de menos de 5 s**
  (ver §10).
- **Solape: lo que SÍ se demostró.**
  - El terreno se lee idéntico desde las dos zonas en 25 344 casillas de franja.
  - **Un NPC dentro de la franja quedó activo en las dos zonas a la vez como el mismo objeto** (mismo
    `character_id`) en 30 de 30 turnos, también tras `save_all` y tras destruir la zona B. Además siguió en los
    dos trackers después de salir de la franja.
  - Los 12 zombis vivos sembrados en la zona 0 siguieron siendo 12 tras los turnos, tras `save_all` y tras
    `destroy` (120, 90 y 60 tiles). La población de B no se sigue: cambió sin explicar (190 → 192, 184 → 183).
    Que ningún zombi cambiara de zona no se midió directamente; `same_object=0` junto con el conteo constante de la
    zona 0 solo es consistente con ello.
  - No hubo caídas.
- **Solape: lo que NO se puede descartar.** El experimento no estaba construido para disparar la duplicación de
  monstruos (ver §3.2): las dos poblaciones sembradas nunca llegaron a encontrarse, no hubo entidades de horda en
  la franja y solo se cuentan copias que coinciden en la misma casilla y en el mismo instante. Quedan sin
  ejercitar los mecanismos por hordas (`restore_bubble_monsters`, orden de `move_hordes`, tercera zona C,
  recarga tras reinicio), el apilado por `place_critter_around` y el doble procesado de campos, objetos y
  vehículos de los submapas compartidos. **Que no aparecieran monstruos duplicados no significa que no los
  haya.**
- **Contradicción con el diseño:** el NPC duplicado incumple la regla "ninguna criatura puede ser simulada por
  dos zonas". Además, la regla "nunca solapar + fusionar con histéresis" no tiene banda de histéresis posible:
  con burbujas alineadas a submapas, en el peor caso un solo paso cruza el umbral (desfase 10 ↔ 11) a 1-4 s por
  transición. **Ese coste es medido solo para la mitad de división** (`create` = 1,0-4,2 s); la mitad de fusión
  (`destroy` más recentrar la burbuja) es **INFERIDA**: el `destroy` se midió (6-22 ms), el recentrado no. Ningún esquema evita a la vez el thrashing y la doble simulación sin cambiar el motor (§11(a)).
- **Sonidos:** con dos o más zonas se pierde todo sonido producido después de `process_sounds()`, también en
  la zona 0. Arreglarlo exige cambiar el motor (`sounds.cpp`).

## 1. Resultado del gate por paso

Dos ejecuciones del binario final, cada una con un `--user-dir` nuevo que se borró después: la primera
(`task-5-run1-*`) y la re-ejecución de la ronda 1 (`task-5-fix1-*`). Los valores entre comillas son líneas
literales. Cuando varían entre ejecuciones (dependen de la semilla del mundo) se dan los dos.

**`--zones-selftest`: `RESULT: PASS`, `exit=0` en las dos ejecuciones. `debug.log` con 0 líneas ERROR en las dos.**

| Paso | Qué comprueba | Línea capturada (run1 / fix1) |
|---|---|---|
| 1 | arranque + zona 0 registrada | `step 1/11 OK zones=1` (ambas) |
| 2 | crear la zona B a 480 tiles sin perder el mundo activo | `world_generator_same_object=yes active_world=ZonesSelfTest` (ambas) |
| 3 | `zone_scope` cambia `g` y lo restaura, también con excepción | `restored_after_exception=yes` (ambas) |
| 4 | destruir y recrear B: el zombi vuelve exactamente una vez | `type=mon_zombie monsters_at_pos=1`; monstruos de B `before=29 after=29` / `before=2 after=2` |
| 5 | reloj único: 60 `step_all()` = +60 turnos, B procesada en cada llamada | `turn_delta=60 zoneB_processed_every_call=yes` (ambas) |
| 6 | `step()` sobre la zona 0 sola | `turn_delta=60 zoneB_processed=no` (ambas) |
| 7 | independencia de zombis entre zonas | `cross_found=0/0` (ambas) |
| 7b | aislamiento de sonido | `boundaries=242 with_sounds=17 sound_events_dropped=292` / `boundaries=242 with_sounds=71 sound_events_dropped=1324` (varía con el mundo) |
| 8 | IDs únicos y contadores persistidos por encima | `character_ids=4 distinct` (ambas), `item_uids=37` / `63 distinct` |
| 9 | mundo compartido vía MAPBUFFER | `zoneB reads t_metal_floor via MAPBUFFER` (ambas) |
| 10 | clima `copy_anchor` | `policy=copy_anchor equal_after_turns=yes` (ambas) |
| 10b | repetición de los efectos del cambio de clima en B | `transparency at (0,0) 0.038333 -> 0.065167 (expected 0.065167), replays sight 1 eoc 1` (ambas) |
| 11a | zona perdida al recargar (fallo forzado) | `save_all disk_ok=yes lost=[3]` (ambas) |
| 11a-2 | zona perdida por la comprobación posterior a la carga | `save_all disk_ok=yes lost=[4]` (ambas) |
| 11 | guardado con dos zonas | `live+pending before=42+5 after=47+0, same multiset` (ambas) |
| recarga (hijo) | todo vuelve desde disco, cada marcador una vez | `reload OK turn=5212986 zones=2 markers=2` (ambas) |

**Cobertura del vehículo (línea del paso 11): CUBIERTA en las dos ejecuciones**: `vehicle: covered, still boarded
after save (in_vehicle=yes seat=yes passenger_is_avatar=yes vehicle_in_cache=yes)`. Depende del mundo generado:
en una ejecución del Task 4 salió `NOT COVERED: add_vehicle( car ) devolvió nulo`. El reembarque tras la
recarga en el proceso hijo no se comprueba.

**Paso 4 y Ruling 7:** el zombi del paso 4 ejecuta ahora `try_upgrade( false )` antes de `destroy()`, igual que el
paso 11, y la comprobación espera el tipo resultante. Sigue fallando si el zombi se pierde o se duplica. En las dos
ejecuciones el zombi no evolucionó (`type=mon_zombie`), así que la corrección **no se vio actuar**. Lo que la
justifica es la lectura del código: `try_upgrade()` itera hasta que el siguiente día de mejora queda en el futuro
(monster.cpp:488-492), así que el `on_load()` posterior no puede volver a cambiar el tipo el mismo día.

**Regresiones del Paso 1** (`task-5-run1-headless-selftest.log`, `task-5-run1-world-selftest.log`,
`task-5-fix1-world-selftest.log`):

- `--headless-selftest`: `RESULT: PASS`, `exit=0` (`reload OK turn=5216400 avatar_in_map=yes`,
  `persistence_marker=(2697,2980,0) ter=t_metal_floor monster=mon_zombie`).
- `--world-selftest`: `RESULT: PASS`, `exit=0` en las dos ejecuciones. run1: `step 3/5 OK turn_delta=60`,
  `step 4/5 OK zombie (2678,2838,0) -> (2671,2837,0) distance_to_avatar=1` (el paso 2 lo colocó a
  `distance=8`). fix1: `turn_delta=60`, `zombie (2990,2742,0) -> (2983,2743,0) distance_to_avatar=1` (colocado a
  `distance=8`).

## 2. Medidas (`--zones-measure`)

Una sola ejecución (n=1): `--zones-measure --user-dir ./z5_dir/`, con `exit=0` y
`[zones-measure] RESULT: done zones_measured=4 ramp_aborted=no`.

- Mundo nuevo `ZonesMeasure`, ancla en (2742,3702,0). El arranque del motor tardó 127 491,81 ms.
- Las zonas de la rampa están a +480 tiles en x, en y y en ambas desde el ancla, así que no solapan.
- Memoria: `GetProcessMemoryInfo` (working set, pico del working set y memoria comprometida privada).
- Tiempos: `steady_clock`, solo la llamada medida.
- **Avatares inactivos:** antes de cada `step_all()` se cura a todos los avatares y sus moves se ponen a 0,
  fuera del tiempo medido. Ningún avatar se mueve, la burbuja nunca se desplaza y no se cargan submapas
  nuevos durante los turnos.

### 2.1 Memoria por número de zonas

| Zonas | Working set (MB) | Δ WS | Comprometida (MB) | Δ comprometida | Pico WS hasta ese momento (MB) |
|---|---|---|---|---|---|
| antes de arrancar | 19,18 | — | 9,95 | — | 19,18 |
| 1 (tras arrancar) | 825,82 | — | 957,05 | — | 848,52 |
| 2 | 860,88 | +35,06 | 1013,34 | +56,29 | 884,43 |
| 3 | 896,97 | +36,09 | 1069,49 | +56,15 | 919,84 |
| 4 | 930,61 | +33,64 | 1121,66 | +52,17 | 953,12 |

- **Qué cifra usar para dimensionar:** la **memoria comprometida** (unos 52-56 MB por zona extra). Es lo que el
  proceso tiene reservado y no puede perder. El working set (unos 35 MB) es la parte residente en RAM y el
  sistema operativo puede recortarlo, así que infravalora el coste.
- **Hasta cuántas zonas se midió:** 4, el máximo que pide el plan. La rampa **no se detuvo**. El working set más
  alto leído en una comprobación de la rampa fue 930,71 MB (`memory after ramp`). **El pico del proceso fue
  957,80 MB**, alcanzado durante el `save_all` con 4 zonas, que no hace comprobación. Las dos cifras quedan
  lejos del límite de 5500 MB del Ruling 1.
- Al destruir zonas el working set baja 18,30 / 21,12 / 26,03 MB por zona destruida (930,71 → 912,41 → 891,29 →
  865,26 MB).
- Con 300 monstruos: 866,63 MB con 1 zona y 890,45 MB con 2 zonas (300 + 300). No doy un coste por monstruo:
  entre la muestra sin monstruos (865,26 MB) y la de 300 hubo un `save_all`, así que la diferencia no se puede
  atribuir solo a los monstruos.
- **La fase de solape (§3) no comprueba la memoria** (2 zonas, hasta 218 monstruos). El Ruling 1 lo permite
  porque solo exige la comprobación en la rampa. La memoria final del proceso fue de 911,13 MB.

### 2.2 Tiempo de `step_all()` (60 turnos por medida, avatares inactivos)

| Zonas | Monstruos | Media (ms) | Máximo (ms) | Monstruos antes → después |
|---|---|---|---|---|
| 1 | ninguno | 2,57 | 5,48 | 0 → 0 |
| 2 | ninguno | 37,06 | 49,71 | 0 → 0 |
| 3 | ninguno | 52,48 | 105,83 | 0 → 0 |
| 4 | ninguno | 60,44 | 81,58 | 0 → 0 |
| 1 | 300 | 35,39 | 148,96 | 300 → 300 |
| 2 | 300 + 300 | 86,00 | 129,53 | 600 → 600 |

- Con 3 y 4 zonas no se midió con cientos de monstruos: el Ruling 1 lo limita a 1 y 2 zonas.
- `false_returns=0` en todas las medidas: ninguna zona llegó a game over.
- **Observación sin explicar:** pasar de 1 a 2 zonas limpias multiplica el tiempo por 14 (de 2,6 a 37 ms),
  mientras que la 3.ª y la 4.ª zona solo añaden 15 y 8 ms. Con una zona, `step_all()` no corta los sonidos ni
  copia el clima, pero eso no explica 35 ms. La causa **no se midió**: no hay perfil por zona ni por fase.
  - **Los datos no pueden separar dos lecturas:** (1) unos 15-17 ms por zona, incluida la zona 0, en cuanto hay
    varias (2×17, 3×17, 4×15); (2) las zonas B/C/D están en terreno más caro que la zona 0. La primera lectura
    significaría que algo global se invalida en cada cambio de zona o que existe una caché compartida oculta.
  - La búsqueda del revisor de estáticos mutables o ligados a la burbuja a nivel de archivo solo halló los globales
    ya listados en §6; **no fue exhaustiva** (no se escanearon estáticos locales de función ni de clase).
  - **Antes de dimensionar la entrega 3:** cronometrar cada zona y cada fase por separado, y volver a medir una
    zona sola tras bajar la rampa (con las otras destruidas).
- **Qué deja fuera:** el coste de los jugadores que se mueven. Cuando un avatar cruza un submapa, el motor
  desplaza la burbuja y carga o genera una columna de submapas. Para comparar, `create` tarda 1-4 s, aunque
  carga una burbuja entera. **No medido.** "Cabe en 1 s" vale solo para avatares quietos.

### 2.3 Crear, destruir y guardar

| Operación | Zonas | Tiempo (ms) | Notas |
|---|---|---|---|
| `create` | 1→2 | 2361,99 | área nueva; 7 monstruos al crear |
| `create` | 2→3 | 2067,20 | 21 monstruos al crear |
| `create` | 3→4 | 1891,00 | 3 monstruos al crear |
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

- **Coste del guardado por zona extra: 1,6-3,4 s** (1,42 → 4,84 → 6,44 → 8,08 s). Es n=1, y las cifras de
  2 zonas muestran un ruido de al menos ±0,5 s: 4,34 s con 600 monstruos (menos que los 4,84 s limpios), 5,01 s
  con solape a 90 tiles y 2,9 s con solape a 60 tiles.
- Es el coste estructural que anticipó el revisor del Task 4. Cada zona extra aparca su burbuja, la recarga desde
  disco (11×11×21 submapas, `actualize`, búsquedas de hordas, caché del mapa, regeneración de los quads
  uniformes) y recupera sus monstruos.
- No hay una relación clara entre solape y coste: a 60 tiles el guardado fue más rápido (2,9 s), pero a 90 tiles
  fue más lento (5,01 s) que sin solape. La hipótesis de que los quads compartidos con la zona 0 se recargan de
  memoria **no está verificada**.
- `destroy` es barato (6-22 ms) porque no escribe en disco: deja los submapas en MAPBUFFER y los monstruos en las
  hordas.
- `create` cuesta 1-4 s, más cuando genera terreno nuevo o una ciudad con muchos monstruos (la zona a 140 tiles
  nació con 218).

## 3. Experimento de solape

### 3.1 Qué se hizo y qué SÍ demuestra

Misma ejecución. La zona B se creó con su avatar a 140, 120, 90 y 60 tiles al este del avatar de la zona 0. Las
distancias reales coincidieron con las pedidas (`avatar_dx` = 140/120/90/60, `avatar_dy=0`). La franja es la
intersección de las dos burbujas.

Antes de cada prueba se vaciaron los monstruos de la zona 0. Después se colocaron hasta 12 zombis en la franja
desde cada zona, en casillas pares, las más cercanas al avatar de esa zona. Se ejecutaron 30 `step_all()` y en
cada turno se contó:

- `same_pos`: misma posición absoluta en las dos zonas.
- `same_object`: el mismo objeto `monster`/`npc` en los dos trackers.
- `same_npc_id`: el mismo `character_id` de NPC.

Al final se compararon terreno y mueble de cada casilla de la franja leídos desde los dos mapas. A 90 y 60 tiles
se hizo además `save_all` y se volvió a contar. Por último hubo una prueba aparte a 60 tiles con un NPC insertado
en la franja desde la zona 0 antes de crear B.

| Distancia | Franja (tiles) | Monstruos zona 0 / B al crear | En la franja 0 / B (t0 → t30) | Turnos con coincidencias | Máx. same_pos / same_object / same_npc_id | Terreno distinto | Tras `save_all` |
|---|---|---|---|---|---|---|---|
| 140 | 0×0 (no solapan; sin semillas; prueba vacía para duplicados) | 0 / 218 | 0 / 0 → 0 / 0 | 0 de 30 | 0 / 0 / 0 | 0/0 | no se guardó |
| 120 | 12×132 | 12 / 190 | 12 / 12 → 6 / 11 | 0 de 30 | 0 / 0 / 0 | 0/1584 | no se guardó |
| 90 | 36×132 | 12 / 184 | 12 / 23 → 4 / 7 | 0 de 30 | 0 / 0 / 0 | 0/4752 | 0 / 0 / 0; zona 0 con 12, B con 183 |
| 60 | 72×132 | 12 / 125 | 12 / 19 → 12 / 31 | 0 de 30 | 0 / 0 / 0 | 0/9504 | 0 / 0 / 0; zona 0 con 12, B con 125 |
| 60 + NPC | 72×132 | 0 / 0 (vaciadas) + 1 NPC | NPC en la franja en t0; **fuera de la franja en t30 en las dos zonas** | **30 de 30** | **1 / 1 / 1** | 0/9504 | **1 / 1 / 1** |

```
[zones-measure] overlap dist=60 npc_run npc_added_to_zone0=13 zone0_has_it=1
[zones-measure] overlap dist=60 npc_run create_ms=1170.46 ... t0: zone0 monsters=0 npcs=1 in_strip=1 | zoneB monsters=0 npcs=1 in_strip=1 | same_pos=1 same_object=1 same_npc_id=1
[zones-measure] overlap dist=60 npc_run after_turns=30 turns_with_dups=30 max: same_pos=1 same_object=1 same_npc_id=1 | ... | zone0 monsters=0 npcs=1 in_strip=0 | zoneB monsters=0 npcs=1 in_strip=0 | ... npc_in_zone0=1
[zones-measure] overlap dist=60 npc_run after_save_all ms=2891.57 disk_ok=yes lost_zones=0 | same_pos=1 same_object=1 same_npc_id=1
[zones-measure] overlap dist=60 npc_run destroy_ms=7.15 destroyed=yes ... npc_in_zone0_after_destroy=1
```

**Lo que el experimento SÍ demuestra:**

1. **Terreno idéntico desde las dos zonas:** 0 diferencias en 25 344 casillas comparadas en las cuatro pruebas
   con franja. Las dos zonas leen los mismos objetos submapa de MAPBUFFER.
2. **El NPC de la franja está activo en las dos zonas como el mismo objeto** (same_object = same_npc_id = 1) en
   30 de 30 turnos, tras `save_all` y tras `destroy(B)`, y sin caídas.
   - **Agravante medido:** a t30 el NPC ya no estaba en la franja (`in_strip=0` en las dos zonas), pero seguía en
     los dos trackers. Al menos una de las dos zonas estaba simulando a un NPC fuera de su propia burbuja.
   - **Inferencias de código, no medidas:**
     - `load_npcs()` de B lo activa porque solo deduplica contra el tracker de B.
     - Las dos zonas lo procesan en cada turno, porque `step_all()` recorre el tracker de cada zona. Su
       velocidad efectiva no se midió.
     - `destroy(B)` le llamó `on_unload()` mientras la zona 0 lo tenía activo (server_zone.cpp, cuerpo de
       `destroy`). La zona 0 lo conservó (`npc_in_zone0_after_destroy=1`, medido).
3. **Los zombis vivos sembrados en la zona 0 no se perdieron:** la zona 0 tenía 12 al crear B y 12 tras los
   turnos, tras `save_all` y tras `destroy` en las pruebas de 120, 90 y 60 tiles. Que no cambiaran de zona solo es
   consistente con `same_object=0` y ese conteo; no se midió directamente.
4. **Sin caídas** en ninguna de las cinco pruebas.
5. **Inexplicado:** a 120 tiles la población de B pasó de 190 a 192 monstruos durante los 30 turnos (a 90 tiles,
   de 184 a 183). Puede ser entrada desde las hordas o spawn del motor; no se midió el origen.
6. **`debug.log` durante toda la medición** (`task-5-run1-zones-measure-debug.log`): **tres `debugmsg`**, todos
   con hora 03:36:48, de 03:36:48.217 a 03:36:48.333. Son `server_world:monmove: zombie can't move to its
   location! (17:13:0)` y `(34:21:0), field stone half-wall`, y `magic_spell_effect.cpp:1386
   spawn_summoned_monster ... failed to place monster`.
   - **Método de conteo:** la herramienta cuenta las líneas que contienen `ERROR ` desde la posición del archivo
     al empezar cada prueba. El primer `debugmsg` ocupa dos de esas líneas: la cabecera `ERROR GAME : (error
     message will follow backtrace)` y `(continued from above) ERROR : ...`. Por eso contó 3 líneas en la
     prueba de 140 tiles y 1 más en la del NPC (4 líneas = 3 mensajes).
   - El registro del motor agrupa repeticiones y escribe la última línea más tarde, de ahí que esa línea cayera
     en la ventana del NPC. **Inferencia:** por la hora, los tres mensajes pertenecen a la prueba de 140 tiles (sin
     solape, zona B recién creada con 218 monstruos). El log de medición no tiene marcas de tiempo por prueba: la
     atribución sale de comparar las horas del debug.log con la duración acumulada de las fases medidas.
   - Ninguno ocurrió en pruebas con solape. Su relación con las zonas no está verificada.

### 3.2 Lo que el experimento NO puede descartar (mismo peso que lo anterior)

El diseño del experimento hacía improbable ver la duplicación de monstruos:

- **Las poblaciones sembradas nunca se encontraron.** `place_zombies` elige las casillas pares más cercanas al
  avatar de cada zona. A 120 tiles las semillas de la zona 0 caen en la columna x=2796 y las de B en x=2806, a
  10 tiles. A 90 y 60 tiles cada grupo queda a 3-5 tiles de su propio avatar y a unos 60-90 tiles del otro
  grupo. Cada grupo persigue a su avatar, así que se alejan: en la franja pasaron de 12 a 6 y de 12 a 4.
- **No había entidades de horda en la franja**, y los zombis de la zona 0 estaban vivos. Ningún camino de hordas
  podía mover criaturas de una zona a otra.
- **Las métricas no ven todas las copias.** Un duplicado por hordas sería un objeto distinto, así que
  `same_object` no lo detecta. `same_pos` solo lo ve si las dos copias coinciden en la misma casilla en el turno
  muestreado.
- **`place_critter_around` nunca se llamó entre zonas** en este experimento.
- **La prueba de 140 tiles es vacía** para duplicados: franja de 0×0 y ninguna semilla.
- **Muestra pequeña:** 30 turnos, como mucho 12 + 12 zombis por franja y avatares quietos.

| Mecanismo de duplicación o traspaso heredado | Estado |
|---|---|
| `load_npcs()`/spawn de hordas deduplican solo contra el tracker del `g` actual → mismo NPC en dos zonas | **MEDIDO, confirmado** (ver 3.1) |
| `restore_bubble_monsters` (aparcar y recargar en `save_all`) mete en B toda entidad de horda de los submapas de B, sea de la zona que sea | **No ejercitado** (no había entidades de horda en la franja) |
| `place_critter_around` solo mira el tracker de B, así que puede apilar criaturas de dos zonas en una casilla | **No ejercitado** (no se llamó entre zonas) |
| `move_hordes`: la zona 0 va siempre primero, así que las entidades de horda en el área de B nunca se colocan en B | **No verificado** |
| Una tercera zona C que solape con B mueve criaturas entre B y C por las hordas | **No ejecutado** |
| `npc::is_active()` mira el tracker del `g` actual: A puede llamar a `travel_overmap()` sobre un NPC vivo en B | **No verificado** |
| Al reiniciar, la carga de la zona 0 puede llevarse criaturas de B en el solape | **No ejecutado** (la medición no recarga en un proceso hijo) |
| Los quads de la burbuja de la zona 0 no se liberan al guardar y B los recarga de memoria | **No verificado** (los tiempos de guardado con solape no muestran un patrón claro, ver 2.3) |
| **Nuevo, inferencia de código:** campos, objetos activos y vehículos de un submapa de la franja los procesan las dos zonas, porque cada `map` recorre los submapas de su rejilla y los de la franja son los mismos objetos de MAPBUFFER | **No verificado**; sería otra forma de doble simulación, como la del NPC |

**Prueba pendiente, barata, que sí ejercitaría las hordas y el doble procesado** (no ejecutada en esta ronda:
exige código nuevo en `--zones-measure`, recompilar y otra medición, y la ronda pedía solo corregir el documento):

1. Con dos zonas a 60 tiles, sembrar en la franja entidades de horda con nombre
   (`overmap_buffer.spawn_monster`/`despawn_monster`, como en el paso 11), un campo de fuego y un objeto activo
   con temporizador.
2. Ejecutar `save_all` y contar por nombre en las dos zonas y en las hordas de la unión de burbujas (total del
   mundo frente al de cada zona).
3. Ejecutar 30 turnos y comparar la edad del campo y el temporizador con una ejecución de una sola zona.
4. Repetir con una tercera zona C solapando a B y con una recarga en proceso hijo.

## 4. Política de IDs (Ruling 2) y compatibilidad con reinicio

- **Mecanismo elegido (Task 3): los contadores viajan con `g`.** Hay una única secuencia de
  `next_npc_id`/`next_mission_id`/`next_item_uid` para todo el proceso. En cada cambio de zona se leen los
  contadores del juego que sale y se dan sin cambios al que entra (`unserialize_master` con solo esas tres
  claves). No hay rangos ni huecos ni límite de zonas.
- **Reinicio:** fuera de un `zone_scope`, `g` es la zona 0, así que `master.gsav` guarda los contadores
  compartidos, que están por encima de todo ID repartido. Para los archivos de avatar de zona, la recarga llama a
  `raise_ids` con el máximo leído + 1 antes de crear zonas (Task 4). Capturado en las dos ejecuciones:
  `raise_ids unit OK` y `raised npc=1013 mission=1007 ... (all three moved)`.
- **Obligación para la entrega 2:** el escaneo de todos los archivos de personaje en el arranque y el
  `raise_ids` correspondiente deben ser obligatorios.

## 5. Política de clima

- **`copy_anchor` (por defecto):** la zona 0 calcula el clima y, en `step_all()`, cada otra zona recibe antes y
  después de su turno el clima de nivel mundo del ancla: tipo, temperatura, viento, rayos, `weather_precise`,
  forzados y `nextweather`. No se copian `temperature_cache` ni `snow_depth_map`, que son por posición.
- **Repetición de efectos secundarios:** si cambia `sight_penalty`, se ensucian los cachés de transparencia y de
  visión de B. Si cambia el tipo de clima, se ejecuta `effect_on_conditions::process_reactivate()`. Paso 10b
  capturado: `transparency at (0,0) 0.038333 -> 0.065167 (expected 0.065167), replays sight 1 eoc 1`. La parte
  de EOC solo comprueba que se llamó.
- `per_zone` existe solo para medir.

## 6. Qué es por zona y qué es compartido

| Por instancia de `game` (por zona) | Global (compartido por todas las zonas) |
|---|---|
| `map` (burbuja, cachés, lista de vehículos) | `MAPBUFFER` (submapas, con sus campos, objetos y vehículos) |
| avatar | `overmap_buffer` (overmaps, hordas, NPC como `shared_ptr`) |
| creature tracker (monstruos y NPC activos) | `calendar::turn` |
| olor | buffers de `sounds::` (en coordenadas de burbuja) |
| clima (`weather_manager`) | cola de explosiones `_explosions` |
| facciones (`faction_manager`) | `world_generator` (`game::game()` lo reemplaza: TRAMPA 1, resuelta en `create`) |
| variables globales de EOC | datos estáticos cargados |
| `unique_npcs` | |
| eventos temporizados | |
| misiones (registro por instancia; `world_missions` se recorren en cada zona) | |
| `event_bus`, estadísticas, logros, mensajes | |
| contadores de ID (los auténticos viajan con `g`) | |

**Estado global oculto encontrado:**

1. `world_generator`, sustituido por `game::game()` (Task 1, resuelto).
2. `MAPBUFFER.save()` libera todo submapa fuera de la burbuja del `g` **actual** (Task 4). Resuelto con
   `save_all`, que obliga a que todo guardado pase por él con `g` = zona 0. Es la causa del coste de guardado.
3. Buffers de `sounds::`, archivo-estáticos y en coordenadas de burbuja (sección 7).
4. Cola global de explosiones: **no tratada ni ejercitada**.
5. `map::~map` puede llamar a `g->load_npcs()` (Task 1, desactivado antes de liberar una zona).
6. `npc::is_active()`, `load_npcs()` y el spawn de hordas consultan el tracker del `g` actual (base del NPC
   duplicado).
7. `monster::on_load()` llama a `try_upgrade()` (sección 9).
8. `avatar::create` escribe una plantilla "Last Character" en cada creación de zona, y cada `create` construye y
   tira un `worldfactory`/`mod_manager` (Task 1).

## 7. Sonidos: pérdida confirmada

En cuanto hay dos zonas, `step_all()` vacía los buffers globales de `sounds::` antes de cada zona. Sin eso, la
zona siguiente oiría en sus coordenadas de burbuja sonidos de otra zona (el sabotaje S3 del Task 3 lo demostró con
`wandf=150`).

Consecuencia: **todo sonido producido después de `process_sounds()` se descarta, también en la zona 0**. Eso
incluye `monmove()` (ataques, acciones de NPC, disparos), `u.process_turn()` y lo emitido entre llamadas a
`step_all()`. Monstruos y NPC dejan de reaccionar a la mayor parte del ruido de combate.

Medido: `boundaries=960 with_sounds=277 sound_events_dropped=2852` en la medición, y 292 / 1324 eventos en el paso
7b según la ejecución. El contador solo ve `recent_sounds`, así que se queda corto. Hacerlo bien exige buffers por
zona, es decir, **cambiar el motor en `sounds.cpp`**.

## 8. Explosiones, facciones, EOC, `unique_npcs`, misiones y avatares sin control

- **Explosiones:** la cola `_explosions` es global. Una explosión encolada por A después de su
  `process_explosions()` estalla durante B, puede cargar un mapa temporal que solape submapas vivos de A, y su
  `source` puede ser de otra zona. **No tratada y no ejercitada.**
- **Facciones, variables globales de EOC y `unique_npcs`:** son copias por zona y solo se guarda la de la zona 0.
  En las dos ejecuciones salieron iguales tras los turnos del test (`report factions equal=yes`,
  `eoc_global_vars ... equal=yes`, `unique_npcs equal=yes`), pero nada impide que diverjan. Compartir las
  facciones **no es seguro**: los NPC guardan `faction*` hacia el mapa de facciones de su propio `game`.
- **Misiones:** `mission::process_all` recorre todas las `world_missions` en cada zona y juzga con el avatar de
  esa zona. El avatar de la zona 0 puede completar misiones de B y quedarse la recompensa. Hay que filtrar por
  `player_id`.
- **Otros duplicados por zona:** `process_mongroups` decae dos veces, `perhaps_add_random_npc` escala con el
  número de zonas y `move_nemesis` corre una vez por zona.
- **Avatares de zona sin control (hallazgo del Task 2, importa para la entrega 2):** el motor solo cura al avatar
  provisional del ancla (por su nombre). Los avatares de las demás zonas no se curan, sus moves crecen sin límite
  y, si mueren, el motor toma su ruta de game over (`game::is_game_over()` → `bury_screen()`, una ruta de UI en
  un proceso sin ventana). Los autotests y la medición los curan a mano. La entrega 2 necesita su propio gancho de
  muerte (el diseño ya lo pide) y una política para avatares desconectados.

## 9. Costes de comportamiento de cada guardado (con varias zonas)

Cada `save_all` aparca y recarga la burbuja de cada zona extra:

- Un avatar de zona montado se desmonta y no se vuelve a montar.
- Al desembarcar se pierde el control del vehículo. Solo se reembarca si hay una parte BOARDABLE.
- Agarres y actividades con `item_location` en el mapa de B no se tratan.
- **Retirado (corrección del revisor final):** una versión anterior de este informe decía que, para vehículos con
  `tracking_on` en una zona extra, el overmap guarda un puntero a un vehículo que `MAPBUFFER.save()` libera. Es
  falso: `om_vehicle` guarda solo una posición y un nombre (overmap.h:157-160; `overmapbuffer::add_vehicle` copia
  `p` y `name`, overmapbuffer.cpp:853-867). No hay puntero colgante en el overmap.
- **Omisiones añadidas por el revisor final (verificadas en el código):**
  - **Mapas temporales (tinymaps).** Un mapa temporal creado mientras `g` es una zona calcula `main_inbounds`
    contra `reality_bubble()`, es decir, contra la burbuja de esa zona únicamente, y su limpieza posterior solo
    marca `_main_requires_cleanup` para ella (map.cpp:8920-8922, 8944, 8986-8988). Puede dejar cachés de vehículo
    obsoletas en otra zona cuya burbuja toque esos submapas.
  - **Estado compartido por el proceso y escrito una sola vez, desde la zona 0.** `Messages`, `uistate`, el
    `zone_manager` (zonas de jugador), el autopickup y el safemode son globales del proceso; `game::save()` los
    escribe una vez, con `g` = zona 0 (game_io.cpp:750-760: `get_auto_pickup().save_character()`,
    `get_safemode().save_character()`, `zone_manager::get_manager().save_zones()`, `uistate.json`). Es
    directamente relevante para personajes por cuenta: dos jugadores comparten esas preferencias en el
    proceso y solo hay una copia en disco.
  - **Cada `save_all` es, para cada zona extra, un ciclo salir-y-recargar.** Los monstruos pasan a ser objetos
    nuevos (se rompen objetivos y referencias débiles); las alucinaciones se descartan
    (`game::despawn_monster`, game.cpp:10310-10313); las entidades ligeras de horda se promueven a monstruos
    completos (comportamiento de `restore_bubble_monsters`, ya descrito arriba; no se revisó de nuevo en esta ronda).
  - **Estadísticas, kill tracker y logros viven en `game`, no en `avatar::serialize`.** Solo se guardan los de la
    zona 0 (misma causa que las facciones y los EOC globales, §8). Verificado: `kill_tracker` y
    `achievements_tracker` se escriben en el guardado de `game` (savegame.cpp:140-142, lectura en :305 y :322), no
    en el del avatar. Para las estadísticas (`stats()`) se aceptó la afirmación del revisor: **no verificado** por mi parte.
- **`try_upgrade` en cada carga (hallazgo del motor):** `monster::on_load()` ejecuta `try_upgrade()`, así que el
  tipo de un monstruo puede cambiar **en cualquier recarga**: cada `save_all` en las zonas extra, cada `create`
  que materializa entidades de horda y cada reinicio. Para el juego es comportamiento normal del motor (evolución
  con el tiempo), pero con varias zonas ocurre en cada autoguardado. Para las pruebas de conservación significa
  que no basta con comparar tipos: hay que ejecutar `try_upgrade` antes de tomar la instantánea (pasos 4 y 11)
  o tolerar la evolución.
- **`debugmsg` del motor** vistos en algunas ejecuciones:
  - `vehicle::remove_part ... out of map bounds` (1 de 5 ejecuciones en el Task 3).
  - `monmove: zombie can't move to its location` (Task 4, y 2 veces en esta medición).
  - `spawn_summoned_monster failed to place monster` (1 vez en esta medición).
  - Ninguno es fatal con `test_mode`. Su relación con las zonas **no está verificada**.

**No persistido por zona extra:** facciones, variables globales de EOC, `unique_npcs`, EOC en cola, estadísticas y
mensajes. Los avatares de zona **solo los guarda el autotest** (entrega 2).

**Hechos menores del revisor final (sobre los autotests y su valor como evidencia):**

- Los autotests (`ZonesSelfTest`, `ZonesMeasure`) arrancan con `create_if_missing=true` (server_headless.cpp:1415 y
  3619, según el revisor): una reejecución con un `--user-dir` reutilizado carga el mundo previo y da resultados
  espurios. Las ejecuciones de este informe usaron un `--user-dir` nuevo borrado después (§1). Falta que fallen
  rápido si el mundo ya existe. (Líneas citadas por el revisor; no las releí en esta ronda.)
- `finish()` pasa por `save_all`, que recarga cada zona extra solo para que `release_all()` la libere: desperdicia
  1,6-3,4 s por zona (el coste medido de §2.3) dentro de la ventana de 5 s de Windows. Arreglo: destruir y luego
  guardar. Latente hoy, porque producción no tiene zonas.
- El paso 9 (MAPBUFFER compartido) casi no puede fallar. La evidencia real de "mundo compartido" es la
  comparación de terreno de 25 344 casillas entre mapas (§3.1) y la recarga de marcadores en el proceso hijo.
- La cláusula entre zonas del paso 7 (`cross_found=0/0`) es vacía a 480 tiles: no citarla como evidencia de
  aislamiento.

## 10. Máximo de zonas simultáneas, derivado de una pausa objetivo

**Qué hace hoy una pausa de guardado.** Todo lo siguiente es inferencia de código; nada de esto se ha probado con
clientes reales.

- **La red se para.** El bucle del servidor llama a `server.poll( 0 )` (`NetServer::poll`, `enet_host_service`) en
  el mismo hilo que `step()` y que el autoguardado (server_main.cpp:428-475). Mientras dura `save_world()`, el
  servidor no atiende ningún paquete ni responde a los pings de ENet.
- **Timeout de ENet.** Ni `src/net_server.cpp` ni `src/net_client.cpp` llaman a `enet_peer_timeout`, así que
  rigen los valores por defecto: `ENET_PEER_TIMEOUT_LIMIT=32`, `MINIMUM=5000` ms, `MAXIMUM=30000` ms (enet.h:229-231).
  - Cuándo desconecta ENet a un par:
    - Al enviar un comando fiable, su `roundTripTimeout` inicial es `peer->roundTripTime + 4 *
      peer->roundTripTimeVariance`, y su límite es `roundTripTimeoutLimit = timeoutLimit * roundTripTimeout`, es
      decir 32 veces ese valor inicial (protocol.c:1469-1472).
    - Cada retransmisión duplica `roundTripTimeout` (protocol.c:1370).
    - ENet desconecta cuando el comando más antiguo sin confirmar lleva al menos `timeoutMinimum` y su
      `roundTripTimeout` ya alcanzó ese límite, o cuando lleva `timeoutMaximum` en cualquier caso
      (protocol.c:1354-1358).
  - El cliente envía pings fiables de ENet cada 500 ms (`ENET_PEER_PING_INTERVAL`).
  - Con un RTT y una varianza bajos (LAN), el límite de 32 veces el timeout inicial se alcanza tras pocas
    duplicaciones, así que **el cliente daría por muerto al servidor a los ~5 s de silencio**. Con RTT alto, entre
    5 y 30 s.
  - Consecuencia: un guardado de 4,3-5,0 s (2 zonas) está en el límite, y uno de 6,4 s (3 zonas) o de 8,1 s
    (4 zonas) desconectaría probablemente a los clientes de LAN.
- **`create` también para la red.** Una creación de zona tarda 1,0-4,2 s (medido: `create_ms` de 1013,34 a
  4222,88) en el mismo hilo, así que crear una zona (por ejemplo al dividir un grupo) también puede acercarse a
  la ventana de unos 5 s de ENet. **Inferencia.**
- **El cierre en Windows.** Al cerrar la consola, cerrar sesión o apagar, el manejador de consola espera a que
  `finish()` guarde, pero Windows mata el proceso cuando vence su propio plazo, de unos 5 s
  (server_main.cpp:93-99).
  - El guardado de salida con 2 zonas (4,3-5,0 s) está en el límite y con 3-4 zonas (6,4-8,1 s) lo supera:
    **el proceso moriría a mitad de guardado**.
  - Cada archivo se escribe con el patrón del motor, pero el conjunto (map, overmaps, MAPBUFFER, master.gsav)
    podría quedar mezclado entre el guardado nuevo y el anterior. **No verificado.**

**Máximo de zonas según la pausa objetivo P** (cifras medidas, n=1, ruido de unos ±0,5 s):

| Pausa objetivo P | Zonas que la cumplen con el `save_all` actual | Comentario |
|---|---|---|
| P < 5 s (timeout de ENet por defecto y plazo de cierre de Windows, con margen) | **1** (1,42 s) | 2 zonas = 4,34-5,01 s, sin margen |
| P ≤ 10 s (exige subir el timeout de ENet; no resuelve el cierre en Windows) | **4** (8,08 s) | máximo medido; 5 o más no medido |
| P ≤ 30 s | no medido | extrapolación lineal: unas 8 zonas ≈ 15-25 s, no medido |

**Recomendación de máximo:** con el código actual, **1 zona** si no se toca nada. Con las medidas siguientes, un
tope de **4 zonas** (el máximo medido, con P ≤ 10 s). El "8 = `--players`" de la versión anterior de este informe
**no se derivaba de datos y se retira**. La memoria (52-56 MB comprometidos por zona) no limita en ningún caso
medido.

## 11. Recomendaciones para las entregas 2 y 3

### (a) Mecanismo de zonas: solape tolerado (de d > 30 hasta 9 columnas) y franja en la división forzada

**Geometría del motor (con cita de código).**

- Una burbuja tiene `MAPSIZE` = 11 submapas de `SEEX` = 12 tiles por lado, es decir 132 tiles
  (map_scale_constants.h:11 y :16, `MAPSIZE_X = SEEX * MAPSIZE` en :19). Su rejilla está **alineada a submapas**:
  el origen (`get_abs_sub()`) es siempre un submapa entero.
- **Dónde queda el origen:**
  - Al moverse, `game::update_map()` (game.cpp:10162-10183) desplaza la burbuja de submapa en submapa hasta que
    la x de burbuja del avatar queda en `[HALF_MAPSIZE_X, HALF_MAPSIZE_X + SEEX)`. Es decir, el avatar siempre
    está en el submapa central (índice `HALF_MAPSIZE` = 5) y el origen es su submapa − 5.
  - `server_zone::create` hace lo mismo al crear: `g->load_map( centre - point( HALF_MAPSIZE, HALF_MAPSIZE ) )`
    (server_zone.cpp, `setup_zone`).
  - Por eso, para dos zonas separadas, **el desfase entre los orígenes de las burbujas es igual al desfase entre
    los submapas de los avatares**.
- **Definición que uso:** k = diferencia de índices de submapa entre los dos avatares en el eje en que se separan,
  con submapa = ⌊x/12⌋. Para una distancia d en tiles, k vale entre ⌊d/12⌋ y ⌊(d + 11)/12⌋ según dónde caiga cada
  avatar dentro de su submapa:
  - k = 11 **puede darse desde d = 121** y está garantizado con d ≥ 132.
  - k ≤ 10 está garantizado con d ≤ 120.
  - k ≤ 9 está garantizado con d ≤ 108 y es posible hasta d = 119.
- **Zonas separadas:** cada burbuja ocupa las columnas [sub − 5, sub + 5], así que se solapan en 11 − k columnas
  de submapa (ninguna con k ≥ 11). Medido: a 120 tiles el solape fue de 12×132 tiles (1 columna, k = 10); a
  140 tiles, 0×0.
- **Zona fusionada:** una sola burbuja de 11 columnas en un origen elegido contiene a los dos avatares solo si
  **k ≤ 10**. Le sobran e = 10 − k columnas para repartir entre los dos lados.
  - El margen exterior de un avatar (tiles hasta el borde de la burbuja por su lado) es 12 × (columnas sobrantes
    de su lado) + su posición dentro de su submapa hacia ese borde (**0 a 11 tiles**, según la alineación).
  - Para comparar: un jugador solo, con `update_map`, tiene siempre al menos 60 tiles (5 columnas) por cada lado,
    lo mismo que el radio de visión de 60.

| k (desfase en submapas) | d posible (tiles) | Columnas sobrantes e | Margen exterior de cada avatar fusionado (reparto equilibrado) | Solape si están separados |
|---|---|---|---|---|
| 2 | 13-35 | 8 | 48-59 y 48-59 | 9 columnas |
| 4 | 37-59 | 6 | 36-47 y 36-47 | 7 columnas |
| 6 | 61-83 | 4 | 24-35 y 24-35 | 5 columnas |
| 8 | 85-107 | 2 | 12-23 y 12-23 | 3 columnas |
| 9 | 97-119 | 1 | 12-23 y **0-11** | 2 columnas |
| 10 | 109-131 | 0 | **0-11 y 0-11** | 1 columna |
| 11 | 121-143 | — (no cabe: división forzada) | — | 0 |

El modelo continuo de la versión anterior (margen (132 − d)/2, "6 tiles a 120") era una idealización: con desfase
10 el margen real es la posición dentro del submapa, **de 0 a 11 tiles, y puede ser 0**. Además, mientras la zona
sigue fusionada en toda la banda 109-131, el margen cae a 0-11 tiles, no a una cifra fija.

**(i) "Nunca solapar + fusionar" se reduce a un único umbral y puede oscilar.**

- Separadas sin solape exige k ≥ 11; fusionadas exige k ≤ 10. No hay ningún desfase en que ambos estados sean
  válidos, así que no cabe histéresis.
- Además, k cambia en 1 cada vez que un avatar cruza un borde de submapa. **En el peor caso de alineación**, los
  dos avatares están junto a bordes de submapa: un solo paso de uno lleva k de 10 a 11 (división forzada) y el paso
  de vuelta lo devuelve a 10 (fusión). Dos jugadores que se mueven cerca de esa distancia pueden provocar una
  transición **en cada paso**.

**(i-bis) Incluso tolerando una columna de solape, el peor caso sigue oscilando.**

- Esquema: fusionar con k ≤ 9, tolerar estando separados una columna de solape con k = 10, y dividir forzosamente
  con k ≥ 11. La banda tiene un submapa de ancho en k, pero **en tiles puede ser de solo 2**: para que k pase de
  9 a 11 con pasos hacia fuera, el avatar IZQUIERDO debe estar en el PRIMER tile de su submapa y el DERECHO en el
  ÚLTIMO tile de su submapa (cada uno da un paso hacia fuera y cruza su borde); con los papeles cambiados (el
  izquierdo en el último tile y el derecho en el primero) k no cambia. Los pasos inversos devuelven k a 9.
- Para que la banda mida al menos N tiles de movimiento relativo hay que fijar los umbrales en tiles, no en
  submapas, y aceptar más columnas de solape. Si se fusiona con d ≤ d_f, la división forzada llega como pronto a
  d = 121, y estando separados el solape puede llegar a 11 − ⌊(d_f + 1)/12⌋ columnas:

| Fusionar con d ≤ | Banda mínima de histéresis (peor caso) | Solape máximo tolerado estando separados |
|---|---|---|
| 119 (k ≤ 9 posible) | 2 tiles | 1 columna (12×132) |
| 108 (k ≤ 9 garantizado) | 13 tiles | 2 columnas |
| 96 | 25 tiles | 3 columnas |
| 60 | 61 tiles | 6 columnas |

- **Coste de cada oscilación** (cifras medidas, n=1):
  - Una división es un `create`: 1013-4223 ms en las mediciones (`create_ms` de 1013,34 a 4222,88).
  - Una fusión es un `destroy` (6,41-21,89 ms) más recentrar la burbuja superviviente. Esto último es del orden de
    otro `create`, porque hoy solo se puede con `load_map`. **Inferencia, no medido.**
  - Si alguna transición guardara, se sumaría un `save_all` (4,3-5,0 s con 2 zonas).
  - En el peor caso, una oscilación por paso = **1-4 s de mundo y red parados por cada paso** de los jugadores, con
    la ventana de 5 s de ENet cerca (§10). **El riesgo de thrashing es real con cualquier banda de menos de un
    submapa entero en tiles.**

**(ii) La alternativa real: tolerar el solape con propiedad exclusiva de las criaturas de la franja.**

- Las zonas siguen separadas, cada avatar centrado en su burbuja, y cada criatura de la franja pertenece a una sola
  zona.
- Fusionar y dividir se eligen por margen, no por geometría forzada, y los umbrales se fijan **en tiles**: un
  umbral expresado en k también puede cruzarse con 2 tiles de movimiento en el peor caso. Por ejemplo:
  - fusionar con d ≤ 30 (entonces k ≤ ⌊41/12⌋ = 3, e ≥ 7, margen ≥ 36 tiles por lado);
  - dividir con d ≥ 60 (mientras siguen fusionados, d ≤ 59, k ≤ ⌊70/12⌋ = 5, e ≥ 5, margen mínimo de 24 tiles);
  - la banda de histéresis mide 30 tiles de movimiento relativo, y estando separados con d > 30 se toleran hasta
    11 − ⌊31/12⌋ = 9 columnas de solape.
- Comparación con lo medido:

| | Nunca solapar + fusionar | Tolerar solape con propiedad exclusiva |
|---|---|---|
| Umbrales | único: fusionada con k ≤ 10, separadas con k ≥ 11 | libres, en tiles: p. ej. fusionar con d ≤ 30, dividir con d ≥ 60, solapar estando separados |
| Banda de histéresis (peor caso, en tiles) | ninguna; una transición por paso es posible | la elegida (30 tiles en el ejemplo) |
| Coste de transición | 1-4 s por cruce (medido: `create` 1,0-4,2 s), posiblemente en cada paso | el mismo por cruce, pero raros |
| Visión | margen 0-11 tiles con k = 10 (puede ser 0) | separados: normal (≥ 60, cada avatar centrado); fusionados: ≥ 24 tiles con los umbrales del ejemplo (≥ 36 al fusionar) |
| Doble simulación | ninguna (si nunca hay solape) | **es justo el riesgo medido**: hoy un NPC de la franja queda activo en las dos zonas como el mismo objeto (30/30 turnos, más allá de la franja, tras guardar y tras destruir); además, campos, objetos y vehículos de la franja se procesarían dos veces (inferencia, no verificado) |
| Coherencia para los jugadores | completa | un jugador no ve ni puede atacar a las criaturas de la franja que pertenecen a la otra zona (los trackers están separados; inferencia de código) |
| Trabajo de motor | grande (abajo) | grande (abajo) |

**Coste de visión del ejemplo (explícito):** con los umbrales del ejemplo, un jugador en una zona fusionada
tiene un margen exterior de solo ≥ 24 tiles (≥ 36 al fusionar) hacia el lado lejano del grupo, frente a un radio
de visión de 60 tiles (`MAX_VIEW_DISTANCE = SEEX * HALF_MAPSIZE`, map_scale_constants.h:27). Es decir, un jugador
fusionado vería solo unos 24-36 tiles al otro lado, en lugar de 60-71 cuando está solo. Es un coste de jugabilidad
real del mecanismo, no un detalle.

**(iii) Prerrequisitos de motor de cada camino.**

- **Fusionar** (necesario en los dos caminos, porque ambos fusionan en algún momento; nada está hecho ni
  verificado):
  - Una burbuja centrada en el centro del grupo en lugar de `game::update_map( u )`, que sigue a un único avatar.
    El diseño lo exige (diseño:128-129). Hoy solo puede centrarse con granularidad de submapa. No está comprobado
    si se puede hacer desde el servidor con la API pública (`load_map` en un origen elegido recarga la burbuja
    entera, del orden de un `create`) o si hace falta un desplazamiento incremental nuevo.
  - **El desplazamiento incremental es un REQUISITO del camino preferido, no una opción.** Una zona fusionada
    tiene que recentrarse cada vez que el centro del grupo cruza un borde de submapa. Si recentrar cuesta del
    orden de un `create` (inferencia ya dicha en (i-bis), no medida), un grupo fusionado en movimiento se
    pararía 1-4 s cada 12 tiles. Hace falta, por tanto, un desplazamiento incremental estilo
    `game::update_map( x, y )` alrededor de un punto arbitrario (el actual solo sigue a `u`, game.cpp:10162-10183).
  - **Dos avatares humanos en un mismo `game`.** El motor tiene un solo `g->u`. El diseño propone `swap_avatar`,
    pero no se ha verificado que el avatar no activo sea visible, atacable y procesado por monstruos y NPC (no
    está en el creature tracker).
- **Tolerar el solape:**
  - Noción de zona propietaria en `game::load_npcs()`, `overmapbuffer::spawn_monster`/`map::spawn_monsters`,
    `place_critter_around`, `npc::is_active()` y `restore_bubble_monsters` (este último es código del servidor).
  - Que `map::process_fields`, el procesado de objetos activos y el de vehículos se salten los submapas de la
    franja que no son suyos.
  - La visibilidad cruzada de criaturas entre zonas para los jugadores de la franja (sin solución identificada).

**(iv) Recomendación.** **Ningún esquema evita a la vez el thrashing y la doble simulación sin cambiar el motor.**

- "Nunca solapar" no tiene histéresis posible y en el peor caso de alineación transita en cada paso, a 1-4 s por
  transición.
- Cualquier banda útil (13 tiles o más en el peor caso) exige tolerar 2 o más columnas de solape. Con el motor tal
  cual, cualquier solape duplica NPC (medido) y probablemente el procesado de los submapas compartidos
  (inferencia).

Lo recomendado:

1. **Camino preferido: tolerar el solape con propiedad exclusiva**, con umbrales en tiles elegidos por margen
   (del orden de fusionar con d ≤ 30 y dividir con d ≥ 60; los valores exactos los fija la prueba de la
   entrega 3). Como mínimo exige:
   - los dos prerrequisitos de fusión: burbuja centrada en el grupo (con desplazamiento incremental, requisito
     explicado en (iii)) y dos avatares humanos por `game`;
   - exclusividad de activación de NPC (`load_npcs` o un filtro del servidor tras cargar);
   - exclusividad de spawn y recolocación de monstruos (`spawn_monster`, `place_critter_around`,
     `restore_bubble_monsters`, `npc::is_active`);
   - que los submapas de la franja los procese una sola zona (campos, objetos activos, vehículos);
   - la visibilidad de criaturas entre zonas para los jugadores de la franja, que **no tiene solución
     identificada**.
2. **Alternativa por cambio de motor que elimina el problema geométrico:** una burbuja por zona de tamaño
   variable. **Corrección de la descripción anterior:** la clase `map` YA tiene un tamaño por instancia
   (`map::map( int mapsize, … ) : my_MAPSIZE( mapsize )`, map.cpp:308, que usa `tinymap`; la rejilla ya se
   dimensiona con él, map.cpp:313-315). Lo que está fijado en tiempo de compilación es lo que la rodea: los
   bitsets y arrays de `level_cache` (level_cache.h:26, 71, 88-90, 109), `apply_light_ray` (map.h:2187), los
   límites de olor y de sonido (scent_map.h:51, scent_map.cpp:85-89 y 161; sounds.cpp:380), `HALF_MAPSIZE_X` en
   `game::update_map` (game.cpp:10168-10172) y `MAX_VIEW_DISTANCE` (map_scale_constants.h:27). El cambio sería
   "hacer que las cachés y `update_map` usen `my_MAPSIZE`". **Alcance NO verificado: es una estimación, no un
   hecho** (no se contó cuántos usos más hay). Hoy el tamaño global es la constante map_scale_constants.h:11, y
   subirla para todas las zonas multiplica los submapas cargados (con 21, unas 3,6 veces). Una zona fusionada
   podría crecer y contener al grupo con margen, y la división ocurriría muy por encima del alcance de visión. El
   centrado con granularidad de tile no es posible sin cambiar la estructura del mapa (rejilla de submapas), así
   que no lo recomiendo.
3. **Si no se hace ningún cambio de motor:** limitar el co-op a "una zona por grupo con jugadores atados" (el
   riesgo 1 del diseño), o aceptar el thrashing en el peor caso. Ninguna de las dos es satisfactoria.


**Qué NO se sabe todavía** y qué prueba lo decidiría:

- La frecuencia real de cruces con jugadores en movimiento: prueba de la entrega 3 con dos avatares controlados
  que se acercan y se alejan.
- Si las hordas duplican o traspasan criaturas en la franja: la prueba pendiente de §3.2.
- Si campos, objetos activos y vehículos de la franja se procesan dos veces: misma prueba, comparando con una
  sola zona.
- Si un segundo avatar en un mismo `game` es atacable y visible: prueba de `swap_avatar` con un monstruo
  adyacente al avatar no activo.

Hasta tener esos datos, **el plan de la entrega 3 no debería comprometer ningún mecanismo de franja**.

### (b) ¿Necesita la entrega 3 un cambio mayor que "una burbuja por grupo"?

Para memoria y para tiempo de turno con avatares quietos, no. Para **guardado, transiciones y franja, sí**:

- Cada guardado recarga la burbuja de cada zona extra (1,6-3,4 s por zona, n=1), y desmonta avatares, les quita
  el control del vehículo y no trata agarres ni actividades.
- Fusión y división cuestan del orden de un `create` (1-4 s) con todo parado.
- La "burbuja por grupo" necesita los dos prerrequisitos de motor de (a)(iii): centrado en el grupo y varios
  avatares por `game`. Ninguno existe hoy.

### (c) Sonidos

Hay que decidir entre dos opciones:

- **Aceptar la pérdida:** con dos o más zonas, monstruos y NPC no oyen la mayor parte del combate, también en la
  zona 0. Cambian el sigilo y la llamada de hordas.
- **Cambiar el motor:** buffers por zona en `sounds.cpp`, intercambiados por `zone_scope`.

Recomendación: cambiar el motor antes de la entrega 3. Es acotado a un archivo y sin él dos grupos separados
juegan peor que uno.

### (d) Programación del guardado

Ninguna de estas propuestas está probada.

| Propuesta | Efecto esperado | Coste / viabilidad |
|---|---|---|
| **Subir el timeout de ENet** (`enet_peer_timeout` en servidor y cliente, p. ej. mínimo 15 s y máximo 30 s) | los clientes sobreviven a pausas de hasta unos 15 s: 4 zonas medidas (8,1 s) con margen | trivial (código de red del servidor y del cliente); a cambio, una desconexión real tarda más en detectarse |
| **Atender la red entre fases dentro de `save_all`** (un callback que llame a `server.poll(0)` entre el aparcado de cada zona, `g->save()` y la recarga de cada zona) | las pausas sin red bajan al tramo más largo, una recarga de zona o `g->save()`. Ninguna fase se midió por separado. Una recarga de zona estaría en torno a 1,6-3,4 s (diferencia por zona extra de `save_all`, inferencia). `g->save()` con zonas aparcadas escribe también los submapas de esas zonas, así que dura más que los 1,42 s medidos con 1 zona, y **su duración real, y con ella la cota inferior de la pausa, no se conoce** | código del servidor (`server_zone`), sin tocar el motor; mientras dura no hay turnos y los paquetes de acciones deben encolarse, no aplicarse |
| **Escalonar el guardado por zona a lo largo de varios ticks** | — | **No es posible sin cambiar el motor:** `MAPBUFFER.save()` libera todo lo que está fuera de la burbuja del `g` actual, así que todas las zonas extra deben estar aparcadas durante el único `g->save()` y recargarse después. El guardado es de golpe. Lo que sí se puede repartir es la recarga de cada zona en ticks posteriores, dejando esas zonas congeladas hasta recargarse (otra forma de pausa por zona) |
| **Tope de zonas ligado a la pausa objetivo** | ver §10: P < 5 s → 1 zona; P ≤ 10 s → 4 zonas | trivial; rechazar crear zonas por encima del tope |
| **Guardado de cierre dentro de la ventana de Windows (~5 s)** | evitar que el sistema mate el proceso a mitad de guardado | en el cierre no hace falta recargar: bastaría con `destroy` de las zonas extra (6-22 ms cada una, medido) y un único `game::save()` (1,42 s con 1 zona, medido; con los submapas de las zonas destruidas pendientes de escribir costaría más, no medido). Alternativa: aceptar el cierre solo tras un autoguardado reciente y no guardar al salir |
| **Autoguardado por tiempo real, entre pasos, con aviso a los clientes** | el aviso solo informa; no reduce la pausa | el aviso no es una estrategia por sí solo; combinarlo con las anteriores |
| **Cambio de motor de (e)** (`mapbuffer::save()` sin liberar las burbujas vivas) | quitaría el aparcado y la recarga: la pausa pasaría a ser la de `game::save()` | cambio en el motor, el único que resuelve el coste de raíz |

Los personajes (entrega 2) deben escribirse dentro del mismo `save_all`, antes de `g->save()`, con escritura
atómica.

### (e) Cambios de motor que quitarían cada limitación

Para sopesar; ninguno se hizo.

| Limitación | Cambio de motor |
|---|---|
| Guardado caro y destructivo (recarga de burbujas, desmontar, vehículo sin control, `item_location`), que además impide escalonar | `mapbuffer::save()` con un conjunto de burbujas protegidas (no liberar los quads de ninguna zona viva) y guardado de los monstruos activos de cada zona sin despawn |
| Pérdida de sonidos | buffers de `sounds::` por zona (`sounds.cpp`) |
| NPC activo en dos zonas; criaturas que pasan entre zonas por las hordas; apilado entre zonas | `load_npcs()`, `overmapbuffer::spawn_monster`, `place_critter_around` y `npc::is_active()` con zona propietaria, o un registro global "criatura activa en zona N" |
| Doble procesado de campos, objetos y vehículos en submapas compartidos (inferencia) | marcar cada submapa con su zona procesadora y saltarlo en `process_fields`, objetos activos y vehículos de las demás |
| **Fusión: burbuja centrada en el grupo** | alternativa a `game::update_map( u )` que centre la burbuja en un punto arbitrario con desplazamiento incremental (granularidad de submapa). Es un requisito del camino preferido (ver (a)(iii)), no una opción |
| **Thrashing en la franja por la cuantización a submapas** | burbuja de tamaño por zona: `map` ya tiene `my_MAPSIZE` por instancia (map.cpp:308, 313-315); habría que hacer que las cachés (`level_cache`, `apply_light_ray`, olor, sonido) y `game::update_map` lo usen en vez de las constantes de compilación. **Estimación de alcance NO verificada** (ver (a)(iv)2), para que una zona fusionada crezca con el grupo |
| **Fusión: varios avatares humanos en un `game`** | que los avatares no activos estén en el creature tracker (visibles, atacables) o un `swap_avatar` que lo garantice |
| Explosiones entre zonas | cola de explosiones por `game` |
| Facciones, EOC globales y `unique_npcs` divergentes y no guardados | moverlos a estado de mundo o a un gestor compartido con punteros estables |
| Misiones completadas por el avatar equivocado | `mission::process_all` filtrando por `player_id` |
| `move_hordes`, `process_mongroups`, `overmap_npc_move` y `perhaps_add_random_npc` por zona | pasarlos al reloj de mundo y que cada zona solo materialice |
| Muerte de avatares de zona por la ruta de game over del motor | gancho de muerte propio del servidor sin `is_game_over()` (el diseño ya lo pide) |
| `step_all` depende de un flag local porque `game.h` solo hace amigo a `server_world::step()` | amistad o función compartida en `game.h` (recompila unos 500 objetos) |
| `try_upgrade` en `on_load()` cambia el tipo al recargar | es comportamiento del motor y no se recomienda cambiarlo; las pruebas de conservación deben tenerlo en cuenta (§9) |
| Coste fijo de `create` (`worldfactory`/`mod_manager` nuevos, plantilla "Last Character") | un constructor de `game` que no reemplace `world_generator` |

## 12. Lo que contradice el diseño (sin suavizar)

1. **"Ninguna criatura puede ser simulada por dos zonas"** no se cumple si las zonas solapan: medido con un NPC,
   activo en las dos zonas en 30 de 30 turnos y fuera de la franja. El motor no lo impide.
2. **"Fusión y división con histéresis"** es geométricamente imposible si a la vez se exige "nunca solapar"
   (§11(a)). Con burbujas alineadas a submapas, la zona fusionada solo vale con desfase ≤ 10 y las separadas sin
   solape con ≥ 11. En el peor caso de alineación, un paso basta para cruzar el umbral, a 1-4 s por transición.
   Una banda de 13 tiles o más exige tolerar 2 o más columnas de solape, que con el motor actual duplican NPC
   (medido).
3. **"Fusión y división son costosas y raras"**: el **guardado** es igual de costoso y no es raro (8,1 s con 4
   zonas). Con la red en el mismo hilo y el timeout de ENet por defecto, desconectaría probablemente a los
   clientes (inferencia de código, no probado).
4. **Riesgo de memoria del diseño:** queda descartado como límite (52-56 MB comprometidos por zona). El límite es
   el tiempo de guardado.
5. **"El clima debe ser único"**: se cumple con `copy_anchor`. Facciones, eventos temporizados con efecto de mundo
   y EOC globales **siguen sin política**.
6. **"El paso total debe caber en 1 s"**: se cumple con avatares quietos (60 ms con 4 zonas). Con jugadores que
   se mueven **no se ha medido**.

## 13. Cambios de diseño necesarios antes de planificar las entregas 2 y 3 (del revisor final de la rama; decisiones del usuario)

Estos puntos salen de la revisión final de la rama `zones-delivery-1`. Ninguno se ha decidido: son decisiones
del usuario o trabajo de diseño pendiente. Las cifras y los mecanismos remiten a las secciones anteriores.

1. **"Sin cambios de motor" y el enfoque A no pueden mantenerse a la vez.** Todo arreglo real es un cambio de
   motor: buffers de sonido por zona (§7), `mapbuffer::save` sin liberar burbujas vivas (§6, §11(e)), propiedad
   exclusiva de criaturas, y las políticas de misiones, hordas y viaje de NPC (§8). El usuario debe levantar
   explícitamente la restricción para una lista nombrada de archivos del motor, o volver a jugadores atados (el
   Riesgo 1 del diseño dice "preguntar").
2. **Fusionar y dividir con histéresis más "nunca solapar" es geométricamente imposible** (verificado en §11(a):
   fusionada exige k ≤ 10, separada exige k ≥ 11, sin banda común). La sección de zonas del diseño debe
   reescribirse sobre un mecanismo elegido, y ese mecanismo necesita su propio gate.
3. **Dos avatares humanos en un `game` (`swap_avatar`) no está probado** y es prerrequisito de cualquier
   fusión: hacerle un gate antes de planificar la entrega 3.
4. **La zona ancla choca con los jugadores.** La zona 0 es especial: no se puede destruir, hace el guardado, es la
   fuente del clima y sus contadores de ID son los persistidos. Está en el punto de aparición, así que la primera
   zona de jugador cercana a él solapa con ella al instante (doble activación de NPC, §3.1).
   `--no-anchor-zone` es incompatible con el módulo actual.
5. **La entrega 2 ya pone zonas en producción (una por jugador)**, así que su diseño necesita:
   - un gancho de muerte que no pase por `is_game_over()` ni haga que `step_all` devuelva false (§8);
   - una política para avatares inactivos o desconectados (curar, moves);
   - una regla para el jugador cuya zona se pierde;
   - una regla de distancia mínima para las posiciones de aparición y de reconexión;
   - recreación de zonas al arrancar (hoy solo lo hace el autotest);
   - un escaneo obligatorio con `raise_ids` de todos los archivos de personaje antes de que exista ninguna zona (§4);
   - los archivos de personaje escritos dentro de `save_all`, antes de `g->save()` (§11(d)).
6. **Pausa de guardado.** Con los valores por defecto solo cabe una zona bajo 5 s (§10). El diseño debe fijar
   `enet_peer_timeout`, definir el guardado de cierre como destruir-y-luego-guardar y derivar el tope de zonas de
   una pausa objetivo, no de `--players`.
7. **Estado por zona que solo se guarda desde la zona 0:** facciones, globales de EOC, `unique_npcs`, eventos
   temporizados, estadísticas, kills y logros son por `game` (§6, §8, §9). Las misiones son globales pero se juzgan
   contra el avatar de la zona actual. "El personaje reaparece con todo" necesita un alcance declarado.
8. **El presupuesto de tiempo "cabe en 1 s" vale solo para avatares inactivos** (§2.2). Los jugadores en
   movimiento no se han medido y el salto de 14× entre 1 y 2 zonas sigue sin explicación.

**Primeros commits de la entrega 2 (deuda ya documentada, código inalcanzable desde producción hoy):**

- `bool entered() const` en `zone_scope`, y que los llamadores lo comprueben.
- Unificar `destroy()` con `park_bubble()` (y `catch( ... )` en lugar de solo `std::exception`).
- Mover los autotests y sus hooks a su propio .cpp; usar `GetProcessMemoryInfo` en lugar de
  `K32GetProcessMemoryInfo` (MSVC); fallar rápido si el mundo del autotest ya existe; poner `create()` bajo la
  comprobación de `scope_depth`.
