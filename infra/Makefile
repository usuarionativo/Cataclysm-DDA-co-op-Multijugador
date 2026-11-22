# Uso en MSYS2: export PATH=$PATH:/c/msys64/usr/bin (make AL FINAL del PATH) ; make -C infra help
export MSYS_NO_PATHCONV=1
# El make de MSYS2 ejecuta las recetas con un entorno casi vacio (sin USERPROFILE ni
# ProgramFiles): el plugin "docker compose" no se encuentra y se usa el binario
# independiente docker-compose (mismo Compose v2), que si esta en el PATH.
COMPOSE := $(if $(shell docker compose version 2>/dev/null),docker compose,docker-compose)

.PHONY: help up down ps logs psql migrate migrate-down test-schema test e2e vectors seed clean

help: ## Lista los objetivos
	@grep -E '^[a-z0-9-]+:.*##' $(MAKEFILE_LIST) | sed 's/:.*## /\t/'

up: ## Levanta postgres, redis y gateway (reconstruye si cambio) y espera a que esten sanos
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
# usar y tirar sin tocar la de desarrollo. FORCE_WITH_BACKUP igual: solo en la linea de comandos.
MIGRATE_DB_ARG = $(if $(filter command line,$(origin MIGRATE_DB)),$(MIGRATE_DB))
FORCE_ARG = $(if $(filter command line,$(origin FORCE_WITH_BACKUP)),$(FORCE_WITH_BACKUP))
# Prefijo comun del comando migrate dentro del contenedor ($$1 = MIGRATE_DB o vacio).
MIGRATE_SH = db="$${1:-$$POSTGRES_DB}"; case "$$db" in ""|*[!a-z0-9_]*) echo "ERROR: MIGRATE_DB no valido" >&2; exit 2;; esac; migrate -path=/migrations -database "postgres://$$POSTGRES_USER:$$POSTGRES_PASSWORD@postgres:5432/$$db?sslmode=disable"

migrate: ## Aplica las migraciones pendientes (up); MIGRATE_DB=base para otra base
	$(COMPOSE) run --rm --entrypoint sh migrator -c '$(MIGRATE_SH) up' _ "$(MIGRATE_DB_ARG)"

# Guardas de los objetivos destructivos (migrate-down, clean): CONFIRM=yes debe venir EXACTO y en
# la LINEA DE COMANDOS de make; $(origin CONFIRM) descarta un CONFIRM exportado en el entorno.
# migrate-down ademas pasa por db/guard_migrate_down.sh: si characters tiene filas se niega aunque
# venga CONFIRM=yes, salvo FORCE_WITH_BACKUP=yes con un infra/backups/cdda-*.dump de menos de 1 h.
migrate-down: ## Revierte UNA migracion (BORRA tablas y datos); CONFIRM=yes y sin personajes (o FORCE_WITH_BACKUP=yes + volcado < 1 h)
ifeq ($(origin CONFIRM)|$(CONFIRM),command line|yes)
	@bash db/guard_migrate_down.sh "$(MIGRATE_DB_ARG)" "$(FORCE_ARG)"
	$(COMPOSE) run --rm --entrypoint sh migrator -c '$(MIGRATE_SH) down 1' _ "$(MIGRATE_DB_ARG)"
else
	@echo "ERROR: 'make migrate-down' revertiria una migracion: hoy eso BORRA las tablas del esquema y TODOS sus datos (cuentas, mundos, personajes, sesiones)."
	@echo "No se ha tocado nada. Para confirmar: make migrate-down CONFIRM=yes (exacto, en la linea de comandos; un CONFIRM exportado en el entorno NO vale)"
	@echo "Si hay personajes se niega igualmente, salvo FORCE_WITH_BACKUP=yes con un volcado infra/backups/cdda-*.dump de menos de 1 hora."
	@exit 1
endif

test-schema: ## Prueba del esquema (requiere pila arriba y migrada)
	bash db/tests/schema_test.sh

test: ## Pruebas Go del gateway (go test -p 1 ./... contra el postgres/redis de compose)
	$(COMPOSE) --profile test run --rm --build gateway-test

e2e: ## Recorrido de extremo a extremo con curl (pila arriba y migrada; 18 peticiones, usuario e2e_ nuevo)
	bash e2e/e2e.sh

vectors: ## Regenera gateway/testdata/ticket_vectors.json desde el codigo (determinista)
# Sin bind mount (las rutas relativas no funcionan con docker-compose en Windows):
# se genera dentro del contenedor y se devuelve por stdout a un temporal; solo si
# todo sale bien se reemplaza el archivo. "make test" comprueba luego que coincide.
	$(COMPOSE) --profile test build gateway-test
	$(COMPOSE) --profile test run --rm -T --no-deps gateway-test sh -c 'go test -count=1 ./internal/ticket -run TestVectorsFileUpToDate -update >/dev/null && cat testdata/ticket_vectors.json' > gateway/testdata/ticket_vectors.json.tmp
	mv gateway/testdata/ticket_vectors.json.tmp gateway/testdata/ticket_vectors.json

seed: ## Fija engine_address de 'valle-muerto': make seed ENGINE_ADDRESS=host:puerto
	@bash db/seed.sh "$$ENGINE_ADDRESS"

clean: ## BORRA los volumenes; exige CONFIRM=yes exacto en la linea de comandos (make clean CONFIRM=yes)
ifeq ($(origin CONFIRM)|$(CONFIRM),command line|yes)
	$(COMPOSE) down -v
else
	@echo "ERROR: 'make clean' borraria los volumenes pgdata y redisdata (TODOS los datos de PostgreSQL y Redis)."
	@echo "No se ha tocado nada. Para confirmar: make clean CONFIRM=yes (exacto, en la linea de comandos; un CONFIRM exportado en el entorno NO vale)"
	@exit 1
endif
