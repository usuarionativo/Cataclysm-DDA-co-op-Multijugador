# I3 · Task 7 — Prueba de viabilidad de `jsonb` con un personaje real (puerta del plan)

Fecha: 2026-11-23 · Rama `infra-i3` · Código: `src/server_character_spike.cpp` (`--character-jsonb-spike`), `infra/engine-spike.sh` (`make -C infra engine-spike`).

## Veredicto

**PUERTA: PASA (con condiciones).** El ciclo `avatar::store` → columna `jsonb` de la tabla real `characters` → lectura → `avatar::deserialize` conserva todo el estado de juego **comprobado** (28 campos y el árbol JSON completo de `avatar::store`, salvo dos diferencias del propio motor). **Decisión: `characters.data` se queda como `jsonb`** (sin columna `text` aparte). Cautelas: el veredicto cubre solo lo que escribe `avatar::store` (ver «Alcance y lagunas»: trackers, mensajes, misiones y memoria de mapa quedan fuera, y un avatar con una actividad en curso no se probó); `jsonb` rechaza dos cosas que el motor puede emitir (ver «Lo que jsonb rechaza…»); y la carga depende del global `savegame_loading_version` (ver «Sello de versión»), que obliga a añadir una columna en la Task 8 (Ruling 12).

La escritura bloqueante **no** debe ir en el hilo del tick: en una de las dos ejecuciones completas el p99 de «serializar + UPDATE» fue de 128 ms (> 50 ms). Va en un hilo de base de datos (la regla de hilos de `server_db.h` ya lo exige). La **carga** (`deserialize`) en cambio debe correr en el hilo del tick: solo la lectura (`SELECT`) sale del tick.

## Qué se probó

`make -C infra engine-spike` (bajo MSYS2; `bash infra/engine-spike.sh` es equivalente):

1. El envoltorio, como **propietario** (`docker exec cdda-infra-postgres-1 sh -c 'psql -U "$POSTGRES_USER" -d cdda_test …'`; ninguna credencial sale del contenedor), crea una cuenta desechable `spike_<16 hex>` (hash inválido: no puede iniciar sesión), lee el id del mundo `valle-muerto` de `cdda_test` y exporta `SPIKE_ACCOUNT_ID`/`SPIKE_WORLD_ID` **solo** al hijo. Lanza `infra/engine-env.sh --db cdda_test -- ./build-client/src/cataclysm-server.exe --character-jsonb-spike --user-dir .spike-user-<hex>/` desde la raíz del repo. Al salir (trap `EXIT`/`INT`/`TERM`) borra los personajes de esa cuenta y la cuenta, borra el `--user-dir` y **comprueba** que no queda nada (si queda algo: `LIMPIEZA FALLIDA` y código 1). No imprime contraseñas ni la cadena de conexión.
2. El servidor (rol `cdda_engine`, comprobado: no superusuario, base `cdda_test`) arranca el motor sin pantalla (mundo `JsonbSpike`, 135-142 s), crea con `add_extra_avatar` un segundo avatar y le da estado **reconocible**:
   - nombre `Pepa "Ñandú" \ spike` (UTF-8 no ASCII, comilla y barra invertida);
   - posición movida 4-12 casillas desde donde lo dejó `add_extra_avatar`;
   - estadísticas base FUE 13 / DES 7 / INT 11 / PER 9; mutación `FLEET` (además de los rasgos aleatorios de `character_type::NOW`);
   - brazo izquierdo con 7 PV menos (93/100);
   - mochila **puesta** con `9mm` × 23 cargas y una piedra dentro (`put_in` al bolsillo `CONTAINER`); cuchillo de combate empuñado;
   - `survival` nivel 3 con ejercicio bruto 1234 (y conocimiento 3);
   - efectos `bleed` en `arm_l` (intensidad 15, 900 turnos) y `took_prozac_visible` (7200 turnos);
   - hambre 150, sed 120, aguante a la mitad, moral `morale_food_good` 15.

   El autotest exige que cada uno de esos estados esté realmente aplicado antes de comparar (un setter sin efecto haría la comparación vacía).
3. Serializa como el guardado del juego (`JsonOut` + `avatar::serialize` = `store` entre llaves; compacto), lo valida con un analizador JSON estricto propio (RFC 8259: rechaza `NaN`/`Infinity`, controles sin escapar, sustitutos sueltos; detecta claves duplicadas) y comprueba UTF-8.
4. `INSERT` en `characters` (nombre, cuenta, mundo, `pos_x/y/z`, `data` como parámetro `$8::jsonb`, `version` 0, `saved_at`), relee `data::text` y las columnas.
5. Carga el texto releído de PostgreSQL y el texto original en dos avatares **nuevos** (`json_loader::from_string` + `avatar::deserialize`, como `game::unserialize` hace con `"player"`).
6. Compara campo a campo (28 campos) y estructuralmente (árboles JSON, sin orden de claves ni espacios; números por valor; cadenas por texto decodificado).
7. Mide 50 veces `store`, el `UPDATE` versionado del plan (`update characters set data=$1::jsonb, version=version+1, saved_at=now() where id=$2 and version=$3`), la lectura y la carga.
8. Pruebas negativas y de robustez (ver abajo).

## Resultados

### Campo a campo

28 campos **iguales** en original = cargado desde PostgreSQL = cargado del texto original: nombre, id, posición absoluta, PV actual/máximo de las 12 partes del cuerpo, número de objetos y tipo+cargas de cada uno, contenido de la mochila (`9mmx23 rockx1`), arma empuñada, `survival` (nivel, ejercicio, nivel y experiencia de conocimiento), `bleed`/`took_prozac_visible` (intensidad y duración), lista de mutaciones, estadísticas base, hambre/sed/aguante y moral.

### Diff estructural (semántico)

| Comparación | Rutas distintas | Interpretación |
|---|---|---|
| (a) `store(original)` vs texto releído de `jsonb` | **0** (las 3 ejecuciones) | `jsonb` no cambia el contenido |
| (b) `store(cargado del texto original)` vs `store(cargado desde PG)` | 2 | `uid` de los 2 objetos dentro de la mochila |
| (c) `store(original)` vs `store(cargado desde PG)` (ciclo completo) | 8-12 | los 2 `uid` anteriores + el **orden** del array `traits` |

Ambas diferencias son del **motor**, no de `jsonb`: lo demuestra (b), donde dos cargas de JSON semánticamente iguales (el original y el releído, que solo difieren en el orden de claves y los espacios) dan `uid` distintos. Que ocurra igual al cargar desde un archivo `.sav` es una **inferencia** (el camino de carga es el mismo `deserialize`), no se probó con un archivo:

- `uid` de objetos anidados en un contenedor: el constructor de copia de `item_uid` genera un uid nuevo (`item_uid.h:22`) y `item_contents` copia los objetos al cargarlos. Los `uid` de la mochila puesta y del arma se conservan.
- `traits` se guarda desde un `std::unordered_set` (`character.h: my_traits`): el orden cambia, el conjunto no (el campo «mutations» coincide).

Tras quitar SOLO esas dos cosas (normalización explícita y estrecha en el autotest: `uid` bajo `.contents.contents` y orden de `$.traits`), (b) = 0 y (c) = 0. El autotest falla si aparece cualquier otra diferencia.

### Normalización textual de `jsonb` (texto escrito vs `data::text`)

- Texto idéntico: **no**. Tamaño +6-7 % (46 868 → 50 106 bytes): `jsonb` escribe `": "` y `", "`.
- Orden de claves: 80-92 objetos salen con otro orden (`jsonb` ordena por longitud y luego por bytes: `id inv body cash guts male …` frente a `location moves pain effects …`).
- Números con otro formato y el mismo valor: **0** (JsonOut escribe decimales fijos con `showpoint`, p. ej. `1.000000`, y `numeric` conserva la escala).
- Cadenas con otro escape: **0**. Claves duplicadas escritas: **0** (si las hubiera, `jsonb` conservaría solo la última: el autotest las cuenta).
- `NaN`/`Infinity`/números no finitos: **ninguno** (analizador estricto). Si `JsonOut` llegara a escribir `nan`/`inf`, PostgreSQL rechazaría el `INSERT` con `22P02` (no se corrompe, se pierde el guardado: el hilo de guardado debe registrarlo y reintentar sin sobrescribir lo anterior).
- UTF-8 inválido: **ninguno** ni en lo escrito ni en lo releído; el nombre con `Ñ`, `ú`, comilla y barra invertida vuelve idéntico en `data` y en la columna `name`.

### Tamaño

| Ejecución | JSON compacto | `data::text` (jsonb) | Con pretty-print (como el `.sav`) |
|---|---|---|---|
| 1 (puerta estricta, FAIL por los uid) | 44 265 B | 47 353 B | 48 121 B |
| 2 (PASS) | 54 301 B | 57 854 B | 58 598 B |
| 3 (sabotaje truncate) | 43 859 B | — | 47 636 B |
| 4 (PASS) | 46 868 B | 50 106 B | 50 874 B |

Un personaje recién creado ocupa **45-55 KB**; varía con los rasgos y el equipo aleatorios de `character_type::NOW`. Crecerá con inventario, recetas aprendidas, memoria de misiones, etc. (la memoria del mapa NO va en `avatar::store`).

### Tiempos (50 repeticiones; Docker Desktop en Windows, PostgreSQL en el bucle local)

| Medida | Ejecución 2: mediana / p99 | Ejecución 4: mediana / p99 |
|---|---|---|
| `store` (avatar → texto) | 2,826 / 11,570 ms | 1,343 / 2,800 ms |
| `UPDATE` versionado | 35,035 / 124,170 ms | 11,252 / 27,071 ms |
| lectura `data::text` | 14,184 / 162,242 ms | 3,764 / 23,234 ms |
| **`store` + `UPDATE`** | **39,242 / 128,114 ms** | **12,533 / 28,695 ms** |
| carga (`json_loader` + `deserialize`) | 9,398 / 22,598 ms | 6,647 / 16,904 ms |
| `INSERT` inicial (una vez) | 27,563 ms | 26,754 ms |

(Con 50 muestras el p99 por rango más cercano es el máximo, y la primera iteración, en frío, puede ser la que lo fije.) La varianza entre ejecuciones es grande (la VM de Docker Desktop comparte una máquina con ≈ 3,4 GB libres). Ambas caben holgadamente en el tick de 1000 ms, pero la ejecución 2 rompe el objetivo de < 50 ms del plan en p99. Además, `server_db` puede bloquear hasta `statement_timeout` (5 s) + la ventana de keepalive si la base enmudece.

**Recomendación:** el guardado de personajes va en un **hilo de base de datos** (una `server_db` propia); el tick solo serializa (`store` ≈ 1-3 ms, p99 ≤ 12 ms; debe hacerse en el tick porque lee estado del juego) y encola el texto. En la admisión, **solo el `SELECT`** va en el hilo de BD; el texto vuelve al tick y **`deserialize` corre en el hilo del tick** (≈ 7-9 ms, p99 ≤ 23 ms medido): la carga toca globales del motor sin sincronizar y no puede ir en otro hilo:

- cada objeto cargado sin `uid` y cada copia de objeto (constructor de copia de `item_uid`, `item_uid.h:22`) llama a `generate_next_item_uid()` (`item_uid.cpp:9-15`) → `g->assign_item_uid()` → `next_item_uid++` (`game.cpp:3648-3651`), sin cerrojo;
- los cargadores leen el global `savegame_loading_version` (`savegame_json.cpp:726`, `:1091`, `:2972`, `:3968`);
- la carga se hace bajo `swap_avatar` para que el código del motor que use `get_avatar()` vea el avatar cargado (`current_avatar.h:43-55`), y eso cambia lo que devuelve `get_avatar()` para todo el proceso.

### Pruebas negativas y de robustez

| Caso | Resultado |
|---|---|
| (a) JSON truncado a la mitad en el `UPDATE` | rechazado con `22P02` (`invalid input syntax for type json`); fila intacta (`version` 50) |
| (b) JSON válido sin `"skills"` (sabotaje semántico) | la comparación FALLA como debe: `skill.survival … -> level=0 …` y diff `$: clave "skills" solo en el primero` |
| Ejecución completa con `SPIKE_SABOTAGE=truncate` | `FAIL step 4: INSERT en characters: SQLSTATE 22P02` → `RESULT: FAIL`, código 1 (limpieza OK) |
| (c) `data = '{}'` (valor por defecto de la columna) | **carga SIN excepción** en 79-116 ms, sin colgarse, con un `debugmsg` (27 líneas de backtrace en `debug.log`) y un avatar **basura**: nombre vacío, id −1, posición `20,10,-500`, 0 objetos, **sin partes del cuerpo** |
| (d) texto no JSON | PostgreSQL lo rechaza (`22P02`); el cargador lanza `JsonError` |
| (d) JSON con tipos erróneos (`"skills": 7`, `"location": "aqui"`, `"body": []`) | `jsonb` lo **acepta**; el cargador lanza `JsonError` ("Expected an array, got string") |
| (d) un array en vez de un objeto | `jsonb` lo acepta; el cargador lanza `JsonError` ("Expected an object, got array") |
| (e) clave extra desconocida (`"spike_unknown_key": {"a": 1}`) | carga sin excepción ni aviso (`deserialize` llama a `allow_omitted_members`); 0 campos distintos: se ignora |
| (f) sin `"location"` | carga **sin aviso**; posición `20,10,-500` (basura) |
| (f) sin `"skills"` | carga **sin aviso**; habilidades a 0 (pérdida silenciosa) |
| (f) sin `"body"` | carga **sin aviso**; el avatar no tiene partes del cuerpo |

Ningún caso cuelga el proceso (temporizador de seguridad por paso). Pero el cargador del motor **no es una validación**: datos vacíos o incompletos se cargan en silencio y dan un personaje roto. Esto es el riesgo del foco de revisión 4 («no perder datos, negar la admisión») y lo debe resolver la Task 8/10 (abajo).

### Id del personaje

- El avatar cargado recibe el **id guardado** (`Character::load` → `setID(tmpid)` si es válido). Cargar el personaje vivo B (id 2) da otro avatar con id 2: **el motor no detecta la colisión**.
- Con `"id": 900000` el avatar cargado tiene id 900000 y `next_npc_id` sigue en 3 (`server_zone::peek_ids()` antes y después): **la carga no sube el contador**; los ids que se asignen después pueden coincidir con el de un personaje cargado.
- Cargar sobre un avatar que ya tiene id (4242) deja el id 4242 y registra `debugmsg` «tried to set id of an npc/player, but has already a id» (`character.cpp:592`): el id guardado se ignora.


## Lo que jsonb rechaza y el motor puede emitir

`JsonOut::write( std::string_view )` (`json.cpp:2363-2400`) copia los bytes de la cadena tal cual (sin validar UTF-8) y escapa los caracteres de control `< 0x20` como `\u00XX`. Dos casos que el spike no tenía (su nombre era UTF-8 válido y sin controles) y que llegan a la base:

| Lo que el motor escribe | `jsonb` | columna `text` (base UTF8) | archivo `.sav` |
|---|---|---|---|
| un NUL en texto del jugador (nombre, inscripción, nota…) → `\u0000` | **rechaza** con `22P05` («unsupported Unicode escape sequence», «\u0000 cannot be converted to text»), comprobado en vivo en `cdda_test` | lo acepta (son 6 caracteres ASCII) | lo acepta |
| bytes que no son UTF-8 válido | rechaza con `22021` | **también** rechaza con `22021` (la base es UTF8; comprobado en vivo con `convert_from('\x…ff…', 'UTF8')`; libpq envía el parámetro como texto UTF8 [no verificado en vivo con un parámetro de `PQexecParams`]) | lo acepta |
| `NaN`/`inf` (si `JsonOut` los escribiera) | rechaza (`22P02`) | lo acepta | lo acepta |

La **única divergencia real `jsonb` frente a `text`** es `\u0000` (y los no finitos, que no se observaron). El UTF-8 inválido lo rechazaría igual una columna `text`; solo un archivo (o `bytea`) lo aceptaría.

Reglas:

- **Sanear el texto del jugador en la entrada** (servidor, al recibir nombre, inscripciones, notas, etiquetas…): quitar NUL y caracteres de control, rechazar UTF-8 inválido. Así nunca llega a `store`.
- La cola de reintentos de guardado de la **Task 8** clasifica la clase SQLSTATE **22** (`22P02`, `22P05`, `22021`, …) como **NO reintentable** con **alerta** (registro de error + auditoría): reintentar no cambia el texto y, sin esta regla, cada guardado posterior de ese personaje fallaría o la cola giraría, y se perdería todo el progreso desde el último guardado bueno. La fila existente no se toca (el `UPDATE` fallido no escribe nada).

## Sello de versión del guardado (foco de revisión 4)

Los cargadores de personaje y de objeto ramifican según el global `savegame_loading_version` (declarado en `savegame.cpp:88`, valor actual del motor `savegame_version = 39` en `savegame.cpp:81`): `Character::load` (`savegame_json.cpp:726`, calorías ≤ 31), carga de habilidades (`:1091`, ≤ 28), objetos (`:2972`, < 36), `Creature::load` (`:3968`, efectos < 31). Ese global sale de la **cabecera del `.sav`** (`chkversion`, `savegame.cpp:200-207`; `game::unserialize`, `:222-236`), **no** de `avatar::store` (que no escribe ninguna versión: `savegame_json.cpp:1366-1700` no contiene «version»), y `unserialize_master` / `unserialize_dimension_data` lo ponen a 0 (`savegame.cpp:1686`, `:1727`). Por tanto, al cargar un avatar desde la base el valor que rige es el que dejó la última lectura de archivo: tras actualizar el motor, o tras leer un archivo de versión vieja, un avatar de la base recibiría migraciones equivocadas o se las saltaría **en silencio**.

Reglas (**Ruling 12**):

- el sello se guarda en una **columna nueva** `characters.savegame_version integer` (migración `000004_character_engine_version`: nullable, `CHECK (savegame_version > 0)` cuando no es NULL) que añade la **Task 8**;
- `save_character`/`create_character` la escriben con `savegame_version` del motor; `alive_character` la devuelve;
- la **Task 10** fija `savegame_loading_version` al valor guardado antes de cada carga de admisión y lo restaura después (también si la carga lanza), y **niega la admisión** si la versión guardada es **mayor** que la del motor (un motor viejo no sabe leer un guardado nuevo). Una fila con NULL (anterior a la migración) se trata como [decisión de la Task 10: negar o asumir la versión actual].

## Alcance y lagunas

El veredicto cubre **solo lo que escribe `avatar::store`**. `game::serialize` guarda junto al jugador cosas que NO están en `avatar::store` (`savegame.cpp:139-162`): `kill_tracker` (`:140`), `stats_tracker`, `achievements_tracker` (`:142`) y los mensajes (`Messages::serialize`, `:162`); los objetos de misión viven en el archivo maestro (`active_missions`, `savegame.cpp:1707` al leer, `:1913` al escribir); la memoria del mapa se guarda aparte (`save_map_memory`, `game.cpp:9761`). Para cada uno, la Task 10/11 debe decidir:

| Dato | Hoy | Propuesta (a decidir por el usuario en la Task 10/11) |
|---|---|---|
| `kill_tracker`, `stats_tracker`, `achievements_tracker` | globales del juego (un jugador) | por personaje si se quieren logros por jugador; si no, se acepta que sean del mundo |
| mensajes (`Messages`) | globales | aceptar perderlos (registro de pantalla) |
| misiones (`active_missions` del maestro; el avatar solo guarda sus ids) | maestro del mundo | deben persistirse con el mundo y ligarse al personaje (`player_id`), o se pierden las misiones al reconectar |
| memoria del mapa | archivo aparte por avatar | persistir por personaje (sin ella el jugador «olvida» el mapa al reconectar) o aceptarlo |

**No se probó un avatar con una actividad en curso.** Los `uid` de objetos dentro de contenedores cambian en cada carga, y `item_location` resuelve un objeto contenido buscándolo por `uid` en el contenedor (`item_location.cpp:1018-1027`): si no lo encuentra registra «item_location UID not found in container contents» y apunta a `nowhere`. Una actividad guardada cuyo objetivo es un objeto dentro de un contenedor (p. ej. leer un libro de la mochila, recargar desde un cargador guardado) **perdería su objetivo en cada reconexión** [inferido del código, no probado]. La Task 10 necesita una prueba con una actividad activa.

Por eso «no pierde estado de juego» significa: no pierde nada de lo comprobado dentro de `avatar::store`; lo anterior queda abierto.

## Decisión

`characters.data` **se mantiene como `jsonb`**:

- el diff (a) es 0 en todas las ejecuciones: `jsonb` conserva el JSON del motor por valor (sin cambios de números, escapes ni UTF-8; sin duplicados);
- lo único que cambia es el orden de claves y los espacios, que el cargador del motor ignora (cargar desde PG = cargar el texto original);
- las dos diferencias del ciclo completo (`uid` anidados, orden de `traits`) son del motor (control (b)); con archivos se esperan igual [inferido, no probado con un archivo];
- `jsonb` rechaza en la propia escritura un JSON truncado (`22P02`) y deja la fila intacta, cosa que una columna `text` no haría;
- el único caso que `jsonb` rechaza y `text` aceptaría es `\u0000` (NUL en texto del jugador): se evita saneando la entrada (ver arriba);
- permite consultas/índices sobre campos (p. ej. `max((data->>'id')::int)` para los ids, `data->'location'`) para administración y para las Tasks 10-11.

No se necesita una columna `text` aparte. Si en el futuro hiciera falta la copia byte a byte (firma o hash del texto exacto del motor), `jsonb` no la da: habría que hashear el árbol canónico, no el texto. El sello de versión va en su propia columna (Ruling 12), no dentro de `data`.

## Lo que deben hacer las Tasks 8-10

**Task 8 (guardado):**

1. Hilo de BD con su `server_db`; el tick serializa y encola; el `UPDATE … where id=$2 and version=$3` exige **1 fila afectada**: 0 = conflicto de versión → **nunca sobrescribir**, registrar y alertar.
2. `pos_x/y/z` y `savegame_version` en el **mismo** `UPDATE` (el del plan no los incluye).
3. Errores de clase **22** (`22P02`, `22P05`, `22021`): no reintentables, con alerta; `08`/`57`: reintentables con la cola. Ninguno borra ni sobrescribe el último guardado bueno.
4. Un parámetro de texto de ≈ 55 KB va bien por `PQexecParams` (medido); `statement_timeout` es de 5 s y el peor `UPDATE` observado fue de 124 ms.
5. Migración `000004_character_engine_version` (Ruling 12) con sus `GRANT` y la matriz de `roles_test.sh`.

**Task 10 (admisión):**

1. **Validar antes de admitir**: `data` es un objeto con `id` (entero > 0), `name` (cadena), `location` (array de 3 enteros: `tripoint::serialize`, `savegame_json.cpp:4294`), `body` (objeto no vacío) y `skills` (objeto), con esos tipos; `'{}'` significa «personaje sin crear» y nunca se carga.
2. Solo el `SELECT` va en el hilo de BD; **`deserialize` en el hilo del tick** (ver «Tiempos»), en un avatar **nuevo** (sin id), dentro de `try/catch( JsonError / std::exception )`; si lanza, **descartar el avatar parcial** y negar la admisión sin tocar la fila.
3. Fijar y restaurar `savegame_loading_version` (Ruling 12); negar si la versión guardada es mayor que la del motor.
4. Tras cargar, comprobar invariantes (partes del cuerpo > 0, posición dentro del mundo, nombre no vacío).
5. **Ids: conservar el id guardado.** No reasignarlo: el id del avatar está referenciado por el propio guardado y por el mundo — `item_location` de tipo «en una persona» guarda `"character": who_id` (`item_location.cpp:416`) y lo resuelve con `g->critter_by_id( who_id )` (`:380-383`, «Failed to find item_location owner»); las misiones guardan `player_id` (`mission.h:325`; `savegame_json.cpp:3796`, `:3832`) en el maestro; los objetos tienen un campo `player_id` (`savegame_json.cpp:2965`) [uso no verificado]; los seguidores (`follower_ids`, `savegame_json.cpp:1630`, son ids de NPC) y los vínculos de facción de los NPC con el jugador [no verificado si guardan el id del avatar]. En su lugar: al arrancar y en cada admisión, subir `next_npc_id` por encima de `max((data->>'id')::int)` de los personajes del mundo (`select max((data->>'id')::int) from characters where world_id = $1`, barato con `jsonb`; las filas `'{}'` dan NULL y no cuentan) con `server_zone::raise_ids` (`server_zone.h:121`), y **negar la admisión** si el id coincide con el de una entidad viva (otro avatar o NPC).
6. **`next_item_uid` se sube siempre** por encima del `uid` máximo de los objetos del avatar cargado (los de nivel superior conservan su `uid` guardado y, sin subir el contador, un objeto nuevo podría repetirlo).
7. Prueba con un avatar con una **actividad activa** cuyo objetivo esté dentro de un contenedor (ver «Alcance y lagunas»).
8. Nada del co-op debe usar el `uid` de un objeto dentro de un contenedor como referencia persistente.

**Posición:** `data.location` (coordenadas absolutas en casillas) es lo que usa el motor al cargar; `pos_x/y/z` son una **copia** para consultas/administración escrita en el mismo `UPDATE`. Si discrepan, manda `data` (y se registra).

## Riesgos abiertos

- Tiempos medidos con Docker Desktop en Windows y una máquina con poca memoria libre; en producción (Linux, red real) hay que volver a medir (Task 11). Con n = 50 el p99 es el máximo y puede fijarlo la primera iteración en frío.
- Capacidad: 8 jugadores × ≈ 50 KB cada 30 s es poco volumen, pero cada guardado reescribe el valor entero (TOAST) y genera filas muertas para `autovacuum`. Detectar cambios por hash y no guardar si no cambió lo reduciría, pero **el determinismo de `store()` no está probado** (el orden de `traits` sale de un `unordered_set`; dos `store` seguidos podrían diferir): comprobarlo antes de usar un hash, y volver a medir en Linux.
- El tamaño (45-55 KB recién creado) crecerá con la partida (`jsonb` admite hasta ≈ 255 MB por valor).
- El mensaje exacto del `debugmsg` al cargar `'{}'` no se aisló (el autotest muestra el número de líneas); es irrelevante si la Task 10 nunca carga `'{}'`.
- Los rasgos aleatorios de `character_type::NOW` hacen que cada ejecución pruebe un personaje algo distinto (bueno para la cobertura, peor para comparar tamaños).
