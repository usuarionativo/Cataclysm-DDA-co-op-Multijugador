# I3 · Task 7 — Prueba de viabilidad de `jsonb` con un personaje real (puerta del plan)

Fecha: 2026-11-23 · Rama `infra-i3` · Código: `src/server_character_spike.cpp` (`--character-jsonb-spike`), `infra/engine-spike.sh` (`make -C infra engine-spike`).

## Veredicto

**PUERTA: PASA.** El ciclo `avatar::store` → columna `jsonb` de la tabla real `characters` → lectura → `avatar::deserialize` conserva todo el estado de juego comprobado. **Decisión: `characters.data` se queda como `jsonb`** (sin columna `text` aparte, sin cambio de esquema).

La escritura bloqueante **no** debe ir en el hilo del tick: en una de las dos ejecuciones completas el p99 de «serializar + UPDATE» fue de 128 ms (> 50 ms). Va en un hilo de base de datos (la regla de hilos de `server_db.h` ya lo exige).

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

Ambas diferencias son del **motor** y aparecen igual cargando desde un archivo (lo demuestra (b): dos cargas del mismo JSON dan `uid` distintos):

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

(Con 50 muestras el p99 por rango más cercano es el máximo.) La varianza entre ejecuciones es grande (la VM de Docker Desktop comparte una máquina con ≈ 3,4 GB libres). Ambas caben holgadamente en el tick de 1000 ms, pero la ejecución 2 rompe el objetivo de < 50 ms del plan en p99. Además, `server_db` puede bloquear hasta `statement_timeout` (5 s) + la ventana de keepalive si la base enmudece.

**Recomendación:** el guardado de personajes va en un **hilo de base de datos** (una `server_db` propia); el tick solo serializa (`store` ≈ 1-3 ms, p99 ≤ 12 ms; se puede hacer en el tick porque toca estado del juego) y encola el texto. La carga en la admisión (≈ 7-9 ms + lectura) también fuera del tick, aplicando el resultado en el tick.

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

## Decisión

`characters.data` **se mantiene como `jsonb`**:

- el diff (a) es 0 en todas las ejecuciones: `jsonb` conserva el JSON del motor por valor (sin cambios de números, escapes ni UTF-8; sin duplicados);
- lo único que cambia es el orden de claves y los espacios, que el cargador del motor ignora (cargar desde PG = cargar el texto original);
- las dos diferencias del ciclo completo (`uid` anidados, orden de `traits`) son del motor y ocurren igual con archivos;
- `jsonb` rechaza en la propia escritura un JSON truncado (`22P02`) y deja la fila intacta, cosa que una columna `text` no haría;
- permite consultas/índices sobre campos (p. ej. `data->'location'`) para administración y para la Task 11.

No se necesita una columna `text` aparte. Si en el futuro hiciera falta la copia byte a byte (firma o hash del texto exacto del motor), `jsonb` no la da: habría que hashear el árbol canónico, no el texto.

## Lo que deben hacer las Tasks 8-10

1. **Escritura fuera del tick** (Task 8/10): hilo de BD con su `server_db`; el tick serializa y encola; `UPDATE … where id=$2 and version=$3` con comprobación de 1 fila afectada (0 filas = conflicto de versión: no sobrescribir, registrar). Un fallo `22P02`/`08xxx`/`57xxx` no debe borrar ni sobrescribir el último guardado bueno.
2. **Validación antes de admitir** (Task 10, foco de revisión 4): antes de `deserialize`, comprobar que `data` es un objeto y tiene al menos `id`, `name`, `location`, `body` (con partes) y `skills`, con el tipo correcto; `'{}'` (fila nueva) significa «personaje sin crear» y se trata como tal, nunca se carga. Envolver la carga en `try/catch( JsonError / std::exception )`; si algo falla: **negar la admisión** y no tocar la fila. Tras cargar, verificar invariantes (partes del cuerpo > 0, posición dentro del mundo).
3. **Fuente de verdad de la posición**: `data.location` (coordenadas absolutas en casillas) es lo que usa el motor al cargar; `pos_x/y/z` son una **copia** para consultas/administración que se escribe en el mismo `UPDATE`. Si discrepan, manda `data` (y se registra). (Hoy el `UPDATE` del plan no actualiza `pos_*`: la Task 8 debe añadirlos al mismo `UPDATE`.)
4. **Ids**: tras cargar un personaje, el servidor debe subir el contador con `server_zone::raise_ids({ max(id)+1, … })` (o reasignar con `take_ids`/`assign_npc_id` y `setID(…, true)`) y comprobar que no hay otro avatar/NPC con ese id; cargar siempre en un avatar **nuevo** (sin id). Lo mismo para `next_item_uid` si se quieren conservar los `uid` de nivel superior.
5. **`uid` de objetos anidados**: no son persistentes entre cargas (comportamiento del motor). Nada del co-op debe usar `uid` de objetos dentro de contenedores como referencia persistente (p. ej. actividades guardadas con `item_location` por `uid`).

## Riesgos abiertos

- Tiempos medidos con Docker Desktop en Windows y una máquina con poca memoria libre; en producción (Linux, red real) hay que volver a medir (Task 11).
- El tamaño (45-55 KB recién creado) crecerá con la partida; `jsonb` admite hasta 255 MB por valor, pero cada guardado reescribe la fila entera (TOAST): con muchos jugadores y guardados frecuentes, vigilar la carga de escritura y el `autovacuum`.
- El mensaje exacto del `debugmsg` al cargar `'{}'` no se aisló (el autotest solo muestra el número de líneas); es irrelevante si la Task 10 nunca carga `'{}'`.
- Los rasgos aleatorios de `character_type::NOW` hacen que cada ejecución pruebe un personaje algo distinto (bueno para la cobertura, peor para comparar tamaños).
