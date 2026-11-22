-- Borra el mundo por defecto y su reloj (el reloj primero, explicito). Si el mundo tiene
-- personajes, characters.world_id es "on delete restrict": el DELETE de worlds FALLA
-- (23503) y la migracion down se aborta sin borrar personajes (la transaccion revierte).
delete from world_clock where world_id = (select id from worlds where slug = 'valle-muerto');
delete from worlds where slug = 'valle-muerto';
