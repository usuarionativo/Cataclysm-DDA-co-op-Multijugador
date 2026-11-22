// Package config lee la configuración del gateway desde variables de entorno.
package config

import (
	"fmt"
	"os"
)

// MinSecretLen es la longitud mínima (en bytes) de JWT_SECRET y TICKET_SECRET.
const MinSecretLen = 32

// Config es la configuración completa del gateway. Todos los campos son obligatorios.
type Config struct {
	DatabaseURL  string // DATABASE_URL (postgres://...)
	RedisURL     string // REDIS_URL (redis://...)
	JWTSecret    string // JWT_SECRET, >= 32 caracteres
	TicketSecret string // TICKET_SECRET, >= 32 caracteres
	ListenAddr   string // LISTEN_ADDR, p. ej. ":8080"
}

// Load lee las variables de entorno. Una variable vacía cuenta como ausente.
// Los errores nombran la variable pero nunca incluyen su valor.
func Load() (Config, error) {
	type envVar struct {
		name string
		dst  *string
	}
	var cfg Config
	vars := []envVar{
		{"DATABASE_URL", &cfg.DatabaseURL},
		{"REDIS_URL", &cfg.RedisURL},
		{"JWT_SECRET", &cfg.JWTSecret},
		{"TICKET_SECRET", &cfg.TicketSecret},
		{"LISTEN_ADDR", &cfg.ListenAddr},
	}
	for _, v := range vars {
		val := os.Getenv(v.name)
		if val == "" {
			return Config{}, fmt.Errorf("config: falta la variable de entorno %s", v.name)
		}
		*v.dst = val
	}
	for _, s := range []struct{ name, val string }{
		{"JWT_SECRET", cfg.JWTSecret},
		{"TICKET_SECRET", cfg.TicketSecret},
	} {
		if len(s.val) < MinSecretLen {
			return Config{}, fmt.Errorf("config: %s debe tener al menos %d caracteres", s.name, MinSecretLen)
		}
	}
	// Secretos distintos: en I3 TICKET_SECRET se copiará al entorno del motor C++; si fuera
	// igual a JWT_SECRET, una fuga del motor permitiría falsificar access tokens de cualquier
	// cuenta. El error nombra ambas variables, nunca su valor.
	if cfg.JWTSecret == cfg.TicketSecret {
		return Config{}, fmt.Errorf("config: JWT_SECRET y TICKET_SECRET deben ser distintos")
	}
	return cfg, nil
}
