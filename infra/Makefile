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

migrate: ## Aplica las migraciones pendientes (up)
	$(COMPOSE) run --rm migrator

# Guardas de los objetivos destructivos (migrate-down, clean): CONFIRM=yes debe venir EXACTO y en
# la LINEA DE COMANDOS de make; $(origin CONFIRM) descarta un CONFIRM exportado en el entorno.
migrate-down: ## Revierte UNA migracion (BORRA tablas y datos); exige CONFIRM=yes exacto en la linea de comandos
ifeq ($(origin CONFIRM)|$(CONFIRM),command line|yes)
	$(COMPOSE) run --rm --entrypoint sh migrator -c 'migrate -path=/migrations -database "postgres://$$POSTGRES_USER:$$POSTGRES_PASSWORD@postgres:5432/$$POSTGRES_DB?sslmode=disable" down 1'
else
	@echo "ERROR: 'make migrate-down' revertiria una migracion: hoy eso BORRA las tablas del esquema y TODOS sus datos (cuentas, mundos, personajes, sesiones)."
	@echo "No se ha tocado nada. Para confirmar: make migrate-down CONFIRM=yes (exacto, en la linea de comandos; un CONFIRM exportado en el entorno NO vale)"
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
