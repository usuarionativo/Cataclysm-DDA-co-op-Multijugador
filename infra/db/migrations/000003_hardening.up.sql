-- Endurecimiento del esquema (I3). golang-migrate envía el archivo entero en una sola
-- petición: o se aplica todo o nada. Los CHECK se validan contra las filas existentes (no
-- se usa NOT VALID): si alguna fila los incumple, la migración falla sin cambiar nada.

-- worlds.slug: la misma gramática que valida /v1/join (a-z, 0-9, '-', 1-64 bytes). En
-- PostgreSQL '$' ancla al final real del texto (un '\n' final no pasa).
alter table worlds add constraint worlds_slug_format_chk check (slug ~ '^[a-z0-9-]{1,64}$');
alter table worlds add constraint worlds_status_chk check (status in ('active', 'inactive'));
alter table worlds add constraint worlds_time_scale_chk check (time_scale > 0);
alter table accounts add constraint accounts_role_chk check (role in ('player', 'admin'));

-- Momento del último guardado del personaje por el motor (NULL = nunca guardado).
alter table characters add column saved_at timestamptz;

-- Índices para la purga de sesiones caducadas, la consulta de auditoría por fecha y los
-- personajes por mundo y por cuenta (incluidos los muertos: el índice único parcial
-- characters_one_alive_uidx solo cubre los vivos).
create index sessions_expires_at_idx on sessions (expires_at);
create index audit_log_created_at_idx on audit_log (created_at);
create index characters_world_id_idx on characters (world_id);
create index characters_account_id_idx on characters (account_id);
