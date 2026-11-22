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

// Close cierra el pool y espera a que se devuelvan las conexiones.
func (s *Store) Close() {
	s.pool.Close()
}
