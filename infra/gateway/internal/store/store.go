// Package store da acceso a PostgreSQL (pool pgxpool). Las tareas siguientes
// añaden aquí cuentas, sesiones, mundos y auditoría.
package store

import (
	"context"
	"errors"
	"fmt"
	"time"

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

// Close cierra el pool y espera a que se devuelvan las conexiones.
func (s *Store) Close() {
	s.pool.Close()
}
