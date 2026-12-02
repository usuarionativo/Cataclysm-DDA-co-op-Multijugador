# Uso en MSYS2: export PATH=$PATH:/c/msys64/usr/bin (make AL FINAL del PATH) ; make -C infra help
export MSYS_NO_PATHCONV=1
# El make de MSYS2 ejecuta las recetas con un entorno casi vacio (sin USERPROFILE ni
# ProgramFiles): el plugin "docker compose" no se encuentra y se usa el binario
# independiente docker-compose (mismo Compose v2), que si esta en el PATH.
COMPOSE := $(if $(shell docker compose version 2>/dev/null),docker compose,docker-compose)

.PHONY: help env-passwords up down ps logs psql migrate migrate-down test-db migrate-test roles test-roles test-schema test e2e e2e-engine e2e-engine-faults vectors seed clean backup restore-test test-backup engine-spike engine-characters engine-admission engine-persistence engine-linux-selftests engine-deadline-freeze

# Base de PRUEBAS (I3): la usan make test (pruebas Go), test-schema y test-roles; misma estructura
# que la de desarrollo por las mismas migraciones; su propietario es POSTGRES_USER.
TEST_DB_NAME := cdda_test

help: ## Lista los objetivos
	@grep -E '^[a-z0-9-]+:.*##' $(MAKEFILE_LIST) | sed 's/:.*## /\t/'

# Interno: compose exige GATEWAY_DB_PASSWORD en infra/.env para leer el archivo; se genera aqui si
# falta (db/roles.sh --env-only; nunca se imprime).
env-passwords:
	@bash db/roles.sh --env-only

# El gateway entra como cdda_gateway: antes de levantarlo, postgres sano y los roles al dia (en una
# pila recien creada, solo roles y conexion; make migrate concede luego los permisos de tablas).
up: env-passwords ## Levanta postgres, redis y gateway (reconstruye si cambio), aplica make roles y espera a que esten sanos
	$(COMPOSE) up -d --wait postgres redis
	bash db/roles.sh
	$(COMPOSE) up -d --wait --build

down: ## Detiene los servicios (conserva los datos)
	$(COMPOSE) down

ps: ## Estado de los servicios
	$(COMPOSE) ps

logs: ## Sigue los registros
	$(COMPOSE) logs -f --tail=100

psql: ## Abre psql dentro del contenedor de PostgreSQL
	$(COMPOSE) exec postgres sh -c 'psql -U "$$POSTGRES_USER" -d "$$POSTGRES_DB"'

# MIGRATE_DB (solo en la linea de comandos; vacio = POSTGRES_DB de infra/.env): base sobre la que
# actuan migrate y migrate-down. La usa schema_test.sh para probar migrate-down en una base de
# usar y tirar sin tocar la de desarrollo. FORCE_WITH_BACKUP y BACKUP_DIR (directorio de volcados
# para la guarda, relativo a infra/; por defecto backups) igual: solo en la linea de comandos.
MIGRATE_DB_ARG = $(if $(filter command line,$(origin MIGRATE_DB)),$(MIGRATE_DB))
FORCE_ARG = $(if $(filter command line,$(origin FORCE_WITH_BACKUP)),$(FORCE_WITH_BACKUP))
BACKUP_DIR_ARG = $(if $(filter command line,$(origin BACKUP_DIR)),$(BACKUP_DIR))
# Prefijo comun del comando migrate dentro del contenedor ($$1 = MIGRATE_DB o vacio). Nombre de
# base: ^[a-z][a-z0-9_]{0,62}$ (misma regla que db/guard_migrate_down.sh).
MIGRATE_SH = db="$${1:-$$POSTGRES_DB}"; case "$$db" in ""|[!a-z]*|*[!a-z0-9_]*) echo "ERROR: MIGRATE_DB no valido" >&2; exit 2;; esac; [ $${\#db} -le 63 ] || { echo "ERROR: MIGRATE_DB demasiado largo" >&2; exit 2; }; migrate -path=/migrations -database "postgres://$$POSTGRES_USER:$$POSTGRES_PASSWORD@postgres:5432/$$db?sslmode=disable"

# Tras migrar se vuelve a aplicar db/roles.sql (permisos de tablas nuevas) si la base es la de
# desarrollo o cdda_test; en cualquier otra (las de usar y tirar de schema_test.sh) no.
migrate: env-passwords ## Aplica las migraciones pendientes (up) y los permisos de los roles; MIGRATE_DB=base para otra base
	$(COMPOSE) run --rm --entrypoint sh migrator -c '$(MIGRATE_SH) up' _ "$(MIGRATE_DB_ARG)"
	bash db/roles.sh --after-migrate "$(MIGRATE_DB_ARG)"

test-db: env-passwords ## Crea la base de pruebas cdda_test si no existe (idempotente; propietario POSTGRES_USER)
	printf '%s\n' "select format('create database %I', '$(TEST_DB_NAME)') where not exists (select from pg_database where datname = '$(TEST_DB_NAME)') \gexec" | $(COMPOSE) exec -T postgres sh -c 'psql -X -q -v ON_ERROR_STOP=1 -U "$$POSTGRES_USER" -d postgres'

migrate-test: test-db ## Crea cdda_test si falta, le aplica las MISMAS migraciones y los permisos de los roles
	$(COMPOSE) run --rm --entrypoint sh migrator -c '$(MIGRATE_SH) up' _ "$(TEST_DB_NAME)"
	bash db/roles.sh --after-migrate "$(TEST_DB_NAME)"

roles: ## Roles cdda_gateway/cdda_engine con permisos minimos en cdda y cdda_test (idempotente; contrasenas en infra/.env, nunca se muestran)
	bash db/roles.sh

# ROLES_TEST_SELFCHECK=1 en la linea de comandos: el comprobador debe rechazar SQLSTATE y mensajes falsos.
test-roles: migrate-test ## Prueba de permisos de los roles contra cdda_test (SQLSTATE exacto); make test-roles ROLES_TEST_SELFCHECK=1
	bash db/tests/roles_test.sh $(if $(ROLES_TEST_SELFCHECK),--selfcheck)

# Guardas de los objetivos destructivos (migrate-down, clean): CONFIRM=yes debe venir EXACTO y en
# la LINEA DE COMANDOS de make; $(origin CONFIRM) descarta un CONFIRM exportado en el entorno.
# migrate-down ademas pasa por db/guard_migrate_down.sh: si characters tiene filas se niega aunque
# venga CONFIRM=yes, salvo FORCE_WITH_BACKUP=yes con un infra/backups/cdda-*.dump (cabecera PGDMP de
# pg_dump -Fc) de menos de 1 h CON su .manifest y su .dump.verified (sha256 que solo escribe un
# restore-test con RESTORE OK; la guarda lo recalcula). Guarda y "down 1" van en UNA linea unidas por && para que
# make -i / -k (o "i" en MAKEFLAGS) no puedan ignorar el fallo de la guarda.
migrate-down: ## Revierte UNA migracion (BORRA tablas y datos); CONFIRM=yes y sin personajes (o FORCE_WITH_BACKUP=yes + volcado < 1 h verificado por restore-test)
ifeq ($(origin CONFIRM)|$(CONFIRM),command line|yes)
	bash db/guard_migrate_down.sh "$(MIGRATE_DB_ARG)" "$(FORCE_ARG)" "$(BACKUP_DIR_ARG)" && $(COMPOSE) run --rm --entrypoint sh migrator -c '$(MIGRATE_SH) down 1' _ "$(MIGRATE_DB_ARG)"
else
	@echo "ERROR: 'make migrate-down' revertiria una migracion: hoy eso BORRA las tablas del esquema y TODOS sus datos (cuentas, mundos, personajes, sesiones)."
	@echo "No se ha tocado nada. Para confirmar: make migrate-down CONFIRM=yes (exacto, en la linea de comandos; un CONFIRM exportado en el entorno NO vale)"
	@echo "Si hay personajes se niega igualmente, salvo FORCE_WITH_BACKUP=yes con un volcado infra/backups/cdda-*.dump de menos de 1 hora verificado por make restore-test (.dump.verified)."
	@exit 1
endif

# Bajo el make de MSYS2 las variables de entorno no llegan al bash de las recetas (ni exportadas en
# la propia linea): la autoverificacion se pide en la LINEA DE COMANDOS de make y llega al script
# como argumento: make test-schema SCHEMA_TEST_SELFCHECK=1
# TEST_DB (solo en la linea de comandos; por defecto cdda_test): base sobre la que corre la prueba
# del esquema; el script la valida (^[a-z][a-z0-9_]{0,62}$).
TEST_DB_ARG = $(if $(filter command line,$(origin TEST_DB)),$(TEST_DB))
test-schema: migrate-test ## Prueba del esquema contra cdda_test (TEST_DB=base para otra); make test-schema SCHEMA_TEST_SELFCHECK=1 para la autoverificacion
	bash db/tests/schema_test.sh $(if $(SCHEMA_TEST_SELFCHECK),--selfcheck) $(if $(TEST_DB_ARG),--db "$(TEST_DB_ARG)")

# Copias de seguridad (I3, Tasks 4 y 4b): db/backup.sh (manifiesto de instantanea; restore-test compara con el). pg_dump/pg_restore corren dentro del contenedor
# como el propietario (socket local: ninguna contrasena en la linea de comandos). BACKUP_DIR,
# BACKUP_KEEP y BACKUP_FILE solo en la LINEA DE COMANDOS de make (exportados se ignoran); el script
# los valida (ruta relativa a infra/ sin '..'; entero 1-365; *.dump).
BACKUP_KEEP_ARG = $(if $(filter command line,$(origin BACKUP_KEEP)),$(BACKUP_KEEP))
BACKUP_FILE_ARG = $(if $(filter command line,$(origin BACKUP_FILE)),$(BACKUP_FILE))
backup: env-passwords ## Volcado pg_dump -Fc --snapshot de cdda + manifiesto de la misma instantanea (infra/backups/cdda-<UTC>.dump/.manifest, 600) y rotacion (BACKUP_KEEP=7, BACKUP_DIR=backups)
	bash db/backup.sh backup "" "$(BACKUP_DIR_ARG)" "$(BACKUP_KEEP_ARG)"

restore-test: env-passwords ## Restaura el volcado mas reciente (o BACKUP_FILE=) en una base temporal, la compara con su MANIFIESTO y la borra: RESTORE OK escribe .dump.verified
	bash db/backup.sh restore-test "" "$(BACKUP_DIR_ARG)" "$(BACKUP_FILE_ARG)"

# BACKUP_TEST_SELFCHECK=1 en la linea de comandos (bajo el make de MSYS2 la variable de entorno no llega).
test-backup: migrate-test ## Prueba de backup/restore-test/rotacion contra cdda_test (dir propio .test-backups-*); make test-backup BACKUP_TEST_SELFCHECK=1
	bash db/tests/backup_test.sh $(if $(BACKUP_TEST_SELFCHECK),--selfcheck)

# Prueba de viabilidad de jsonb con un personaje real (I3, Task 7): engine-spike.sh crea una cuenta
# desechable en cdda_test (propietario), ejecuta el servidor --character-jsonb-spike con el rol del
# motor y lo borra todo al salir. SPIKE_SABOTAGE=truncate|drop-skills solo en la LINEA DE COMANDOS
# (sabotaje: la ejecucion debe dar FAIL). Necesita build-client/src/cataclysm-server.exe (DB=ON).
SPIKE_SABOTAGE_ARG = $(if $(filter command line,$(origin SPIKE_SABOTAGE)),--sabotage "$(SPIKE_SABOTAGE)")
engine-spike: env-passwords ## Prueba jsonb del personaje en cdda_test (motor sin pantalla, 3-7 min); SPIKE_SABOTAGE=truncate|drop-skills
	bash engine-spike.sh $(SPIKE_SABOTAGE_ARG)

# Repositorio de personajes y escritor asincrono (I3, Task 8b): engine-characters.sh crea cuentas
# desechables en cdda_test (propietario), ejecuta el servidor --characters-selftest con el rol del
# motor (no arranca el motor), verifica las filas de audit_log y lo borra todo al salir.
# Necesita build-client/src/cataclysm-server.exe (DB=ON).
engine-characters: env-passwords ## Autotest del repositorio de personajes y del escritor asincrono en cdda_test (sin arrancar el motor, ~1 min)
	bash engine-characters.sh

# Admision por ticket (I3, Task 9): engine-admission.sh crea cuentas desechables en cdda_test
# (propietario), ejecuta el servidor --admission-selftest con el rol del motor y el secreto PUBLICO
# de prueba (no arranca el motor; NetServer en 127.0.0.1 con puerto efimero), verifica las filas
# de audit_log y lo borra todo al salir. Necesita build-client/src/cataclysm-server.exe (DB=ON).
engine-admission: env-passwords ## Autotest de la admision por ticket (protocolo, NetServer en modo ticket, puerta de admision) en cdda_test (~1-2 min)
	bash engine-admission.sh

# Persistencia del servidor dedicado (I3, Task 10): engine-persistence.sh crea cuentas desechables
# en cdda_test (propietario), genera un secreto de ticket de PRUEBA por ejecucion y un --user-dir
# nuevo, ejecuta el servidor --persistence-selftest (lanza el servidor --db dos veces como proceso
# hijo: arranca el motor), verifica las filas de audit_log y lo borra todo al salir.
# Necesita build-client/src/cataclysm-server.exe (DB=ON).
engine-persistence: env-passwords ## Autotest de persistencia (admision -> avatar, guardados, kill -9, muerte, parada) en cdda_test (2 arranques del motor, ~5-10 min)
	bash engine-persistence.sh

test: migrate-test ## Pruebas Go del gateway contra cdda_test (rol cdda_gateway + conexion de fixtures del propietario)
	$(COMPOSE) --profile test run --rm --build gateway-test

e2e: ## Recorrido de extremo a extremo con curl (pila arriba y migrada; 18 peticiones, usuario e2e_ nuevo)
	bash e2e/e2e.sh

# Recorrido de extremo a extremo del MOTOR (I3, Task 11): gateway (curl) -> ticket -> cataclysm-probe
# -> motor --db sobre la base de desarrollo cdda (filas desechables e2eeng_*, borradas al salir con
# comprobacion de instantanea identica). Necesita build-client/src/cataclysm-server.exe (DB=ON) y
# build-client/src/cataclysm-probe.exe YA compilados. e2e-engine-faults anade las pruebas de fallo
# reales (postgres congelado y parado, kill -9 del motor y reconexion).
e2e-engine: env-passwords ## E2E del motor con BD: admision por ticket, rechazos, replaced, parada con senal (1 arranque del motor, ~5 min)
	bash e2e/e2e-engine.sh

e2e-engine-faults: env-passwords ## E2E del motor + fallos reales: postgres congelado/parado durante el juego, kill -9, reconexion y parada con postgres congelado (3 arranques, ~16 min)
	bash e2e/e2e-engine.sh --faults

vectors: ## Regenera gateway/testdata/ticket_vectors.json desde el codigo (determinista)
# Sin bind mount (las rutas relativas no funcionan con docker-compose en Windows):
# se genera dentro del contenedor y se devuelve por stdout a un temporal; solo si
# todo sale bien se reemplaza el archivo. "make test" comprueba luego que coincide.
	$(COMPOSE) --profile test build gateway-test
	$(COMPOSE) --profile test run --rm -T --no-deps gateway-test sh -c 'go test -count=1 ./internal/ticket -run TestVectorsFileUpToDate -update >/dev/null && cat testdata/ticket_vectors.json' > gateway/testdata/ticket_vectors.json.tmp
	mv gateway/testdata/ticket_vectors.json.tmp gateway/testdata/ticket_vectors.json

# SEED_DB (solo en la linea de comandos; por defecto POSTGRES_DB): base a sembrar; seed.sh la valida.
SEED_DB_ARG = $(if $(filter command line,$(origin SEED_DB)),$(SEED_DB))
seed: ## Fija engine_address de 'valle-muerto': make seed ENGINE_ADDRESS=host:puerto [SEED_DB=base]
	@bash db/seed.sh "$$ENGINE_ADDRESS" "$(SEED_DB_ARG)"

clean: ## BORRA los volumenes; exige CONFIRM=yes exacto en la linea de comandos (make clean CONFIRM=yes)
ifeq ($(origin CONFIRM)|$(CONFIRM),command line|yes)
	$(COMPOSE) down -v
else
	@echo "ERROR: 'make clean' borraria los volumenes pgdata y redisdata (TODOS los datos de PostgreSQL y Redis)."
	@echo "No se ha tocado nada. Para confirmar: make clean CONFIRM=yes (exacto, en la linea de comandos; un CONFIRM exportado en el entorno NO vale)"
	@exit 1
endif

# Autotests del motor sin BD en un contenedor Linux (I4, Task 2): imagen cdda-engine:selftest
# (docker/engine.Dockerfile, stage selftest). Sin red ni secretos. Llama al script (el make de MSYS2 pierde el entorno).
engine-linux-selftests: ## Autotests del motor sin BD (headless, world, avatars, zones, headless-mode, ticket, deadline) en contenedor Linux
	bash engine-linux-selftests.sh

# Plazo de consulta del cliente contra el postgres REAL congelado (docker pause; el trap descongela).
# Solo lectura en cdda_test. VIA=red|anfitrion|windows (por defecto red).
engine-deadline-freeze: ## PostgreSQL congelado (docker pause) contra el plazo de consulta del motor (cdda_test, solo lectura)
	bash engine-deadline-freeze.sh --via $(or $(VIA),red)
