# Cataclysm-DDA co-op multijugador persistente

Nombre de la sesión de trabajo que da **inicio al segundo proyecto**. Resumen escrito el 2026-12-02 (no es la transcripción literal).

## Objetivo del segundo proyecto

Hacer de Cataclysm-DDA (juego de código abierto) un juego en el que se levanta **un mundo dentro de un servidor** y varios clientes se conectan a ese mundo **respetando sus leyes, su física y su tiempo**.

- El servidor, con el motor y todos los datos, termina contenerizado.
- Los clientes son nativos y se instalan con MSYS2.
- El mundo es persistente y su reloj es el del servidor.

## Decisiones tomadas

- Primero la infraestructura (Docker, PostgreSQL, Redis, gateway), después el motor en contenedor y por último el cliente gráfico.
- Sin aceleración del tiempo: las actividades largas avanzan a ritmo real y se pueden cancelar.
- Al desconectarse un jugador, su personaje desaparece al instante y se recupera si vuelve en 600 s.
- PvP desactivado por defecto, por mundo.
- Objetivo: 8 jugadores por mundo.
- Los objetos de un cadáver quedan disponibles para cualquiera.
- Cifrado del canal (TLS/DTLS) pospuesto.
- Primer juego mínimo: moverse, esperar y atacar cuerpo a cuerpo, con gráficos ASCII.

## Qué existe

| Fase | Estado |
|---|---|
| Servidor dedicado sin pantalla, mundo y prototipo de zonas | Hecho |
| Dos avatares en un mismo mundo (puerta de viabilidad) | Tasks 1-4 hechas; 5-7 en pausa |
| I0-I2: Docker, esquema y migraciones, gateway de cuentas en Go | Hecho |
| I3: admisión por ticket y personajes guardados en PostgreSQL | Hecho (`stage1-gate`) |
| I4: motor en contenedor Linux | En curso (`infra-i4`) |
| Cliente gráfico | Sin empezar |

Hoy **no se puede jugar con gráficos**. El único cliente del modo con base de datos es `cataclysm-probe`, que solo comprueba la entrada.

## Estado de I4

- Task 1, compilar en Linux: hecha (`32558a5`).
- Task 2, autotests del servidor en Linux: hecha (`dac314b`).
- Task 3, plazo de consulta en el cliente: **sin terminar**. Se detuvo porque el disco se llenó. En Linux pasaron sus autotests y la prueba con PostgreSQL congelado. Falta reconstruir, comprobar Windows y la prueba de extremo a extremo con fallos.
- Tasks 4-8: pendientes.

## Dónde mirar

- Diseño: `docs/superpowers/specs/2026-11-22-infrastructure-first-design.md`
- Plan en curso: `docs/superpowers/plans/2026-11-30-infra-i4-engine-container.md`
- Operación: `docs/infra.md`

## Reglas de trabajo

- Cada fase espera aprobación antes de empezar.
- Compilar con `-j1`; la memoria y el disco de la máquina de desarrollo son escasos.
- No tocar archivos del motor fuera de la lista aprobada sin preguntar.
- Los secretos viven en `infra/.env`, que no se versiona.

## Límites conocidos

- La red va sin cifrar y un ticket capturado antes de su primer uso se puede usar.
- Con `--db` no se regenera vida hasta que exista entrada de jugador real.
- La primera entrada tras una caída de la base de datos puede rechazarse.
- Nunca se ha compilado el juego completo en Windows con `NET=ON` y sin soporte de base de datos.
