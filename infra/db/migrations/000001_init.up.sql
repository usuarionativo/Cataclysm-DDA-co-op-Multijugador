-- Esquema inicial (I1). gen_random_uuid() es nativo desde PostgreSQL 13: no hace falta pgcrypto.

create table accounts (
    id            uuid primary key default gen_random_uuid(),
    username      text not null,
    email         text,
    password_hash text not null,
    role          text not null default 'player',
    banned        boolean not null default false,
    created_at    timestamptz not null default now(),
    last_login    timestamptz
);
create unique index accounts_username_lower_uidx on accounts (lower(username));

create table sessions (
    id         uuid primary key default gen_random_uuid(),
    account_id uuid not null references accounts(id) on delete cascade,
    token_hash bytea not null unique,
    expires_at timestamptz not null,
    ip         text,
    user_agent text,
    created_at timestamptz not null default now(),
    revoked    boolean not null default false
);
create index sessions_account_id_idx on sessions (account_id);

create table worlds (
    id             uuid primary key default gen_random_uuid(),
    slug           text not null unique,
    name           text not null,
    engine_address text not null,
    seed           text,
    mods           jsonb not null default '[]',
    options        jsonb not null default '{}',
    time_scale     int not null default 1,
    pvp            boolean not null default false,
    max_players    int not null default 8,
    status         text not null default 'active',
    created_at     timestamptz not null default now()
);

create table world_clock (
    world_id     uuid primary key references worlds(id) on delete cascade,
    current_turn bigint not null default 0,
    updated_at   timestamptz not null default now()
);

create table characters (
    id          uuid primary key default gen_random_uuid(),
    account_id  uuid not null references accounts(id) on delete restrict,
    world_id    uuid not null references worlds(id) on delete restrict,
    name        text not null,
    status      text not null default 'alive' check (status in ('alive', 'dead')),
    pos_x       int,
    pos_y       int,
    pos_z       int,
    data        jsonb not null default '{}',
    created_at  timestamptz not null default now(),
    died_at     timestamptz,
    death_cause text,
    version     int not null default 0
);
create unique index characters_one_alive_uidx on characters (account_id, world_id) where status = 'alive';

create table audit_log (
    id         bigserial primary key,
    world_id   uuid,
    actor      text,
    event_type text not null,
    payload    jsonb not null default '{}',
    created_at timestamptz not null default now()
);
