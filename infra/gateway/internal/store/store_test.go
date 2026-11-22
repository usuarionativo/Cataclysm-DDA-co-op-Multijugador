package store

import (
	"context"
	"os"
	"strings"
	"testing"
	"time"
)

// TestNewPingClose usa el PostgreSQL real de compose (DATABASE_URL lo pone el
// servicio gateway-test). No escribe datos.
func TestNewPingClose(t *testing.T) {
	url := os.Getenv("DATABASE_URL")
	if url == "" {
		t.Skip("DATABASE_URL no definida: se omite la prueba contra PostgreSQL")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	st, err := New(ctx, url)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	t.Cleanup(st.Close)
	if err := st.Ping(ctx); err != nil {
		t.Fatalf("Ping: %v", err)
	}
}

// Un host inexistente falla en New y el error no contiene la contraseña.
func TestNewUnreachableHidesPassword(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	const pw = "contrasenaSecretaDePrueba"
	_, err := New(ctx, "postgres://u:"+pw+"@127.0.0.1:1/x?sslmode=disable&connect_timeout=1")
	if err == nil {
		t.Fatal("New contra un puerto cerrado: se esperaba error")
	}
	if strings.Contains(err.Error(), pw) {
		t.Fatalf("el error contiene la contraseña: %q", err)
	}
}

func TestNewInvalidURLHidesPassword(t *testing.T) {
	const pw = "otraContrasenaSecreta"
	_, err := New(context.Background(), "postgres://u:"+pw+"@host:notaport/x")
	if err == nil {
		t.Fatal("New con URL inválida: se esperaba error")
	}
	if strings.Contains(err.Error(), pw) {
		t.Fatalf("el error contiene la contraseña: %q", err)
	}
}
