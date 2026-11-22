#!/usr/bin/env bash
# Prueba del esquema inicial (I1). Requiere la pila arriba (make -C infra up) y migrada
# (make -C infra migrate). Ejecuta psql DENTRO del contenedor postgres.
# Uso:  bash infra/db/tests/schema_test.sh      (o: make -C infra test-schema)
# Cada comprobacion imprime "OK <nombre>" o "FAIL <nombre>"; sale con 1 si hay algun FAIL.
# Es repetible: usa un sufijo unico por ejecucion y borra sus filas al salir (trap).
export MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/../.." || exit 1   # infra/: compose toma docker-compose.yml y .env de aqui
if docker compose version >/dev/null 2>&1; then
  COMPOSE=(docker compose)
else
  COMPOSE=(docker-compose)
fi

SFX="$$_$RANDOM"
FAILS=0

# sql "<sentencias>": devuelve el codigo de salida de psql (0 = todo bien); salida descartada.
sql() {
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -q -U "$POSTGRES_USER" -d "$POSTGRES_DB" -c "$1"' _ "$1" >/dev/null 2>&1
}
# val "<consulta>": imprime el valor escalar.
val() {
  "${COMPOSE[@]}" exec -T postgres sh -c 'psql -v ON_ERROR_STOP=1 -tA -U "$POSTGRES_USER" -d "$POSTGRES_DB" -c "$1"' _ "$1" 2>/dev/null | tr -d '\r\n'
}
expect_ok()   { if sql "$2"; then echo "OK $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
expect_fail() { if sql "$2"; then echo "FAIL $1"; FAILS=$((FAILS+1)); else echo "OK $1"; fi; }
expect_val()  { local got; got="$(val "$2")"; if [ "$got" = "$3" ]; then echo "OK $1"; else echo "FAIL $1 (esperado '$3', obtenido '$got')"; FAILS=$((FAILS+1)); fi; }

cleanup() {
  sql "delete from characters where name like 'st_${SFX}%'; delete from sessions where user_agent = 'st_${SFX}'; delete from accounts where lower(username) like 'st_${SFX}%'; delete from worlds where slug like 'st_${SFX}%';"
}
trap cleanup EXIT

# --- fixtures ---
sql "insert into accounts(username,password_hash) values ('st_${SFX}_A','x'),('st_${SFX}_B','x'),('st_${SFX}_C','x');
     insert into worlds(slug,name,engine_address) values ('st_${SFX}_w','w','e:1');" \
  || { echo "FAIL fixtures (existe el esquema? make -C infra migrate)"; exit 1; }
A="(select id from accounts where username='st_${SFX}_A')"
B="(select id from accounts where username='st_${SFX}_B')"
C="(select id from accounts where username='st_${SFX}_C')"
W="(select id from worlds where slug='st_${SFX}_w')"

# 1. username unico sin distinguir mayusculas
expect_ok   username_first_insert  "insert into accounts(username,password_hash) values ('St_${SFX}_Ana','x')"
expect_fail username_case_insensitive_unique "insert into accounts(username,password_hash) values (lower('St_${SFX}_Ana'),'x')"

# 2. un solo personaje vivo por cuenta y mundo
expect_ok   character_first_alive  "insert into characters(account_id,world_id,name) values ($A,$W,'st_${SFX}_c1')"
expect_fail character_second_alive_rejected "insert into characters(account_id,world_id,name) values ($A,$W,'st_${SFX}_c2')"

# 3. vivo + muerto se aceptan
expect_ok   character_dead_alongside_alive "insert into characters(account_id,world_id,name,status) values ($A,$W,'st_${SFX}_c3','dead')"
expect_ok   character_second_dead "insert into characters(account_id,world_id,name,status) values ($A,$W,'st_${SFX}_c4','dead')"

# 4. restrict: borrar cuenta o mundo con personajes falla
expect_fail account_delete_restricted_by_characters "delete from accounts where id = $A"
expect_fail world_delete_restricted_by_characters "delete from worlds where id = $W"
expect_val  account_still_present "select count(*) from accounts where id = $A" 1

# 5. check de status
expect_fail character_status_check "insert into characters(account_id,world_id,name,status) values ($B,$W,'st_${SFX}_c5','zombi')"

# 6. sessions: token_hash unico; cascada al borrar una cuenta sin personajes
expect_ok   session_insert "insert into sessions(account_id,token_hash,expires_at,user_agent) values ($C,'\\x0102',now()+interval '1 day','st_${SFX}')"
expect_fail session_token_hash_unique "insert into sessions(account_id,token_hash,expires_at,user_agent) values ($C,'\\x0102',now()+interval '1 day','st_${SFX}')"
expect_ok   account_delete_without_characters "delete from accounts where id = $C"
expect_val  session_cascade_deleted "select count(*) from sessions where user_agent='st_${SFX}'" 0

# 7. world_clock: cascada con el mundo (mundo sin personajes)
expect_ok   world_clock_insert "insert into worlds(slug,name,engine_address) values ('st_${SFX}_w2','w2','e:2'); insert into world_clock(world_id) select id from worlds where slug='st_${SFX}_w2'"
expect_ok   world_delete_cascades_clock "delete from worlds where slug='st_${SFX}_w2'"
expect_val  world_clock_cascade_deleted "select count(*) from world_clock wc where not exists (select 1 from worlds w where w.id=wc.world_id)" 0

if [ "$FAILS" -ne 0 ]; then echo "RESULTADO: $FAILS comprobaciones FAIL"; exit 1; fi
echo "RESULTADO: todo OK"
