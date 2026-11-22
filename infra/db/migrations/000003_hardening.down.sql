-- Deja el esquema exactamente como tras 000002 (lo comprueba schema_test.sh con pg_dump -s).
-- Sin "if exists": si falta algún objeto, el down falla entero en vez de dejar un estado mixto.
-- OJO: quitar saved_at pierde esos valores; por eso "make migrate-down" se niega si hay
-- personajes (db/guard_migrate_down.sh).
drop index characters_account_id_idx;
drop index characters_world_id_idx;
drop index audit_log_created_at_idx;
drop index sessions_expires_at_idx;

alter table characters drop column saved_at;

alter table accounts drop constraint accounts_role_chk;
alter table worlds drop constraint worlds_time_scale_chk;
alter table worlds drop constraint worlds_status_chk;
alter table worlds drop constraint worlds_slug_format_chk;
