package config

import (
	"strings"
	"testing"
)

const (
	goodJWT    = "jwt-secret-de-prueba-de-32-caracteres-o-mas"
	goodTicket = "ticket-secret-de-prueba-de-32-caracteres-o-mas"
)

// setAll fija las cinco variables con valores válidos. t.Setenv restaura el
// entorno al acabar cada prueba (y el contenedor de pruebas sí trae
// DATABASE_URL/REDIS_URL reales: aquí se sobrescriben).
func setAll(t *testing.T) {
	t.Helper()
	t.Setenv("DATABASE_URL", "postgres://u:p@db:5432/x?sslmode=disable")
	t.Setenv("REDIS_URL", "redis://:p@redis:6379/0")
	t.Setenv("JWT_SECRET", goodJWT)
	t.Setenv("TICKET_SECRET", goodTicket)
	t.Setenv("LISTEN_ADDR", ":8080")
}

func TestLoadOK(t *testing.T) {
	setAll(t)
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load: error inesperado: %v", err)
	}
	if cfg.DatabaseURL != "postgres://u:p@db:5432/x?sslmode=disable" ||
		cfg.RedisURL != "redis://:p@redis:6379/0" ||
		cfg.JWTSecret != goodJWT ||
		cfg.TicketSecret != goodTicket ||
		cfg.ListenAddr != ":8080" {
		t.Fatalf("Load: campos inesperados: %+v", cfg)
	}
}

func TestLoadMissingEnv(t *testing.T) {
	for _, name := range []string{"DATABASE_URL", "REDIS_URL", "JWT_SECRET", "TICKET_SECRET", "LISTEN_ADDR"} {
		t.Run(name, func(t *testing.T) {
			setAll(t)
			t.Setenv(name, "") // vacío cuenta como ausente
			_, err := Load()
			if err == nil {
				t.Fatalf("Load sin %s: se esperaba error", name)
			}
			if !strings.Contains(err.Error(), name) {
				t.Fatalf("Load sin %s: el error no nombra la variable: %q", name, err)
			}
		})
	}
}

func TestLoadShortSecret(t *testing.T) {
	short := strings.Repeat("a", 31)
	for _, name := range []string{"JWT_SECRET", "TICKET_SECRET"} {
		t.Run(name, func(t *testing.T) {
			setAll(t)
			t.Setenv(name, short)
			_, err := Load()
			if err == nil {
				t.Fatalf("Load con %s de 31 caracteres: se esperaba error", name)
			}
			if !strings.Contains(err.Error(), name) {
				t.Fatalf("el error no nombra %s: %q", name, err)
			}
			if strings.Contains(err.Error(), short) {
				t.Fatalf("el error contiene el valor del secreto: %q", err)
			}
		})
	}
	// Exactamente 32 caracteres se acepta.
	setAll(t)
	t.Setenv("JWT_SECRET", strings.Repeat("b", 32))
	t.Setenv("TICKET_SECRET", strings.Repeat("c", 32))
	if _, err := Load(); err != nil {
		t.Fatalf("Load con secretos de 32 caracteres: %v", err)
	}
}
