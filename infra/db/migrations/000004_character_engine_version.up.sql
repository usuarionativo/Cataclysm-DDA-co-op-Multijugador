-- Sello de versión del motor por personaje (I3, Task 8a; Ruling 12). golang-migrate envía el
-- archivo entero en una sola petición: o se aplica todo o nada.
--
-- savegame_version = el savegame_version del motor (savegame.cpp) con el que se escribió
-- characters.data. Los cargadores del motor ramifican según esa versión: la Task 10 fija
-- savegame_loading_version con este valor al cargar y NIEGA la admisión si es mayor que la del
-- motor en marcha.
--
-- NULL: fila escrita antes de que existiera la columna (el gateway no puede insertar personajes,
-- así que solo pueden ser filas del motor) o personaje aún no creado. Regla segura (ledger, Task 7):
--   NULL con data <> '{}'  -> el motor NIEGA la admisión (versión desconocida);
--   NULL con data =  '{}'  -> personaje no creado todavía.
-- Sin valor por defecto: añadir la columna no reescribe la tabla y las filas existentes quedan NULL.
alter table characters add column savegame_version integer;
alter table characters add constraint characters_savegame_version_chk
    check (savegame_version is null or savegame_version > 0);
