-- Roles con permisos mínimos (I3, Task 2): cdda_gateway (gateway HTTP) y cdda_engine (motor).
-- Lo aplica db/roles.sh ("make roles") como el superusuario POSTGRES_USER, una vez por base
-- (cdda y cdda_test): los roles son del clúster; los permisos, de cada base.
--
-- NO contiene contraseñas. roles.sh define por stdin (nunca en argv ni en este archivo) las
-- variables psql:
--   gateway_password, engine_password          alfanuméricas (de infra/.env)
--   set_gateway_password, set_engine_password  true/false (false = la contraseña de infra/.env
--                                              ya funciona: no se toca el verificador SCRAM)
-- Idempotente y convergente: una segunda ejecución no cambia nada, y una ejecución tras un GRANT
-- manual lo deshace (se revoca todo lo de los dos roles y se concede exactamente lo de abajo, en
-- una sola transacción: nadie ve un estado intermedio).
\set ON_ERROR_STOP on
begin;

-- 1. Roles: LOGIN sin superusuario ni CREATEDB/CREATEROLE/REPLICATION/BYPASSRLS; sin parámetros
-- por rol (reset all: un search_path cambiado a mano no sobrevive).
do $$
begin
  if not exists (select 1 from pg_roles where rolname = 'cdda_gateway') then
    create role cdda_gateway;
  end if;
  if not exists (select 1 from pg_roles where rolname = 'cdda_engine') then
    create role cdda_engine;
  end if;
end $$;
alter role cdda_gateway with login nosuperuser nocreatedb nocreaterole noreplication nobypassrls connection limit -1;
alter role cdda_engine  with login nosuperuser nocreatedb nocreaterole noreplication nobypassrls connection limit -1;
alter role cdda_gateway reset all;
alter role cdda_engine  reset all;

-- 2. Contraseñas (SCRAM-SHA-256, el password_encryption por defecto de PostgreSQL 16).
\if :set_gateway_password
alter role cdda_gateway password :'gateway_password';
\endif
\if :set_engine_password
alter role cdda_engine password :'engine_password';
\endif

-- 3. Base: PUBLIC no puede conectar ni crear objetos temporales (por defecto PUBLIC tiene CONNECT y
-- TEMP en toda base nueva); los dos roles solo CONNECT (sin TEMP: ninguno usa tablas temporales).
-- La base de mantenimiento "postgres" queda también cerrada a PUBLIC: así los roles solo pueden
-- conectar a cdda y cdda_test (el superusuario no necesita el privilegio).
select format('revoke all on database %I from public', current_database()) \gexec
select format('grant connect on database %I to cdda_gateway, cdda_engine', current_database()) \gexec
revoke all on database postgres from public;

-- 4. Esquema public: PUBLIC sin CREATE ni USAGE (en PostgreSQL 16 ya no tiene CREATE; se deja
-- explícito); los dos roles solo USAGE (ver objetos, no crearlos).
revoke all on schema public from public;
grant usage on schema public to cdda_gateway, cdda_engine;

-- 5. Tablas. Si la base aún no está migrada (pila recién creada) solo quedan los roles y la
-- conexión: "make migrate" vuelve a aplicar este archivo al terminar.
do $$
begin
  if to_regclass('public.accounts') is null then
    raise notice 'roles: la base % aún no tiene el esquema (make migrate): solo roles y conexión', current_database();
    return;
  end if;
  -- punto de partida conocido: nada de los dos roles sobre tablas, secuencias ni columnas
  -- (revocar un privilegio de tabla revoca también los de columna del mismo tipo)
  revoke all on all tables in schema public from cdda_gateway, cdda_engine;
  revoke all on all sequences in schema public from cdda_gateway, cdda_engine;
  revoke all on all functions in schema public from cdda_gateway, cdda_engine;

  -- cdda_gateway: solo lo que usa infra/gateway/internal/store/store.go
  --   accounts: insert ... returning id (CreateAccount), select por username/id (login, join),
  --             update last_login (TouchLastLogin). Sin DELETE (no borra cuentas) y sin UPDATE de
  --             banned/password_hash/role: el baneo es cosa del operador.
  grant select, insert on accounts to cdda_gateway;
  grant update (last_login) on accounts to cdda_gateway;
  --   sessions: insert ... returning id (CreateSession, RotateSession), select (SessionByHash),
  --             update revoked (RotateSession, RevokeSession, RevokeAllSessions), delete (purga de
  --             sesiones caducadas de la Task 3).
  grant select, insert, delete on sessions to cdda_gateway;
  grant update (revoked) on sessions to cdda_gateway;
  --   audit_log: solo INSERT (Audit): el gateway nunca lee ni corrige la auditoría (append-only).
  --             El default nextval() del id bigserial exige USAGE en la secuencia (Ruling 8).
  grant insert on audit_log to cdda_gateway;
  grant usage, select on sequence audit_log_id_seq to cdda_gateway;
  --   mundos y personajes: solo lectura (ListWorlds, WorldBySlug, AliveCharacter; world_clock
  --             queda legible para el listado de mundos).
  grant select on worlds, world_clock, characters to cdda_gateway;

  -- cdda_engine (Task 5+): admisión, carga y guardado del personaje, reloj del mundo y auditoría.
  --   accounts: SOLO las columnas id y banned (re-comprobar el baneo en cada admisión); nunca
  --             password_hash, username ni el resto.
  grant select (id, banned) on accounts to cdda_engine;
  grant select on worlds to cdda_engine;
  grant select, insert, update on characters to cdda_engine;
  grant select, update on world_clock to cdda_engine;
  grant insert on audit_log to cdda_engine;
  grant usage, select on sequence audit_log_id_seq to cdda_engine;
  -- sessions: nada. DELETE: en ninguna tabla.
end $$;

commit;
