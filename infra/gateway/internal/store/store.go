// Package store da acceso a PostgreSQL (pool pgxpool). Las tareas siguientes
// añaden aquí cuentas, sesiones, mundos y auditoría.
package store

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

// Store envuelve el pool de conexiones. Es seguro para uso concurrente.
type Store struct {
	pool *pgxpool.Pool
}

// New crea el pool y comprueba la conexión con un Ping. El error nunca incluye
// la URL (lleva la contraseña).
func New(ctx context.Context, url string) (*Store, error) {
	cfg, err := pgxpool.ParseConfig(url)
	if err != nil {
		return nil, errors.New("store: DATABASE_URL no es una URL de PostgreSQL válida")
	}
	cfg.MaxConns = 10
	cfg.HealthCheckPeriod = 30 * time.Second
	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		return nil, fmt.Errorf("store: crear el pool: %w", err)
	}
	s := &Store{pool: pool}
	if err := s.Ping(ctx); err != nil {
		pool.Close()
		return nil, fmt.Errorf("store: primera conexión: %w", err)
	}
	return s, nil
}

// Ping comprueba que PostgreSQL responde (adquiere una conexión del pool).
func (s *Store) Ping(ctx context.Context) error {
	return s.pool.Ping(ctx)
}

var (
	// ErrUsernameTaken: ya existe una cuenta con ese usuario (sin distinguir
	// mayúsculas; índice único accounts_username_lower_uidx).
	ErrUsernameTaken = errors.New("store: el usuario ya existe")
	// ErrNotFound: no existe la fila pedida.
	ErrNotFound = errors.New("store: no encontrado")
)

// usernameUniqueIndex es el índice único de la migración 000001.
const usernameUniqueIndex = "accounts_username_lower_uidx"

// Account es una fila de accounts (sin email: aún no se usa).
type Account struct {
	ID           string
	Username     string
	PasswordHash string
	Role         string
	Banned       bool
	CreatedAt    time.Time
	LastLogin    *time.Time
}

// CreateAccount inserta una cuenta con el usuario tal cual (el llamador lo pasa
// ya normalizado) y el hash PHC, y devuelve su uuid. Si el usuario ya existe
// (aunque cambien las mayúsculas) devuelve ErrUsernameTaken: lo decide el
// índice único de PostgreSQL, así que dos registros simultáneos no pueden
// crear dos cuentas ni dar otro error.
func (s *Store) CreateAccount(ctx context.Context, username, hash string) (string, error) {
	var id string
	err := s.pool.QueryRow(ctx,
		`insert into accounts (username, password_hash) values ($1, $2) returning id::text`,
		username, hash).Scan(&id)
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" && pgErr.ConstraintName == usernameUniqueIndex {
			return "", ErrUsernameTaken
		}
		return "", fmt.Errorf("store: crear cuenta: %w", err)
	}
	return id, nil
}

// AccountByUsername busca una cuenta sin distinguir mayúsculas (usa el índice
// lower(username)). ErrNotFound si no existe.
func (s *Store) AccountByUsername(ctx context.Context, username string) (Account, error) {
	var a Account
	err := s.pool.QueryRow(ctx,
		`select id::text, username, password_hash, role, banned, created_at, last_login
		   from accounts where lower(username) = lower($1)`, username).
		Scan(&a.ID, &a.Username, &a.PasswordHash, &a.Role, &a.Banned, &a.CreatedAt, &a.LastLogin)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, ErrNotFound
	}
	if err != nil {
		return Account{}, fmt.Errorf("store: leer cuenta: %w", err)
	}
	return a, nil
}

// Audit añade un evento a audit_log (world_id null). payload nil se guarda como
// {}. El llamador garantiza que payload no lleva secretos.
func (s *Store) Audit(ctx context.Context, actor, event string, payload map[string]any) error {
	if payload == nil {
		payload = map[string]any{}
	}
	b, err := json.Marshal(payload)
	if err != nil {
		return fmt.Errorf("store: auditoría: payload no serializable: %w", err)
	}
	_, err = s.pool.Exec(ctx,
		`insert into audit_log (actor, event_type, payload) values ($1, $2, $3::jsonb)`,
		actor, event, string(b))
	if err != nil {
		return fmt.Errorf("store: auditoría: %w", err)
	}
	return nil
}

// --- Sesiones (Task 6) -------------------------------------------------------

// ErrSessionRevoked: la sesión ya estaba revocada al intentar rotarla (otro
// uso del mismo refresh llegó antes).
var ErrSessionRevoked = errors.New("store: sesión ya revocada")

// Session es una fila de sessions con datos de su cuenta. Nunca lleva el
// refresh ni su hash.
type Session struct {
	ID            string
	AccountID     string
	Username      string // accounts.username
	AccountBanned bool   // accounts.banned
	ExpiresAt     time.Time
	CreatedAt     time.Time
	Revoked       bool
}

// TouchLastLogin fija accounts.last_login = at (el reloj lo pone el llamador).
func (s *Store) TouchLastLogin(ctx context.Context, accountID string, at time.Time) error {
	if _, err := s.pool.Exec(ctx, `update accounts set last_login = $2 where id = $1`, accountID, at); err != nil {
		return fmt.Errorf("store: last_login: %w", err)
	}
	return nil
}

const insertSession = `insert into sessions (account_id, token_hash, expires_at, ip, user_agent)
	values ($1, $2, $3, nullif($4, ''), nullif($5, '')) returning id::text`

// CreateSession guarda una sesión con el SHA-256 del refresh (nunca el refresh)
// y devuelve su id. ip y ua vacíos se guardan como NULL.
func (s *Store) CreateSession(ctx context.Context, accountID string, tokenHash [32]byte, expires time.Time, ip, ua string) (string, error) {
	var id string
	if err := s.pool.QueryRow(ctx, insertSession, accountID, tokenHash[:], expires, ip, ua).Scan(&id); err != nil {
		return "", fmt.Errorf("store: crear sesión: %w", err)
	}
	return id, nil
}

// SessionByHash busca la sesión por el hash del refresh (índice único de
// token_hash), revocada o caducada incluidas: decidir es cosa del llamador.
// ErrNotFound si no existe.
func (s *Store) SessionByHash(ctx context.Context, tokenHash [32]byte) (Session, error) {
	var se Session
	err := s.pool.QueryRow(ctx,
		`select s.id::text, s.account_id::text, a.username, a.banned, s.expires_at, s.created_at, s.revoked
		   from sessions s join accounts a on a.id = s.account_id
		  where s.token_hash = $1`, tokenHash[:]).
		Scan(&se.ID, &se.AccountID, &se.Username, &se.AccountBanned, &se.ExpiresAt, &se.CreatedAt, &se.Revoked)
	if errors.Is(err, pgx.ErrNoRows) {
		return Session{}, ErrNotFound
	}
	if err != nil {
		return Session{}, fmt.Errorf("store: leer sesión: %w", err)
	}
	return se, nil
}

// RotateSession revoca oldID y crea la sesión nueva en una sola transacción.
// El update condicional (`and not revoked`) bloquea la fila: de varias
// rotaciones simultáneas del mismo refresh solo una gana; las demás esperan,
// ven la fila ya revocada y reciben ErrSessionRevoked sin crear nada. Como la
// sesión nueva se confirma junto con la revocación, un RevokeAllSessions
// lanzado por quien pierde la carrera la ve y la revoca también.
func (s *Store) RotateSession(ctx context.Context, oldID, accountID string, newHash [32]byte, expires time.Time, ip, ua string) (string, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return "", fmt.Errorf("store: rotar sesión: %w", err)
	}
	defer tx.Rollback(ctx) //nolint:errcheck // sin efecto tras Commit

	tag, err := tx.Exec(ctx,
		`update sessions set revoked = true where id = $1 and account_id = $2 and not revoked`, oldID, accountID)
	if err != nil {
		return "", fmt.Errorf("store: rotar sesión: %w", err)
	}
	if tag.RowsAffected() != 1 {
		return "", ErrSessionRevoked
	}
	var id string
	if err := tx.QueryRow(ctx, insertSession, accountID, newHash[:], expires, ip, ua).Scan(&id); err != nil {
		return "", fmt.Errorf("store: rotar sesión: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return "", fmt.Errorf("store: rotar sesión: %w", err)
	}
	return id, nil
}

// RevokeSession revoca la sesión sessionID SOLO si pertenece a accountID y sigue
// viva. La propiedad la impone el propio SQL (`and account_id = $2`): aunque el
// código Go que llama se equivocara, la sesión de una cuenta nunca se revoca a
// través de otra. nil si esta llamada la revocó; ErrNotFound si no existe, es de
// otra cuenta o ya estaba revocada (el mismo error en los tres casos: sin oráculo).
func (s *Store) RevokeSession(ctx context.Context, sessionID, accountID string) error {
	tag, err := s.pool.Exec(ctx,
		`update sessions set revoked = true where id = $1 and account_id = $2 and not revoked`, sessionID, accountID)
	if err != nil {
		return fmt.Errorf("store: revocar sesión: %w", err)
	}
	if tag.RowsAffected() != 1 {
		return ErrNotFound
	}
	return nil
}

// PurgeExpiredSessions borra las sesiones con expires_at < now (estricto: la que
// caduca justo en now se conserva hasta la pasada siguiente) y devuelve cuántas
// borró. Las revocadas que aún no han caducado se CONSERVAN: /v1/refresh las
// necesita para detectar el reuso de un refresh rotado o cerrado hasta que caduca
// (borrarlas antes convertiría un reuso en un simple «desconocido»). now lo pone el
// llamador (reloj del gateway, inyectable en las pruebas). Usa el índice
// sessions_expires_at_idx.
func (s *Store) PurgeExpiredSessions(ctx context.Context, now time.Time) (int64, error) {
	tag, err := s.pool.Exec(ctx, `delete from sessions where expires_at < $1`, now)
	if err != nil {
		return 0, fmt.Errorf("store: purgar sesiones: %w", err)
	}
	return tag.RowsAffected(), nil
}

// RevokeAllSessions revoca todas las sesiones vivas de la cuenta y devuelve
// cuántas revocó.
func (s *Store) RevokeAllSessions(ctx context.Context, accountID string) (int64, error) {
	tag, err := s.pool.Exec(ctx, `update sessions set revoked = true where account_id = $1 and not revoked`, accountID)
	if err != nil {
		return 0, fmt.Errorf("store: revocar sesiones: %w", err)
	}
	return tag.RowsAffected(), nil
}

// AccountByID busca una cuenta por su id (el llamador pasa un UUID canónico,
// p. ej. el sub ya validado del access token). ErrNotFound si no existe.
func (s *Store) AccountByID(ctx context.Context, id string) (Account, error) {
	var a Account
	err := s.pool.QueryRow(ctx,
		`select id::text, username, password_hash, role, banned, created_at, last_login
		   from accounts where id = $1`, id).
		Scan(&a.ID, &a.Username, &a.PasswordHash, &a.Role, &a.Banned, &a.CreatedAt, &a.LastLogin)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, ErrNotFound
	}
	if err != nil {
		return Account{}, fmt.Errorf("store: leer cuenta: %w", err)
	}
	return a, nil
}

// --- Mundos y personajes (Task 8) ---------------------------------------------

// World es una fila de worlds (solo lo que el gateway usa). EngineAddress es
// host:puerto sin esquema.
type World struct {
	ID            string
	Slug          string
	Name          string
	EngineAddress string
	PVP           bool
	MaxPlayers    int
	Status        string
}

const selectWorld = `select id::text, slug, name, engine_address, pvp, max_players, status from worlds`

func scanWorld(row pgx.Row) (World, error) {
	var w World
	err := row.Scan(&w.ID, &w.Slug, &w.Name, &w.EngineAddress, &w.PVP, &w.MaxPlayers, &w.Status)
	return w, err
}

// ListWorlds devuelve los mundos con status 'active' ordenados por slug en orden de
// BYTES (collate "C"): estable y el mismo que el de Go, sea cual sea la intercalación de
// la base (en_US.utf8 de glibc ignora '-' y pondría "ab" antes que "a-c").
func (s *Store) ListWorlds(ctx context.Context) ([]World, error) {
	rows, err := s.pool.Query(ctx, selectWorld+` where status = 'active' order by slug collate "C"`)
	if err != nil {
		return nil, fmt.Errorf("store: listar mundos: %w", err)
	}
	defer rows.Close()
	var out []World
	for rows.Next() {
		w, err := scanWorld(rows)
		if err != nil {
			return nil, fmt.Errorf("store: listar mundos: %w", err)
		}
		out = append(out, w)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("store: listar mundos: %w", err)
	}
	return out, nil
}

// WorldBySlug devuelve el mundo con ese slug SEA CUAL SEA su status (decidir
// es cosa del llamador). ErrNotFound si no existe.
func (s *Store) WorldBySlug(ctx context.Context, slug string) (World, error) {
	w, err := scanWorld(s.pool.QueryRow(ctx, selectWorld+` where slug = $1`, slug))
	if errors.Is(err, pgx.ErrNoRows) {
		return World{}, ErrNotFound
	}
	if err != nil {
		return World{}, fmt.Errorf("store: leer mundo: %w", err)
	}
	return w, nil
}

// AliveCharacter devuelve el id del personaje vivo de la cuenta en ese mundo
// (como mucho hay uno: índice único parcial characters_one_alive_uidx).
// ErrNotFound si no tiene ninguno vivo.
func (s *Store) AliveCharacter(ctx context.Context, accountID, worldID string) (string, error) {
	var id string
	err := s.pool.QueryRow(ctx,
		`select id::text from characters where account_id = $1 and world_id = $2 and status = 'alive'`,
		accountID, worldID).Scan(&id)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", ErrNotFound
	}
	if err != nil {
		return "", fmt.Errorf("store: leer personaje: %w", err)
	}
	return id, nil
}

// Close cierra el pool y espera a que se devuelvan las conexiones.
func (s *Store) Close() {
	s.pool.Close()
}
