# Infraestructura primero: base de datos, gateway y servidor contenerizado

Fecha: 2026-11-22. Estado: aprobado por el usuario (ver §7).
Entrada: `C:\Users\yo\Desktop\Cataclysm-DDA-master\PROMPT_cdda_multiplayer.md` (el "prompt"), más las decisiones
ya tomadas en `2026-11-15-two-stage-engine-changes-design.md`.

## 1. Intención

Convertir el servidor co-op actual (motor sin pantalla, tiempo real, ENet, archivos de guardado) en el sistema
del prompt: un servidor **contenerizado con toda su información** (cuentas, personajes, mundos, reloj), al que los
jugadores se conectan con un **cliente nativo que instalan con MSYS2**. El usuario pidió reordenar el trabajo para
hacer **la infraestructura primero** y dejar el cliente gráfico y la prueba de varios avatares para después.

Por qué: el usuario quiere el sistema completo del prompt (cuentas con base de datos, varios mundos, servidor en
Docker) y no solo un prototipo que corre en su PC.

## 2. Objetivos, no objetivos, antiobjetivos

**Objetivos**
- `docker compose up` levanta PostgreSQL, Redis, migraciones y gateway; después, también el motor.
- Cuentas (registro y login con contraseña hasheada), sesiones, lista de mundos, un personaje vivo por cuenta y
  mundo, todo en PostgreSQL.
- Un jugador entra con su cuenta, el servidor le entrega un ticket de entrada y el motor lo admite y carga **su**
  personaje desde la base de datos.
- Reiniciar el contenedor del motor no pierde cuentas ni personajes.
- El motor corre dentro de un contenedor Linux.

**No objetivos (por ahora)**
- Cifrado del canal (TLS/DTLS): el usuario lo pospuso expresamente. El diseño deja el punto de enganche.
- Chat, equipos, PvP, comercio (fases 6 del prompt): después.
- Multi-bubble de producción (fase 8): ya hay prototipo; no se toca en esta etapa.
- Cliente gráfico y prueba de dos avatares: se reanudan después de esta etapa (ver §6).
- Observabilidad (Prometheus/Grafana) y world-manager dinámico: más adelante.

**Antiobjetivos** (esto sería fracaso aunque "funcione"): perder personajes al reiniciar; que el juego de un solo
jugador cambie de comportamiento; que el motor deje de compilar con MSYS2 (el cliente depende de eso); contraseñas
guardadas en claro.

## 3. Restricciones

- Máquina del usuario: Windows 10 Home, 8,9 GB de RAM, **13 GB libres en C**, 4 núcleos; Docker Desktop instalado
  pero apagado; WSL2 presente; sin Go, psql, Redis, protoc ni make en el host.
- Compilar el motor solo con `-j1`; cada cambio de cabeceras tarda 1-2 horas. Todo cambio de motor se hace detrás
  de banderas para no alterar el juego de un jugador.
- El cliente se compila con MSYS2 (UCRT64) en Windows; el servidor es Linux en contenedor. **Misma fuente, mismo
  protocolo y mismos datos** (`data/`): el protocolo lleva versión y el servidor rechaza clientes incompatibles.
- Lista de archivos del motor que se pueden tocar: la ya aprobada (diseño del 2026-11-15) más `creature_tracker.*`.
  Cualquier otro requiere preguntar.
- Licencia CC BY-SA 3.0 se mantiene.

## 4. Enfoques considerados

1. **A. Todo en Docker, motor incluido, desde el inicio.** Cumple el prompt al pie de la letra, pero compilar el
   motor en contenedor con 8,9 GB y 13 GB de disco es lento y nunca se ha probado. Descartado como *primer* paso.
2. **B. Servicios en Docker primero, motor nativo hasta que el resto funcione, y luego el motor en Docker.**
   Elegido por el usuario. Mantiene el motor que ya compila y pasa pruebas y deja la dockerización del motor como
   fase propia con su criterio de aceptación (el usuario aclaró que el servidor, motor incluido, termina
   contenerizado).
3. **C. Sin Docker, con programas nativos.** Descartado: contradice el prompt y duplicaría trabajo.

## 5. Arquitectura y decisiones del diseño (mis llamadas, el usuario las revisa)

```
 Cliente nativo (MSYS2)                   Docker Compose
 ┌────────────────┐  HTTP (REST)   ┌──────────┐   ┌────────────┐   ┌───────┐
 │ login, mundos  │───────────────►│ gateway  │──►│ PostgreSQL │   │ Redis │
 │                │◄── ticket ─────│ (Go)     │──►│            │   │       │
 └───────┬────────┘                └──────────┘   └─────┬──────┘   └───────┘
         │ ENet (juego en tiempo real, con ticket)       │ libpq
         ▼                                               │
 ┌────────────────────────────────────────────────────────┴──┐
 │ world-engine (cataclysm-server): tick real, avatares,     │
 │ guarda personajes/reloj/auditoría en PostgreSQL; mundo     │
 │ (submapas, overmaps) en un volumen Docker                 │
 └───────────────────────────────────────────────────────────┘
```

- **Rol del gateway (mi llamada):** autentica y entrega un **ticket de entrada** de corta vida; **no** hace de
  proxy del tráfico de juego. El juego va directo cliente → motor por ENet, que ya existe y funciona. Razón: un
  proxy sumaría latencia y una pieza más en el camino de cada paso de 1 s. Consecuencia: el motor valida el ticket
  (firma compartida con el gateway) y el tráfico de juego queda sin cifrar hasta la etapa de seguridad.
- **Gateway en Go** (el prompt lo sugiere): REST sobre HTTP, contraseñas con argon2id, JWT corto + refresh, límite
  de mensajes. Se compila **dentro de Docker** (no hace falta Go en el host).
- **Qué va a PostgreSQL ahora (mi llamada):** `accounts`, `sessions`, `worlds`, `world_clock`, `characters` (con
  índice único parcial "un personaje vivo por cuenta y mundo"; el JSON de `Character::serialize` en `data`) y
  `audit_log`. **Los blobs del mundo (submapas y overmaps) siguen como archivos en un volumen Docker** al principio:
  son lo más voluminoso y lo más invasivo de mover (`MAPBUFFER`). Las tablas `submaps` y `overmaps` del prompt
  quedan definidas en una migración posterior, no implementadas ahora. Esto cuenta como "toda la información en el
  contenedor": datos en volúmenes de Docker.
- **Acceso del motor a la base de datos (mi llamada):** el motor usa `libpq` (API C, está en MSYS2 y en Linux),
  solo para personajes, reloj y auditoría, con las escrituras críticas inmediatas y el resto por lotes cada N s.
- **Seguridad pospuesta:** las contraseñas viajan en claro por HTTP local (documentado). Lo que sí se hace ya:
  hash argon2id al guardar y tickets firmados.
- **Muerte y reaparición:** ya decididas por el usuario (pierde todo, reaparece con valores iniciales en posición
  aleatoria válida del mundo); esta etapa solo guarda el estado `dead` y deja el hueco para el spawn (fase 7).

## 6. Fases (reordenadas) y criterios de aceptación

Cada fase espera la aprobación del usuario antes de empezar.

- **I0 · Entorno Docker.** Arrancar Docker Desktop, liberar disco (meta: ≥ 25 GB libres o mover el disco virtual
  de WSL a otra unidad), `docker-compose.yml` con `postgres` y `redis` con healthcheck, `.env.example`, `Makefile`
  (MSYS2 trae make). ✔ `docker compose up -d` deja ambos servicios `healthy`.
- **I1 · Esquema y migraciones.** Contenedor `migrator` (golang-migrate) con las tablas de §5.
  ✔ Migrar desde cero y repetir es idempotente; el índice único parcial rechaza un segundo personaje vivo.
- **I2 · Gateway y cuentas.** Registro, login, refresh, lista de mundos, ticket de entrada, límite de mensajes.
  ✔ Pruebas de autenticación: contraseña incorrecta, token vencido, límite de mensajes, usuario duplicado; sin
  contraseñas en claro en la base ni en los registros.
- **I3 · Motor ↔ base de datos.** `libpq` en MSYS2 (opción CMake `DB`), validación de ticket al entrar, personaje
  cargado/guardado en PostgreSQL, reloj del mundo y auditoría. ✔ Entrar, salir y volver con la misma cuenta
  restaura posición, estadísticas e inventario; matar el motor pierde como máximo N segundos de estado; un ticket
  vencido o falso se rechaza.
- **I4 · Motor en contenedor Linux.** `docker/engine.Dockerfile` multi-stage con ccache en volumen, port de lo que
  sea específico de Windows en el código del servidor, volumen para el mundo, `docker compose up` con todo.
  ✔ El motor del contenedor pasa los autotests del servidor y se reinicia sin perder cuentas, personajes ni mundo.
  Condición previa: disco y memoria medidos; si no alcanzan, se informa antes de empezar.
- **Después de I4:** reanudar la **prueba de los dos avatares** (Tasks 5-7 del plan en curso; la Task 4 ya está
  commiteada), luego el **cliente gráfico mínimo** (mover, esperar, atacar, tileset ASCII) que inicia sesión contra
  el gateway y juega contra el motor contenerizado.

## 7. Decisiones abiertas del prompt (§15), por confirmar con el usuario

1. `time_scale` por defecto y manejo de dormir y actividades largas (ya decidido: reloj real 1 turno/s; falta lo
   de dormir/actividades).
2. Personaje de un jugador desconectado: ¿despawn tras N segundos o se queda en el mundo?
3. PvP por defecto y zonas seguras (propuesta: PvP apagado por defecto).
4. Máximo de jugadores por mundo como objetivo de rendimiento (propuesta: 8 al inicio).
5. Cadáver tras morir: ¿ítems disponibles para cualquiera o con protección temporal?

Estas decisiones no bloquean I0-I2; sí condicionan I3 (política de desconexión) y las fases posteriores.

**Resueltas por el usuario el 2026-11-22 (aprobó todas las propuestas):**
1. Sin aceleración del tiempo del mundo: las actividades largas avanzan a ritmo real y se pueden cancelar; dormir
   deja al personaje vulnerable en tiempo real.
2. Jugador desconectado: su personaje desaparece del mundo a los 60 s y reaparece en el mismo sitio al volver.
3. PvP apagado por defecto, activable por mundo.
4. Objetivo inicial de 8 jugadores por mundo.
5. Los ítems del cadáver quedan disponibles para cualquiera, sin protección.

**Disco (decisión del usuario):** no puede liberar espacio; dispone de unos 12 GB libres en C y considera que
alcanza. Mi evaluación: **alcanza para I0-I2** (imágenes de PostgreSQL, Redis, Go y migraciones: ~2 GB más el
crecimiento del disco virtual de WSL) pero **I4 queda en riesgo** (imagen de compilación con toolchain, caché de
ccache y árbol de compilación pueden pasar de 6 GB). Regla: antes de I4 se mide el espacio libre; si no alcanza se
informa y se decide entonces (limpiar los directorios de compilación del motor que ya no se usan, mover el disco
virtual de WSL o CI externa con aprobación del usuario). Mientras tanto no se acumulan imágenes ni volúmenes de
Docker innecesarios (`docker system df` se revisa al cerrar cada fase).

**Estado: diseño APROBADO por el usuario el 2026-11-22**, con las llamadas de §5 y §7.1.

## 7.1 Llamadas menores tomadas tras la revisión del constructor (mías; el usuario las revisa)

- **Cliente de prueba en I3:** se amplía el cliente de prueba ya existente (`net_client`, sin pantalla) para hacer
  login por HTTP contra el gateway y entrar al motor con el ticket. El ticket va en el mensaje de entrada, con
  subida de versión del protocolo (el motor rechaza versiones antiguas). No hay cliente gráfico hasta después de I4.
- **Ticket:** HMAC-SHA256 con un secreto en `.env` compartido por gateway y motor; liga cuenta, mundo y personaje;
  vida corta (60 s); **no es de un solo uso** en esta etapa (la protección contra reutilización llega con la etapa
  de seguridad). Redis lo usa solo el gateway (sesiones y límite de mensajes); el motor no habla con Redis.
- **Guardado de personajes:** bloques pequeños de JSON, escritura bloqueante en el hilo del tick aceptada para pocos
  jugadores (se medirá en I3); lotes cada 30 s para lo que cambió; **inmediatas** al entrar, salir, morir y apagar.
  Si PostgreSQL cae con el motor en marcha, el juego **sigue**, las escrituras se acumulan en memoria y se
  reintentan, y se registra el aviso.
- **Sin base de datos activa:** la opción `DB` apagada deja el comportamiento actual (archivos); no se migran
  guardados existentes. Copias de seguridad: `pg_dump` y el volumen del mundo se toman juntos para no quedar
  desfasados.
- **Mundos:** un contenedor de motor por mundo (mundo elegido por variable de entorno); la lista de mundos sale de
  la tabla `worlds`. Esta etapa levanta un solo mundo; varios mundos son la fase 9 del prompt.
- **I4 empieza con una prueba de viabilidad:** compilar el objetivo del servidor en Linux dentro de un contenedor y
  correr los autotests ahí. Hoy **no está verificado** que compile en Linux. Si disco o memoria no alcanzan, se
  informa al usuario antes de seguir; compilación cruzada o CI externa solo con su aprobación.

## 8. Lo que se deja al constructor

Nombres de tablas y columnas más allá de los listados, versión exacta de cada imagen, formato del ticket, rutas
REST, estructura de carpetas del repositorio (dentro de este repositorio, en `infra/`, sin crear un repositorio
aparte), política de reintentos y de backups (`pg_dump` programado se incorpora en I2 o I3).
