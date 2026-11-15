# Servidor y clientes co-op en dos etapas, con cambios al motor

Fecha: 2026-11-15
Estado: pendiente de aprobación
Sustituye, en lo que se indica en "Qué sustituye", a `2026-11-14-shared-world-zones-accounts-design.md`.
Se apoya en `2026-11-14-zones-gate-findings.md` (informe del gate de varias zonas) y en
`2026-11-14-persistent-coop-server-design.md` (visión general).

## Decisiones del usuario que este diseño recoge

1. **Se levanta la restricción de no tocar el motor** (opción A del informe del gate).
2. **Orden aprobado:** Etapa 1 con una zona compartida por todos los jugadores; Etapa 2 con zonas separadas
   para que los jugadores puedan alejarse libremente; Etapa 3 con selector de mundos y seguridad.
3. **Archivos del motor que se pueden tocar** (lista nominal; lo que no figure aquí se vuelve a consultar):
   `game.h`, `game.cpp`, `game_io.cpp`, `savegame*.cpp`, `do_turn.cpp`, `handle_action.cpp`,
   `monster.cpp`, `monmove.cpp`, `npc.cpp`, `npcmove.cpp`, `character*.cpp`, `avatar.*`,
   `cached_options.*` y los puntos de uso de `test_mode`, `map.cpp`, `map.h`, `level_cache.h`, `mapbuffer.cpp`,
   `overmap*.cpp`, `overmapbuffer.cpp`, `sounds.cpp`, `explosion.cpp`, `mission.cpp`, `weather.cpp`,
   `sdltiles.cpp`, `cata_tiles.cpp`, `main.cpp`, `CMakeLists.txt` y los archivos nuevos del servidor, del cliente y
   de red. El juego de un solo jugador no debe cambiar de comportamiento: todo cambio se activa por un indicador
   del servidor o del cliente.
4. Pendientes de decidir más adelante: qué conjunto de gráficos (tileset) usar en el cliente (el repositorio solo
   trae `ASCIITileset` y `Larwick_Overmap`; los de sprites reales viven en otro repositorio y hay que revisar su
   licencia) y el mecanismo de seguridad de la Etapa 3.
5. **Primer juego mínimo (decidido por el usuario el 2026-11-15).** El hito 3 (servidor y clientes gráficos
   corriendo) se entrega primero con un alcance mínimo: el cliente gráfico soporta solo **mover, esperar y atacar
   cuerpo a cuerpo** y se dibuja con el tileset `ASCIITileset` que ya trae el repositorio. Inventario, recoger,
   soltar, equipar, usar, crafteo, armas a distancia, sprites reales y el resto de menús se añaden después, por
   tandas, sobre ese primer juego. Las revisiones de cada tarea **no** se aligeran.

## Qué se entiende por "final"

Un **servidor** que corre un mundo persistente en tiempo real y **clientes gráficos** (`cataclysm-tiles`) que se
conectan con su cuenta, ven el mismo mundo, se ven entre sí dentro del rango de visión, se ayudan a eliminar a
quienes los atacan, y al reconectar reaparecen como se fueron. La Etapa 1 ya entrega servidor y clientes
corriendo. Las etapas 2 y 3 completan separación libre, selector de mundos y seguridad.

## Qué sustituye

- Del diseño anterior queda **sustituida** la sección de zonas (fusión/división con histéresis y "nunca solapar",
  la zona ancla) y la restricción "sin cambios al motor". El resto (cuentas, personajes persistentes, muerte,
  acciones, cliente delgado) sigue vigente y se detalla abajo.
- Siguen en vigor las **deudas documentadas del gate** como primeras tareas de las etapas que las necesiten
  (ver Etapa 2).

## Enfoques considerados

- **Modificar el motor existente (elegido).** Reutiliza 600.000 líneas de lógica y 3.182 archivos de datos del
  juego. Costes: cada cambio de cabecera recompila ~500 archivos, y mantener los cambios frente a las
  actualizaciones del proyecto original da trabajo.
- **Escribir un motor nuevo.** Descartado: obliga a reescribir las reglas que usan los datos del juego o a cambiar
  de juego; son años de trabajo.
- **Una zona por jugador desde el principio.** Descartado como primer paso: el gate mostró que exige cambios de
  motor con riesgo propio. Pasa a la Etapa 2.

## Etapa 1 — servidor y clientes en una zona compartida

Todos los jugadores comparten una única zona (el recuadro de 132×132 tiles que el motor simula alrededor del
grupo). Regla de convivencia de la etapa: **los jugadores no pueden alejarse más de ~50 tiles entre sí**; la
zona se centra en el grupo. Es lo que el motor admite sin las reformas de la Etapa 2.

### Paso previo: prueba de viabilidad (gate E1-G)

Antes de construir nada encima hay que demostrar, en el servidor sin ventana, que **dos avatares humanos caben en
un mismo `game`**:
- indirección `swap_avatar` (espejo de `swap_map`, `src/current_map.h`) para que `get_avatar()`,
  `get_player_character()` y `get_player_view()` respondan al avatar que se procesa;
- el procesado por turno recorre todos los avatares (los bloques que hoy asumen un único avatar);
- **los monstruos y los NPC deben tratar al segundo avatar como objetivo** (hoy buscan "al jugador" mediante el
  avatar global): es el punto con más incertidumbre y se prueba explícitamente (un zombi cercano al avatar B y
  lejos del A debe perseguir y atacar a B);
- guardado y recarga de los dos avatares;
- el juego de un solo jugador sigue igual.
Si el gate falla, se vuelve a hablar con el usuario antes de seguir.

### Ordenación de los trabajos de la Etapa 1

1. **Indicador `headless` propio, en lugar de `test_mode`.** El servidor hereda `test_mode`, que cambia
   comportamientos del juego (`map_memory::load_submap` devuelve nulo, `query_yn` responde siempre "no",
   `Character::dispose_item` siempre falla, `cata_assert(!test_mode)` en `uilist.cpp` desaparece con NDEBUG).
   Se sustituye por un indicador dedicado que solo desactiva ventanas, sonido y menús, sin alterar reglas.
2. **Gate E1-G** (arriba).
3. **Cuentas y personajes en el servidor.**
   - Cuenta = nombre + hash con sal de la contraseña (nunca en claro en disco). Archivo `accounts.json` por mundo.
   - Un personaje por cuenta en un JSON propio (serializado con `avatar::serialize`), escrito dentro del guardado
     del mundo, **antes** de `g->save()`. Al arrancar, un escaneo obligatorio con `raise_ids` sobre todos los
     archivos de personaje, antes de crear la zona.
   - Personaje nuevo con la plantilla inicial del motor; pantalla de creación fuera de alcance.
   - Reconexión: mismo personaje, misma posición, sin duplicados. Desconexión: el personaje queda en el mundo,
     sin actuar, `--offline-grace-minutes` (por defecto 5) y luego se retira guardado.
   - Muerte: gancho propio del servidor (no pasa por `game::is_game_over()`, que abre pantallas); el muerto deja
     sus objetos en el suelo y el jugador reaparece como personaje nuevo, en un punto aleatorio seguro del mundo,
     a una distancia mínima de otros jugadores y de monstruos. Los nombres `__server_placeholder__` y `observer`
     quedan reservados.
   - `step` por avatar: curación y movimientos de avatares sin control, y reglas por personaje hoy omitidas
     (ahogamiento en pared, montura, robo de vehículo).
4. **Protocolo y acciones.** Mensajes nuevos aditivos sobre `net_protocol.h`: `LOGIN`/`LOGIN_RESULT`,
   `PLAYER_ACTION`, `WORLD_SNAPSHOT`, `MAP_DELTA`, `ENTITY_UPDATE`, `PLAYER_STATUS`, `CHAT`. Transporte ENet sin
   cambios en esta etapa (sin cifrado: la contraseña viaja en claro, aceptable solo en red de confianza).
   Acciones ejecutadas por el servidor llamando a la lógica del motor **sin menús**: primero mover, esperar y
   atacar cuerpo a cuerpo; después recoger, soltar, equipar, usar, comer y beber, craftear y armas a distancia.
   Las acciones se ejecutan en el siguiente paso del servidor; cada avatar dispone de un turno de movimientos por
   segundo y los sobrantes se descartan.
5. **Cliente gráfico delgado.** Se compila `cataclysm-tiles` (SDL2). Con un indicador de cliente:
   - no simula el mundo: su `game` local es una caché de dibujo alimentada por el servidor (submapas con
     `submap::store`, criaturas y avatares con sus serializadores JSON, personaje propio como copia);
   - el bucle del turno se sustituye por "esperar a la actualización del servidor, dibujar, enviar la entrada";
   - `handle_action` se intercepta en un punto central: cada acción soportada se envía al servidor en lugar de
     ejecutarse; las no soportadas se desactivan con un mensaje claro;
   - **alcance del primer juego (decisión del usuario):** las acciones soportadas son solo mover, esperar y atacar
     cuerpo a cuerpo; todo lo demás se desactiva con un mensaje claro y se añade en tandas posteriores;
   - los menús (inventario, mapa) leen la copia local del personaje (los menús de inventario llegan en una tanda
     posterior al primer juego);
   - se dibuja con el tileset `ASCIITileset` del repositorio (el tileset con sprites reales es una decisión
     pendiente para una tanda posterior) y se muestran los otros jugadores a la vista.
6. **Prueba de la etapa.** Servidor y dos clientes reales: conectan, se ven, uno es atacado y el otro lo ayuda,
   uno se desconecta y reconecta, otro muere y reaparece, y se reinicia el servidor sin perder nada.
   Más un cliente de prueba sin pantalla (`cataclysm-probe`) para automatizar todo esto.

### Deuda que la Etapa 1 hereda del gate

Se resuelve cuando se toque el código: `bool entered() const` en `zone_scope`, unificar `destroy()` con
`park_bubble()` y capturar `catch(...)`, mover los autotests y sus ganchos a su propio archivo, usar
`GetProcessMemoryInfo`, fallar rápido si el mundo de autotest ya existe y proteger `create()` con `scope_depth`.

## Etapa 2 — jugadores que se separan libremente

Cada trabajo con su propio gate (el informe del gate explica el motivo de cada uno):
1. **Sonido por zona** (`sounds.cpp`): hoy, con dos o más zonas, se pierde casi todo el ruido de combate.
2. **Guardado que no libere zonas vivas** (`mapbuffer.cpp`, `game_io.cpp`): `MAPBUFFER.save()` libera todo lo que
   queda fuera de la burbuja del `g` actual; el guardado de cierre pasa a "destruir y luego guardar" y se fija
   `enet_peer_timeout`.
3. **Propiedad exclusiva de criaturas en el solape** (`overmapbuffer.cpp`, `overmap.cpp`, `npc.cpp`,
   `monmove.cpp`): un NPC fue simulado por dos zonas a la vez; hordas y viaje de NPC necesitan una sola zona
   dueña.
4. **Zona con tamaño propio y recentrado incremental** (`map.h`, `level_cache.h`, `game.cpp`): hacer que cachés y
   `update_map` usen `my_MAPSIZE`; desplazamiento incremental de una zona fusionada. Estimación de alcance **no
   verificada** (ver informe, §11).
5. **Gestor de zonas con umbrales por margen:** fusionar a ≤ 30 tiles y dividir a ≥ 60 tiles, con histéresis;
   solape tolerado solo con propiedad exclusiva de criaturas.
6. **Misiones por avatar** (`mission.cpp`) y políticas de facciones, variables de eventos y NPC únicos que hoy
   solo se guardan desde la zona 0.
7. Medir, antes de dimensionar: el salto de 14 veces de `step_all()`, jugadores en movimiento (no solo avatares
   quietos) y el coste de recentrar.

## Etapa 3 — selector de mundos y seguridad

- **Selector de mundos:** un lanzador que arranca un proceso por mundo (un proceso sirve un solo mundo) y ofrece
  la lista al cliente; el cliente solo puede conectarse a los mundos ofrecidos.
- **Seguridad:** canal cifrado y autenticado por cliente. Mecanismo a decidir al llegar (el análisis previo apuntaba
  a TLS sobre TCP; a 1 turno por segundo el transporte lo permite). Hasta entonces, solo redes de confianza.
- Chat, lista de jugadores e indicadores de latencia en la interfaz del cliente.

## Restricciones transversales

- Compilar sin errores ni warnings nuevos (`-Werror` activo); C++17; CMake + Ninja en MSYS2 UCRT64.
- Máquina de desarrollo: 8,9 GB de RAM y 4 núcleos. Compilar con `-j1` (como mucho `-j2`). **Cada cambio de
  cabecera del motor recompila ~500 archivos**: agrupar los cambios de cabeceras al principio de cada trabajo.
- Un mundo por proceso. Solo el servidor lee y escribe el guardado.
- El juego de un solo jugador no cambia.
- Todo comportamiento nuevo se prueba con pruebas que pueden fallar (con una prueba de fallo comprobada), y los
  resultados no ejecutados se declaran como tales.

## Verificación por etapa

- **E1-G:** dos avatares en un `game`; un zombi persigue y ataca al segundo avatar; guardado y recarga; el juego
  de un jugador igual.
- **Etapa 1 (primer juego mínimo):** la prueba con dos clientes reales y el cliente de prueba descrita arriba, con
  el alcance del primer juego (mover, esperar y atacar cuerpo a cuerpo, tileset ASCII); autotests y el juego de un
  jugador sin regresiones; guardado con dos avatares; reinicio del servidor; sin warnings nuevos. Las demás
  acciones del cliente tienen su propia verificación en cada tanda posterior.
- **Etapa 2:** cada trabajo con su prueba (sonido con dos zonas, guardado sin pérdidas con zonas vivas, un NPC
  del solape simulado una sola vez, recentrado de un grupo que se mueve, pausa de guardado dentro de la
  tolerancia de ENet) y la prueba de dos clientes separándose y reencontrándose.
- **Etapa 3:** la lista de mundos, la conexión cifrada y la prueba completa de extremo a extremo.

## Riesgos

1. **Segundo avatar como objetivo de monstruos y NPC** (E1-G): el punto más incierto de la Etapa 1.
2. **Cliente delgado:** el alcance de la interfaz del juego es muy grande (menús, inventario, crafteo). Se
   entrega por tandas; cada acción no soportada se desactiva con un mensaje.
3. **Mantener los cambios frente al proyecto original:** documentarlos y mantenerlos detrás de indicadores.
4. **Tiempos de compilación** en la máquina de desarrollo (horas por cambio de cabecera).
5. **Tileset:** falta decidir cuál y revisar su licencia; mientras tanto se puede usar `ASCIITileset`.
6. **Etapa 2:** los cambios de sonido, guardado y propiedad de criaturas tocan el corazón del motor; cada uno con
   su gate, y si alguno falla se vuelve a hablar con el usuario antes de rebajar el objetivo.
7. **Contraseñas en claro** hasta la Etapa 3.

## Pendiente para el implementador

- Formato exacto de los mensajes de red y algoritmo de hash de contraseña (estándar, sin dependencias pesadas).
- Punto exacto de interceptación en `handle_action` y lista inicial de acciones soportadas.
- Mecanismo de actualización incremental del mapa del cliente (por submapas modificados).
- Algoritmo de elección del punto de reaparición seguro.
- Política de curación y movimientos de avatares sin control.
