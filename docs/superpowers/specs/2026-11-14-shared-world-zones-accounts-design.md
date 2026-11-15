# Mundo compartido con varias zonas, cuentas y personajes persistentes (entregas 1 a 3)

> **AVISO (2026-11-15): partes de este diseño quedan SUPERADAS por los hallazgos del gate de la entrega 1**
> (`2026-11-14-zones-gate-findings.md`): el esquema de fusión y división de zonas con histéresis y "nunca
> solapar" (geométricamente imposible), la zona ancla y la restricción "sin cambios de motor" (no puede
> mantenerse con el enfoque A). El diseño debe revisarse, tras las decisiones del usuario listadas en la sección
> "Cambios de diseño necesarios antes de planificar las entregas 2 y 3" de ese informe, antes de planificar las
> entregas 2 y 3. Nada más de este documento se ha cambiado.

Fecha: 2026-11-14
Estado: pendiente de aprobación
Amplía: `2026-11-14-persistent-coop-server-design.md` (visión general, pasos 1-4). El Paso 1 de aquel
diseño (servidor headless con reloj real) ya está integrado en `master` (c59315d). Este documento
detalla las **entregas 1, 2 y 3** del siguiente tramo. La **entrega 4 (cliente delgado)** tendrá su
propio diseño, y aquí solo se fijan los requisitos que impone sobre las tres primeras.

## Intención y por qué

Los jugadores deben **jugar dentro del mundo que sirve el servidor**, no en una partida local. Cada
uno entra con su cuenta y su personaje queda guardado en el servidor. Cuando están cerca se ven y
pueden ayudarse (si a uno lo atacan monstruos o NPC hostiles, el otro puede matarlos). Cuando se
separan, cada jugador sigue viendo su zona en tiempo real con las modificaciones del mundo, y al
volver a las mismas coordenadas pueden reencontrarse. El usuario dijo expresamente que lo que pase
entre jugadores separados le da igual mientras cada zona siga viva.

## Estado actual (verificado en el repo)

- El servidor corre el motor real sin ventana con **una sola zona** simulada: la "burbuja de realidad"
  de 11×11 submapas (`MAPSIZE`=11, 12 tiles por submapa = unos 132×132 tiles) centrada en un avatar
  provisional `__server_placeholder__`.
- `game` contiene por instancia: mapa, avatar, `critter_tracker`, olor, clima, eventos temporizados,
  gestor de facciones, `event_bus`, estadísticas y logros. Son globales y compartidos: `MAPBUFFER`
  (almacén de submapas), `overmap_buffer` (mapa general) y `calendar::turn` (`src/game.h:1146-1242`,
  `src/mapbuffer.h:95`, `src/overmapbuffer.h:747`, `src/calendar.h:142`).
- Existen serializadores JSON para `avatar`, `npc`, `monster` y `submap`
  (`src/savegame_json.cpp`: `avatar::serialize/deserialize`, `monster::serialize`, `npc::serialize`,
  `submap::store`).
- `get_avatar()` / `get_player_character()` se usan ~1.240 veces en 150 archivos, así que no se
  reescriben: se cambia **qué instancia** responde.
- El servidor corre con `test_mode = true` (heredado del motor, Ruling 8 del Paso 1). Cuatro trampas
  conocidas: `map_memory::load_submap` devuelve nullptr, `query_yn` responde siempre "no",
  `Character::dispose_item` siempre falla y `cata_assert(!test_mode)` en `uilist.cpp:438` se compila a
  nada en NDEBUG (un `uilist` alcanzado desde un paso colgaría el bucle).
- `game::load(world)` carga solo `world_saves.front()` (`src/game_io.cpp:313`), así que no sirve para
  restaurar varios personajes.

## Objetivos

**Entrega 1 — Prueba de viabilidad de varias zonas (GATE):**
1. Demostrar, en el servidor sin ventana, que dos instancias de `game` pueden coexistir en un proceso,
   cada una con su avatar, su mapa y sus monstruos, compartiendo `MAPBUFFER`, `overmap_buffer` y el
   calendario, y que el servidor puede avanzar ambas.
2. Medir su coste (memoria por zona adicional, tiempo por paso) y documentar qué pasa cuando dos zonas
   se solapan.

**Entrega 2 — Cuentas y personajes persistentes (servidor):**
3. Cuentas con nombre y contraseña; un personaje por cuenta, guardado en el servidor.
4. Al reconectar, el personaje reaparece con todo (posición, estadísticas, habilidades, rasgos, items,
   efectos).
5. Muerte: el personaje pierde todo lo recolectado y el jugador reaparece como personaje nuevo con los
   valores iniciales en una posición aleatoria segura del mundo.
6. Un cliente de prueba sin pantalla (`cataclysm-probe`) para verificarlo automáticamente.

**Entrega 3 — Gestor de zonas y acciones (servidor):**
7. Una zona por jugador o grupo de jugadores cercanos; las zonas se funden y se dividen según la
   distancia.
8. Acciones del jugador ejecutadas en el servidor: mover, esperar y atacar cuerpo a cuerpo.
9. Verificación de que un jugador cercano puede matar a los atacantes de otro.

## No objetivos

- Cliente delgado, renderizado de cliente, snapshots y deltas de mapa para la UI (entrega 4).
- Selector de mundos y seguridad de transporte (cifrado).
- Inventario, recoger, equipar y armas a distancia (tandas posteriores de la entrega 4).
- Pantalla de creación de personaje (la entrega 2 usa una plantilla fija del motor).
- Actividades largas con avance rápido (dormir, leer, craftear): corren en tiempo real, sin salto.
- Qué ocurre entre jugadores separados (el usuario lo declaró irrelevante).
- Simular casilla a casilla todo el mundo: el resto avanza de forma abstracta y se pone al día al
  cargarse (hordas y NPC viajeros por el mapa general; objetos y campos al cargar la zona).

## Anti-objetivos (sería un fracaso aunque compile)

- Que una criatura o NPC exista en dos zonas a la vez (duplicados al guardar).
- Que reconectar cree un personaje duplicado, pierda progreso o aparezca en otro sitio.
- Que un cliente decida resultados del mundo (el servidor es la única autoridad).
- Que la muerte de un jugador pare el servidor o abra un menú que cuelgue el bucle.
- Que se guarde la contraseña en claro en el disco del servidor.
- Que el juego de un solo jugador cambie (`do_turn.cpp` intacto; sin cabeceras del motor tocadas salvo
  decisión explícita aprobada).

## Restricciones

- Compilar sin errores ni warnings nuevos (`-Werror` activo); C++17; CMake + Ninja en MSYS2 UCRT64.
- Máquina de desarrollo: 8,9 GB de RAM y 4 núcleos. Compilar con `-j1` o `-j2`. **No editar cabeceras
  del motor** salvo necesidad demostrada (un cambio en `game.h` recompila ~500 objetos y es lo que más
  tiempo costó en el Paso 1).
- Un mundo por proceso. El servidor es el único que lee y escribe el guardado.
- Reloj real de 1 turno por segundo, sin acumular turnos atrasados.
- Los mensajes de `net_protocol.h` existentes siguen vigentes; los nuevos son aditivos.
- Por decisión del usuario, **sin seguridad de transporte en este tramo**: la contraseña viaja en claro
  por la red (aceptable solo en LAN/entornos de confianza); en el servidor se guarda solo un hash con sal.

## Enfoques considerados

- **A. Una zona por jugador o grupo, varias instancias de `game` en un proceso (elegido).** Se cambia la
  global `g` a la instancia de la zona que se procesa (RAII, espejo de `swap_map`); el avatar de cada
  jugador cambia con `swap_avatar` dentro de una zona compartida. Reutiliza el motor, un único mundo
  persistente. Riesgo: el motor nunca se ha usado así, de ahí el gate de la entrega 1.
- B. Un proceso por zona. Descartado: sincronizar submapas editados por ambos procesos y traspasar
  jugadores es más complejo y más lento.
- C. Todos los jugadores atados a una zona. Descartado por el usuario: quiere poder separarse.

## Diseño

### Zonas (entregas 1 y 3)

- Una **zona** = una instancia de `game` con su `map`, su `critter_tracker`, su olor, su clima y los
  avatares de los jugadores que contiene (uno o varios). El mundo (submapas, mapa general, calendario)
  es único y compartido.
- **Reloj:** cada segundo el servidor avanza **una sola vez** el calendario global y después procesa
  cada zona (`cambiar g a la zona`, procesar sus avatares con `swap_avatar`, monstruos, NPC, campos,
  vehículos, etc.). El `server_world::step()` actual avanza el calendario y procesa a la vez: se
  separa en `advance_world_clock()` (una vez) y `process_zone()` (por zona), conservando el orden del
  espejo de `do_turn`.
- **Qué es por zona y qué es global:** a confirmar con el gate de la entrega 1. Hipótesis: por zona van
  mapa, monstruos, olor, clima, eventos temporizados, facciones y estadísticas; globales van
  `MAPBUFFER`, `overmap_buffer` y el calendario. El **clima** debe ser único para el mundo (una zona
  maestra lo calcula y las demás lo copian cada turno) y las **facciones** y los eventos
  temporizados con efecto de mundo necesitan una política (se decide con el gate).
- **Geometría (hechos del motor):** una zona carga 132×132 tiles; la visión máxima del avatar es 60
  tiles. Dos zonas con centros a menos de 132 tiles **solapan submapas**, y un submapa cargado por dos
  zonas duplicaría sus monstruos y NPC. Por tanto: *ninguna criatura puede ser simulada por dos zonas*.
- **Fusión y división** (mi decisión; los números los afina el implementador con las medidas del gate):
  - Los avatares forman un grupo cuando están lo bastante cerca como para no solapar zonas separadas.
    Un grupo tiene una sola zona, con el mapa **centrado en el centro del grupo** (política propia de
    centrado; no se usa `update_map(u)` de un solo avatar).
  - Al fusionar, la zona sobrante se descarga guardando sus criaturas en `MAPBUFFER`, y la zona
    superviviente recarga su mapa. Al dividir, se hace lo contrario. Ambas operaciones son costosas y
    raras; se hacen **entre pasos**.
  - Se usa **histéresis** (umbral de fusión menor que el de división) para evitar oscilaciones.
  - **Riesgo abierto principal de la entrega 3:** existe una franja de distancias, aproximadamente
    entre 120 y 132 tiles, en la que dos avatares no caben cómodos en una sola burbuja pero sus zonas
    separadas solaparían. El implementador debe elegir y justificar un mecanismo (por ejemplo, tolerar
    el solape con propiedad exclusiva de las criaturas de la franja, o fusionar con un centrado que
    sacrifique visión trasera) y cubrirlo con una prueba. El gate de la entrega 1 documenta qué ocurre
    realmente al solapar.
- **Zona ancla:** con 0 jugadores conectados el mundo sigue avanzando (calendario, hordas y NPC
  viajeros de forma abstracta). Se conserva una zona ancla en el punto de aparición con el avatar
  provisional del Paso 1 (renombrado `observer`), para mantener un área viva y que el servidor siempre
  tenga al menos una zona. Se puede desactivar con `--no-anchor-zone`.
- **Presupuesto de tiempo:** el paso total (calendario + todas las zonas) debe caber en 1 s. El gate
  mide el coste por zona; si el paso total excede un umbral (por defecto 800 ms) se registra una
  advertencia en el latido y no se acumulan turnos atrasados.

### Cuentas y personajes (entrega 2)

- **Cuenta:** nombre + hash con sal de la contraseña (nunca en claro). Archivo
  `<mundo>/coop/accounts.json`. El nombre `__server_placeholder__` / `observer` y los nombres que el
  validador del motor rechace (`ensure_valid_file_name`) están reservados. Cuenta nueva con nombre
  inexistente la crea el servidor (mi decisión: evita un paso de administración); contraseña errónea se
  rechaza con un límite de intentos por conexión.
- **Personaje:** un archivo JSON por cuenta en `<mundo>/coop/characters/<cuenta>.json`, serializado con
  `avatar::serialize` y restaurado con `avatar::deserialize`. **No** se usa el `.sav` normal del motor:
  la guarda del Paso 1 (rechazar mundos con partidas de un jugador) sigue intacta.
- **Personaje nuevo:** plantilla fija del motor (`character_type::NOW`, "valores iniciales"). Pantalla de
  creación: fuera de alcance.
- **Reconexión:** el cliente se identifica por cuenta; el servidor recupera su personaje, lo coloca en su
  última posición guardada (que debe estar en una zona viva o crear una) y le devuelve el control. Nunca
  se duplica.
- **Desconexión (mi decisión, configurable):** el personaje permanece en la zona durante
  `--offline-grace-minutes` (default 5), sin actuar; pasado ese tiempo se guarda y se retira del mundo
  (si no queda nadie, la zona se descarga). Con `0` se retira al desconectar. Evita que un jugador
  ausente muera sin poder actuar y limita la memoria; al volver reaparece en el mismo sitio con todo.
- **Muerte:** al detectar `is_dead_state()` de un avatar tras procesarlo, el servidor: (1) deja el
  inventario del muerto en el suelo donde cayó (mi decisión; lo recogen otros jugadores; si el motor ya
  genera cadáver con objetos, se usa eso), (2) borra el archivo del personaje, (3) crea un personaje
  nuevo con la plantilla inicial en una posición aleatoria **transitable y segura** (tile de tierra, no
  agua profunda ni dentro de edificios cerrados, a distancia mínima de monstruos), y (4) notifica al
  cliente. El estado de muerte se maneja con un gancho propio del servidor: **no** se llama a
  `game::is_game_over()` para avatares reales porque abre pantallas (`bury_screen`, `query_yn`).
- **Guardado:** `accounts.json` y los personajes se escriben junto al guardado del mundo (autoguardado y
  al cerrar), entre pasos y de forma atómica (escribir a temporal y renombrar). Un fallo no corrompe el
  último guardado bueno.

### Acciones del jugador (entrega 3)

- **Mensajes nuevos** (aditivos sobre `net_protocol.h`; el detalle de campos y `#pragma pack` lo fija el
  implementador): `LOGIN`/`LOGIN_RESULT` (entrega 2), `PLAYER_ACTION` (entrega 3, confiable) con tipo
  `MOVE(dir)`, `WAIT`, `MELEE_ATTACK(dir)`, y `PLAYER_STATUS` (HP, posición, vivo/muerto) servidor →
  cliente para las pruebas.
- **Economía de acciones en tiempo real** (mi decisión): las acciones se ejecutan en el siguiente
  paso del servidor; cada avatar dispone de **como máximo un turno de movimientos por segundo** y los
  sobrantes se descartan (esperar no acumula acciones). Se admite una cola corta por avatar (máximo 2).
- Las acciones se implementan llamando directamente a la lógica del motor sobre el avatar del jugador,
  **sin pasar por ninguna ruta de menú o `uilist`**. Cualquier acción que necesite UI se difiere.
- **`test_mode`:** se mantiene durante estas tres entregas; la decisión de crear una marca
  `headless` dedicada (que exige tocar cabeceras del motor) se toma en el diseño de la entrega 4, que es
  donde afectan las cuatro trampas. Para que un `uilist` accidental no cuelgue el bucle en silencio,
  el servidor mide la duración de cada paso y, si uno pasa de un umbral (por defecto 30 s), aborta con
  un mensaje claro y sin guardar (el último guardado bueno se conserva).

### Cliente de prueba `cataclysm-probe`

- Ejecutable pequeño (solo con `NET=ON`) basado en `NetClient`, sin pantalla, para automatizar las
  verificaciones de las entregas 2 y 3: login, enviar acciones, leer `PLAYER_STATUS`. Se commitea en el
  repo (no es desechable). Lo cubre el diseño pero no la seguridad: no valida certificados porque no hay.

### Requisitos que la entrega 4 impone sobre estas entregas

- Poder pedir al servidor el estado de una zona en JSON (submapas, criaturas, avatares) para el
  snapshot y los deltas, reutilizando los serializadores del motor.
- Que `PLAYER_ACTION` sea extensible a más tipos sin cambiar la estructura base.
- Que cada avatar pertenezca a una zona identificable y que el servidor sepa qué zonas ve cada cliente.

## Verificación

**Entrega 1 (gate, no se avanza si falla):**
1. Con el servidor sin ventana, una segunda instancia de `game` se crea, se coloca un avatar a ≥ 400
   tiles del primero y se avanzan ambas zonas 60 turnos con el calendario avanzando **una vez por turno**
   (60 turnos de diferencia, no 120).
2. Un zombi colocado junto a cada avatar se mueve de forma independiente; ninguno aparece en la otra
   zona.
3. Ambas zonas escriben y leen del mismo `MAPBUFFER`: un cambio de terreno en una se ve tras recargar.
4. Guardar y recargar (proceso hijo, como el gate del Paso 1) restaura las dos zonas, sus avatares y
   los marcadores.
5. Se mide y se registra la memoria por zona adicional y el tiempo por paso (con y sin monstruos).
6. Se prueba el solape: dos zonas a menos de 132 tiles, y se documenta si hay duplicados o caídas.
7. El clima no diverge entre zonas (política validada).
8. Sin warnings, sin caídas, `exit 0`.

**Entrega 2:**
1. Crear cuenta, entrar, salir, volver a entrar con la misma cuenta: mismo personaje, posición, stats e
   items (comparación campo a campo, no solo del turno).
2. Contraseña errónea rechazada; nombre reservado rechazado; la contraseña no aparece en claro en
   `accounts.json`.
3. Reconectar tras reiniciar el servidor: el personaje persiste.
4. Muerte forzada: pierde los items (quedan en el suelo), reaparece con valores iniciales en un punto
   aleatorio válido; repetirlo varias veces con semillas distintas.
5. Desconexión: tras el periodo de gracia el personaje se retira y vuelve a aparecer igual.
6. El servidor no se cuelga ni abre menús al morir un avatar.

**Entrega 3:**
1. Dos cuentas cerca → una sola zona con dos avatares; dos cuentas lejos → dos zonas; acercarlas →
   fusión; alejarlas → división, sin duplicados de criaturas (conteo antes y después).
2. Una cuenta es atacada por monstruos; la segunda se acerca y los mata con `MELEE_ATTACK`; los ataques
   a la primera cesan.
3. El caso de la franja de solape tiene prueba propia.
4. La carga de varias zonas cabe en 1 s por paso en la medida del gate; si no, se reporta con números.
5. Los tres programas compilan sin warnings nuevos y `do_turn.cpp` sigue sin cambios.

## Riesgos

1. **Gate de la entrega 1:** dos `game` en un proceso nunca se ha probado (globales ocultos, estado
   estático, coste de construcción). Si falla, se vuelve a hablar con el usuario antes de rebajar el
   objetivo (por ejemplo, volver a una sola zona por grupo con jugadores atados).
2. **Franja de solape** entre fusión y división (descrita arriba).
3. **Memoria:** cada zona carga un mapa de 132×132; el servidor del Paso 1 usa ~840 MB con una. El gate
   mide la memoria por zona y fija el máximo de zonas simultáneas (`--players` ya limita a 8).
4. **`test_mode`** y las cuatro trampas: contenidas por no usar menús; resueltas en la entrega 4.
5. **Estado global dentro de `game`** que debería ser único (clima, facciones, eventos con efecto de
   mundo, NPC activos): política a decidir con el gate.
6. **Contraseñas en claro por la red** hasta que exista el cifrado (no objetivo aquí).

## Pendiente para el implementador

- Función exacta para construir y destruir una instancia de `game` sin recargar datos estáticos.
- Política de centrado del mapa y umbrales finales de fusión y división (con histéresis) según el gate.
- Política de clima, facciones y eventos temporizados entre zonas.
- Formato exacto de los structs de red, algoritmo de hash con sal (cualquiera estándar; sin dependencias
  nuevas pesadas) y límite de intentos de contraseña.
- Algoritmo de elección del punto de reaparición seguro.
- Qué hace el motor con el inventario de un avatar muerto (cadáver con objetos o no) y cómo conservarlo.
