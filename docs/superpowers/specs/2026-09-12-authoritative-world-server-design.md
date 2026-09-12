# Subsistema 1 — Mundo autoritativo en servidor

Fecha: 2026-09-12
Estado: aprobado para plan de implementación

## Contexto

El proyecto es Cataclysm-DDA, actualmente en un estado de co-op "Fase 2"
(`Guia.txt`, `net_server.cpp`, `net_client.cpp`, `net_coop.cpp`,
`net_protocol.h`, `server_main.cpp`). Ese estado actual **no** es
autoritativo:

- Cada cliente corre su propia partida completa e independiente: su propio
  `map`, `overmapbuffer`, save, NPCs e inventario.
- El servidor (`NetServer` en `net_server.cpp`) es un relay puro sobre ENet:
  no tiene ningún estado de juego, solo reenvía paquetes `PLAYER_STATE`
  (posición + HP) entre clientes cada ~10 turnos.
- Lo único visible entre jugadores es un `@` cian dibujado por encima del
  mapa local de cada cliente (`net_coop.cpp::register_draw_callback`),
  sin relación real con el mundo del otro jugador.

El objetivo del proyecto completo es convertir esto en un modelo cliente-
servidor autoritativo real: un único mundo compartido, con el servidor como
única fuente de verdad de mapa, NPCs, items e inventarios, y los clientes
como front-ends de renderizado + input.

Ese objetivo completo se decidió dividir en 4 subsistemas independientes,
porque cada uno tiene su propio diseño y riesgo, y los últimos tres dependen
del primero:

1. **Mundo autoritativo en servidor** ← este documento
2. NPCs autoritativos + timer de movimiento libre
3. Sincronización de items en el mapa
4. Inventario de jugador autoritativo/persistente

Este spec cubre **solo el subsistema 1**. Los subsistemas 2-4 quedan fuera
de alcance y se diseñarán por separado una vez validado este.

## Objetivo de este subsistema

Que el servidor sea dueño de un único mapa/overmap/calendario real y
compartido, y que los clientes controlen personajes dentro de ese mundo
por red, en vez de simular cada uno su propio mundo.

Explícitamente fuera de alcance en este subsistema:
- IA o movimiento autoritativo de NPCs (siguen como están hoy: ausentes o
  simulados localmente por cada cliente sin autoridad del servidor).
- Sincronización de items en el mapa.
- Inventario autoritativo/persistente en servidor.
- Cualquier UI gráfica en el proceso servidor (queda headless, como hoy).

## Decisión de arquitectura

Se evaluaron 3 enfoques:

- **A — Servidor headless reutilizando el motor completo (elegido).** El
  servidor corre una instancia real de `game`/`map`/`overmapbuffer`/
  `calendar` sin backend gráfico. Reutiliza toda la lógica de simulación
  existente (mapgen, reglas de juego). Requiere reemplazar el patrón de
  singleton "un solo jugador global" (`g->u`, `get_avatar()`) por un
  registro de personajes autoritativos, uno por cliente conectado.
- **B — Servidor liviano + reconciliación en cada cliente.** Descartado:
  cada cliente seguiría simulando su propio mundo y "corrigiendo" contra el
  servidor. Esto no es autoritativo — son dos simulaciones compitiendo por
  la verdad, con parches de reconciliación. Es la receta para desync
  crónico, exactamente lo que el proyecto busca evitar.
- **C — Reescritura completa separando motor de simulación y de render.**
  Descartado para este proyecto: sobre ~500k líneas fuertemente
  acopladas, es un proyecto de años, no una fase.

## Arquitectura

**Proceso servidor** (`cataclysm-server`, ya existe como target en
`src/CMakeLists.txt`, actualmente linkea `cataclysm-common` — la misma
librería objeto que compila `game.cpp`, `map.cpp`, `overmap.cpp`, etc.):

- Posee una única instancia de `map`, `overmapbuffer`/`mapbuffer` y
  `calendar::turn` — un solo mundo, un solo save.
- Mantiene un registro de personajes autoritativos (uno por cliente
  conectado), reemplazando el singleton `g->u`.
- No abre ninguna ventana ncurses/SDL. Sigue siendo headless, como hoy.
- Es el único proceso que lee/escribe el save del mundo compartido.

**Proceso cliente** (`cataclysm` / `cataclysm-tiles`, targets existentes):

- Deja de generar/simular su propio `map`/`overmapbuffer`.
- Envía acciones del jugador (moverse, atacar, usar item, etc.) al
  servidor por el canal confiable de ENet.
- Recibe del servidor los deltas de mundo relevantes (terreno visible,
  posiciones/HP de otros personajes) y los aplica a una caché de render
  local.
- Sigue usando su renderer actual (ncurses o tiles) sin cambios visibles
  para el jugador, solo cambia de dónde saca los datos que dibuja.
- Ya no mantiene un save de partida propio para el mundo compartido; solo
  configuración local (keybinds, opciones de UI).

**Flujo de datos (por acción del jugador):**

```
Cliente: input de acción (mover / atacar / usar item)
   → NET_CHANNEL_RELIABLE → Servidor
Servidor: valida y aplica la acción sobre el Character autoritativo + map real
Servidor: avanza calendar si corresponde
Servidor: calcula delta de terreno/entidades visibles por cada cliente afectado
Servidor: emite MAP_DELTA / ENTITY_UPDATE (uno por cliente, según su radio visible)
Cliente: aplica los deltas a su caché de render local
Cliente: redibuja con su UI existente
```

Los mensajes de posición/HP de alta frecuencia (`PLAYER_STATE`, ya
existente en `net_protocol.h`) se mantienen en el canal no confiable, igual
que hoy — son tolerantes a pérdida de paquetes.

## Extensión de protocolo de red

Se extiende `net_protocol.h` (no se reemplaza — los mensajes `HANDSHAKE`,
`PING`/`PONG`, `PLAYER_STATE` actuales siguen vigentes) con nuevos tipos:

- `PLAYER_ACTION` (cliente → servidor, confiable): acción discreta del
  jugador con los parámetros mínimos necesarios (tipo de acción, dirección
  o tile objetivo, ítem involucrado si aplica).
- `MAP_DELTA` (servidor → cliente, confiable): cambios de terreno en el
  área visible del cliente desde el último delta enviado.
- `ENTITY_UPDATE` (servidor → cliente, no confiable salvo aparición/
  desaparición de entidad): posición/HP de personajes y criaturas visibles.
- `WORLD_SNAPSHOT` (servidor → cliente, confiable, solo al conectar/
  reconectar): estado completo del área visible inicial, para no depender
  de deltas acumulados desde cero.

El detalle exacto de los structs (`#pragma pack`, tamaños de campo) se
define en el plan de implementación, no en este spec — es detalle de
implementación, no de arquitectura.

## Manejo de errores y casos borde

- **Reconexión:** el cliente se identifica por nombre de jugador (igual
  que hoy en el `HANDSHAKE`). Si el servidor tiene un personaje
  autoritativo ya existente con ese nombre, el cliente retoma el control
  de ese mismo personaje — no se crea uno duplicado.
- **Pérdida de paquetes:** las acciones (`PLAYER_ACTION`) van por canal
  confiable, por lo que no se pierden ni se reordenan (ENet lo garantiza
  en ese canal). Los deltas de posición de alta frecuencia pueden perderse
  sin problema porque el siguiente delta los reemplaza.
- **Desconexión de un cliente:** su personaje autoritativo queda "en
  pausa" en el mundo del servidor (no se elimina, no actúa) hasta que
  reconecte. El comportamiento exacto (cuánto tiempo queda un personaje
  desconectado antes de considerarlo abandonado) se define en el
  subsistema de guardado cooperativo (subsistema 4), fuera de alcance acá.
- **Modo single-player:** jugar sin `--connect` (sin servidor) debe seguir
  funcionando exactamente igual que hoy, sin ningún cambio de
  comportamiento ni de código en ese camino.

## Riesgos técnicos

**Riesgo 1 (bloqueante — validar primero):** nunca se probó instanciar
`game`/`map`/`overmapbuffer` completamente headless, sin ninguna ventana
ncurses/SDL real en el proceso. El motor de CDDA mezcla lógica de
simulación con código de dibujo en varios puntos. Si `game::setup()` y la
carga/generación de submaps no pueden correr sin una ventana real, todo el
Enfoque A queda invalidado y hay que reconsiderar el enfoque B (con sus
problemas conocidos) u otro diseño.

*Mitigación:* la primera tarea del plan de implementación debe ser un
spike aislado que instancie el motor headless y confirme que puede generar
un mapa, cargar submaps y avanzar el calendario sin abrir ninguna ventana.
No se debe construir nada del resto del subsistema hasta confirmar esto.

**Riesgo 2:** `g->u` / `get_avatar()` se usa como singleton en miles de
puntos del código (confirmado en el propio `CLAUDE.md` del proyecto, tabla
de compatibilidad multijugador: "Player instance | Singleton (g->u) |
REQUIERE CAMBIO"). No se elimina el singleton en todo el código.

*Mitigación:* mecanismo de "context switch" — mientras el servidor procesa
la acción de un cliente puntual, rebindea temporalmente qué personaje
responde a `g->u`/`get_avatar()` al personaje autoritativo de ese cliente.
El resto del código single-player sigue funcionando sin modificarse para
la mayoría de los casos.

**Riesgo 3 (menor):** rendimiento del servidor al mantener cargados y
simulados los submaps visibles de varios jugadores simultáneamente. Dado
el ritmo por turnos de CDDA y el tamaño esperado de partida (2-8
jugadores, según `NET_MAX_CLIENTS` ya definido en `net_protocol.h`), no se
espera que sea un cuello de botella real, pero se valida con pruebas de
carga básicas antes de cerrar el subsistema.

## Testing / verificación

1. **Spike de validación (riesgo 1):** motor headless genera mapa, carga
   submaps y avanza calendario sin ventana real. Gate obligatorio antes de
   seguir.
2. **Un solo cliente conectado:** se mueve, el servidor aplica la acción
   sobre el mapa real y el cliente ve reflejado el cambio vía `MAP_DELTA`.
3. **Dos clientes conectados:** el segundo cliente que conecta ve el mismo
   mundo que generó/modificó el primero (prueba directa de que es un
   mundo compartido y no una copia independiente).
4. **Reconexión:** un cliente se desconecta y vuelve a conectar con el
   mismo nombre; recupera el mismo personaje, no uno nuevo.
5. **Regresión single-player:** partida sin `--connect` funciona idéntico
   a antes de este cambio.
6. **Compilación:** `cataclysm`, `cataclysm-tiles` y `cataclysm-server`
   compilan sin errores ni warnings nuevos (regla de CLAUDE.md).

## Fuera de alcance (recordatorio)

NPCs autoritativos + timer, sincronización de items en el mapa, e
inventario autoritativo son subsistemas 2, 3 y 4 respectivamente. Se
diseñan como specs separados una vez que este subsistema esté validado e
implementado, porque todos dependen de que el servidor ya sea dueño real
del mapa.
