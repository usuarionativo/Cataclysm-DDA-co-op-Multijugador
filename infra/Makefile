# Uso en MSYS2: export PATH=/c/msys64/usr/bin:$PATH ; make -C infra help
export MSYS_NO_PATHCONV=1
# El make de MSYS2 ejecuta las recetas con un entorno casi vacio (sin USERPROFILE ni
# ProgramFiles): el plugin "docker compose" no se encuentra y se usa el binario
# independiente docker-compose (mismo Compose v2), que si esta en el PATH.
COMPOSE := $(if $(shell docker compose version 2>/dev/null),docker compose,docker-compose)

.PHONY: help up down ps logs psql clean

help: ## Lista los objetivos
	@grep -E '^[a-z-]+:.*##' $(MAKEFILE_LIST) | sed 's/:.*## /\t/'

up: ## Levanta postgres y redis y espera a que esten sanos
	$(COMPOSE) up -d --wait

down: ## Detiene los servicios (conserva los datos)
	$(COMPOSE) down

ps: ## Estado de los servicios
	$(COMPOSE) ps

logs: ## Sigue los registros
	$(COMPOSE) logs -f --tail=100

psql: ## Abre psql dentro del contenedor de PostgreSQL
	$(COMPOSE) exec postgres sh -c 'psql -U "$$POSTGRES_USER" -d "$$POSTGRES_DB"'

clean: ## BORRA los volumenes (se pierden TODOS los datos de la base y de Redis)
	@echo "ATENCION: esto borra los volumenes pgdata y redisdata (datos perdidos)."
	$(COMPOSE) down -v
