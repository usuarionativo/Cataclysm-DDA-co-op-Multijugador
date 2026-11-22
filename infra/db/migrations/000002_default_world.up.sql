-- Mundo por defecto (I1). Idempotente: se puede ejecutar varias veces sin duplicar filas.
insert into worlds (slug, name, engine_address, pvp, max_players, status)
values ('valle-muerto', 'Valle Muerto', '127.0.0.1:7777', false, 8, 'active')
on conflict (slug) do nothing;

insert into world_clock (world_id, current_turn)
select id, 0 from worlds where slug = 'valle-muerto'
on conflict (world_id) do nothing;
