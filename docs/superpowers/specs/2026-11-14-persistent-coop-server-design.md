# Servidor co-op persistente con mundo en tiempo real

Fecha: 2026-11-14
Estado: pendiente de aprobación
Reemplaza a: `2026-09-12-authoritative-world-server-design.md` (su plan
`2026-09-12-authoritative-world-server.md` se reutiliza y se amplía, no se
descarta).

## Intención y por qué

Jugar Cataclysm-DDA en co-op con un servidor dedicado que es dueño de un
mundo persistente. El mundo corre mientras el servidor esté encendido, aunque
no haya nadie conectado, para que los NPC y monstruos sigan actuando. Los
jugadores se conectan a mundos que sirve el servidor, cada uno con su cuenta,
y al reconectar vuelven exactamente como se fueron.

## Estado actual (verificado en el repo)

- `NetServer` es un relay ENet sin estado de juego (~180 líneas).
- Cada cliente simula su propio mundo completo; entre jugadores solo se ve un
  `@` cian dibujado sobre el mapa local (`net_coop.cpp`).
- `cataclysm-server` no linkea el motor (`cataclysm-common`).
- Solo hay 3 usos reales de `g->u`, todos dentro de `get_avatar()`,
  `get_player_character()` y `get_player_view()` (`game.cpp:11482-11496`).
- Nada del plan de septiembre está implementado.

## Objetivos

1. El servidor corre el motor real sin ventana, con un único mapa,
   calendario y guardado por mundo.
2. Reloj real: el servidor avanza **1 turno por segundo** de forma
   continua. Los NPC y monstruos actúan siempre. Las acciones de cada
   jugador se aplican al llegar.
3. El servidor sirve una carpeta de mundos. El cliente pide la lista al
   conectar y elige uno. No puede crear mundos.
4. Cada jugador tiene una cuenta. Al reconectar, su personaje reaparece en la
   misma posición con todo: estadísticas, habilidades, rasgos, items, efectos.
5. Muerte: el personaje pierde todo y el jugador reaparece con un personaje
   nuevo, con los valores iniciales, en una posición aleatoria del mundo.
6. Clientes delgados: no generan ni simulan mundo propio, solo dibujan lo que
   manda el servidor y envían input.

## No objetivos

- **Seguridad de transporte** (TLS/cifrado): se pospone por decisión del
  usuario. Ver "Cuentas" para lo que eso implica.
- Que los clientes creen o administren mundos.
- Cambiar el modo single-player.
- Un cliente web o móvil.

## Anti-objetivos (sería un fracaso aunque compile)

- Que el mundo se congele sin jugadores conectados.
- Que dos simulaciones compitan por la verdad (el cliente nunca decide
  resultados del mundo).
- Que reconectar cree un personaje duplicado o pierda progreso.
- Que jugar sin `--connect` cambie de comportamiento.

## Restricciones

- Compilar sin errores ni warnings nuevos en `cataclysm`, `cataclysm-tiles`
  y `cataclysm-server` (regla de `CLAUDE.md`).
- C++17, CMake + Ninja en MSYS2 UCRT64, ENet/UDP ya integrado, Catch2.
- `NET_MAX_CLIENTS` (2-8 jugadores) ya definido en `net_protocol.h`.
- Los mensajes `HANDSHAKE`, `PING`, `PONG`, `PLAYER_STATE` actuales siguen
  vigentes; los cambios son aditivos.

## Enfoques considerados

- **A. Servidor headless con el motor completo (elegido).** Reutiliza mapgen,
  IA de NPC/monstruos y reglas. Requiere sustituir el avatar único por un
  registro de personajes con cambio temporal de contexto. El usuario delegó
  la decisión técnica; es mi elección.
- B. Servidor ligero + reconciliación en cada cliente. Descartado: son dos
  simulaciones, desync crónico, y los NPC no correrían sin clientes.
- C. Reescribir separando simulación y render. Descartado: ~500k líneas
  acopladas, proyecto de años.

Transporte: se mantiene ENet por ahora. El análisis previo recomendaba TLS
sobre TCP para cuando se aborde la seguridad; queda como trabajo futuro y la
capa de red debe quedar aislada para poder cambiarla.

## Diseño

### Servidor

- Proceso `cataclysm-server` linkea `cataclysm-common` y arranca el motor sin
  ventana reutilizando `test_mode` (guard existente) y la secuencia de
  `tests/test_main.cpp:95-172`.
- Un bucle de reloj real llama al avance de turno 1 vez por segundo,
  independientemente de si hay jugadores. Si el servidor se atrasa, no
  acumula turnos pendientes: avanza uno por iteración (decisión mía; evita
  ráfagas tras un bloqueo).
- Carpeta de mundos configurable (`--worlds <dir>`). Cada subcarpeta es un
  mundo. El servidor carga todos los mundos de la lista o solo los indicados
  por argumento (decisión de implementación abierta, ver "Pendiente").
- Solo el servidor lee y escribe el save. Guardado periódico y al cerrar.

### Avatar por cliente

- Indirección `current_avatar` / `swap_avatar`, espejo exacto del patrón
  existente `current_map` / `swap_map` (`src/current_map.h`). Mientras se
  procesa la acción de un cliente, `get_avatar()` devuelve su personaje.
- Registro de personajes autoritativos, uno por cuenta.
- Personaje desconectado: queda en el mundo, visible y vulnerable, sin
  actuar. Es coherente con un mundo vivo; el usuario no objetó. Esta
  decisión es mía y se puede cambiar a "desaparece al desconectar".

### Cuentas

- Una cuenta = nombre + contraseña. El servidor guarda un hash de la
  contraseña, no el texto.
- Sin seguridad de transporte, **la contraseña viaja en claro por la red**.
  Es aceptable solo en LAN o entornos de confianza, hasta que se agregue
  TLS. Debe documentarse así en `Guia.txt`.
- Una cuenta pertenece a un mundo: cada mundo guarda sus propios personajes.
- Un cliente nuevo con nombre inexistente crea la cuenta (decisión mía; evita
  un paso de administración). Un nombre existente con contraseña incorrecta
  se rechaza.

### Reconexión y muerte

- Reconectar: el personaje persiste completo en el save del mundo
  (posición, estadísticas, habilidades, rasgos, items, efectos) y el cliente
  retoma el control de ese mismo personaje. Nunca se duplica.
- Muerte: se descartan items y progreso. Se crea un personaje con los
  valores iniciales y se coloca en una posición aleatoria **transitable y
  segura** del mundo (decisión mía: no dentro de paredes ni del agua
  profunda). El personaje muerto no deja cuerpo recuperable salvo lo que el
  motor ya haga al morir (corpse e items en el suelo).

### Protocolo (aditivo sobre `net_protocol.h`)

- `LOGIN` / `LOGIN_RESULT`: cuenta y contraseña; resultado y razón.
- `WORLD_LIST` / `WORLD_SELECT`: mundos disponibles y elección.
- `PLAYER_ACTION` (confiable): acción discreta del jugador.
- `WORLD_SNAPSHOT` (confiable): área visible completa al entrar o reconectar.
- `MAP_DELTA` (confiable): cambios de terreno en el área visible.
- `ENTITY_UPDATE`: posición/HP de personajes, NPC y monstruos visibles;
  aparición y desaparición por canal confiable, el resto no confiable.
- `PLAYER_DIED`: aviso de muerte y reaparición.

### Cliente

- En modo `--connect` no genera ni simula mundo propio. Su `map` es solo una
  caché de render alimentada por snapshot y deltas.
- Pantalla de selección de mundo tras iniciar sesión.
- El input se envía como `PLAYER_ACTION`; la UI actual (ncurses/tiles) no
  cambia.
- Single-player sin `--connect`: intacto.

## Orden de trabajo (cada paso con su propio plan)

1. Servidor headless + reloj real + carga de mundos. **Gate bloqueante:** si
   el motor no corre sin ventana, se vuelve a hablar con el usuario antes de
   seguir.
2. Registro de avatares, cuentas, reconexión, guardado y muerte.
3. Protocolo y cliente delgado (snapshot, deltas, entidades, input).
4. Selector de mundos en el cliente.
5. (Futuro, no incluido) seguridad de transporte.

## Verificación

1. El motor arranca headless, genera/carga submaps y avanza el calendario.
2. Con 0 clientes, tras N segundos el calendario avanzó N turnos y los
   NPC/monstruos cambiaron de posición.
3. Un cliente se conecta, elige mundo, se mueve y ve el resultado.
4. Dos clientes ven el mismo mundo y se ven entre sí.
5. Un cliente se desconecta y reconecta: misma posición, mismos items y
   estadísticas, sin duplicado.
6. Reconexión tras reinicio del servidor: el personaje sigue ahí (guardado).
7. Muerte: pierde items, reaparece con valores iniciales en posición
   aleatoria válida.
8. Contraseña incorrecta se rechaza.
9. Single-player sin `--connect` idéntico a antes.
10. Los 3 targets compilan sin warnings nuevos.

## Riesgos

1. **Motor headless** (bloqueante): el motor nunca se probó sin ventana; el
   plan lo valida primero.
2. **Avatar único (`g->u`)**: mitigado con `swap_avatar`. Código del motor
   que guarde referencias al avatar entre turnos puede fallar con varios
   personajes; se detecta en pruebas con dos clientes.
3. **Carga del servidor**: el reloj real simula todo el tiempo y varios
   submaps cargados a la vez; se mide antes de cerrar el paso 1.
4. **Contraseñas en claro** hasta que exista TLS.

## Pendiente para el implementador

- Si el servidor sirve todos los mundos de la carpeta a la vez o uno por
  proceso (mi inclinación: todos a la vez solo si el paso 1 demuestra que el
  motor tolera varias instancias; si no, un mundo por proceso y un lanzador).
- Formato exacto de los structs de red (`#pragma pack`, tamaños).
- Política de limpieza de personajes abandonados (fuera de alcance aquí).
