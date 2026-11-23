-- Deja el esquema exactamente como tras 000003 (lo comprueba schema_test.sh con pg_dump -s).
-- Sin "if exists": si falta algún objeto, el down falla entero en vez de dejar un estado mixto.
-- OJO: quitar savegame_version pierde esos valores; por eso "make migrate-down" se niega si hay
-- personajes (db/guard_migrate_down.sh).
alter table characters drop constraint characters_savegame_version_chk;
alter table characters drop column savegame_version;
