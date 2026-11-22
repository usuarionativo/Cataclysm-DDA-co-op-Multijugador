package store

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"os"
	"strings"
	"sync"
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

// --- Cuentas y auditoría (Task 5). Usan el PostgreSQL real; nombres únicos y
// limpieza en t.Cleanup (Ruling 4).

func testStore(t *testing.T) *Store {
	t.Helper()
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
	return st
}

// uniqueName devuelve un usuario válido y único: prefijo + 12 hex aleatorios.
func uniqueName(t *testing.T, prefix string) string {
	t.Helper()
	var b [6]byte
	if _, err := rand.Read(b[:]); err != nil {
		t.Fatal(err)
	}
	return prefix + hex.EncodeToString(b[:])
}

// cleanupAccount borra la cuenta (sin distinguir mayúsculas) y sus filas de
// auditoría. Se registra ANTES de crear nada, así que corre aunque la prueba falle.
func cleanupAccount(t *testing.T, st *Store, username string) {
	t.Helper()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := st.pool.Exec(ctx, `delete from audit_log where lower(actor) = lower($1)`, username); err != nil {
			t.Errorf("limpieza audit_log: %v", err)
		}
		if _, err := st.pool.Exec(ctx, `delete from accounts where lower(username) = lower($1)`, username); err != nil {
			t.Errorf("limpieza accounts: %v", err)
		}
	})
}

const fakePHC = "$argon2id$v=19$m=65536,t=1,p=4$c2FsdHNhbHRzYWx0c2FsdA$aGFzaGhhc2hoYXNoaGFzaGhhc2hoYXNoaGFzaGhhc2g"

func TestCreateAccountAndLookup(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	name := uniqueName(t, "st5_")
	cleanupAccount(t, st, name)

	id, err := st.CreateAccount(ctx, name, fakePHC)
	if err != nil {
		t.Fatalf("CreateAccount: %v", err)
	}
	if len(id) != 36 || strings.Count(id, "-") != 4 {
		t.Fatalf("id = %q, se esperaba un uuid", id)
	}
	// La búsqueda no distingue mayúsculas (usa el índice lower(username)).
	acc, err := st.AccountByUsername(ctx, strings.ToUpper(name))
	if err != nil {
		t.Fatalf("AccountByUsername: %v", err)
	}
	if acc.ID != id || acc.Username != name || acc.PasswordHash != fakePHC || acc.Role != "player" || acc.Banned || acc.LastLogin != nil {
		t.Fatalf("cuenta leída inesperada: %+v", acc)
	}
	if acc.CreatedAt.IsZero() {
		t.Fatal("created_at vacío")
	}
}

func TestAccountByUsernameNotFound(t *testing.T) {
	st := testStore(t)
	_, err := st.AccountByUsername(context.Background(), uniqueName(t, "nadie_"))
	if !errors.Is(err, ErrNotFound) {
		t.Fatalf("err = %v, se esperaba ErrNotFound", err)
	}
}

func TestCreateAccountDuplicateIsUsernameTaken(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	name := uniqueName(t, "dup_")
	cleanupAccount(t, st, name)
	if _, err := st.CreateAccount(ctx, name, fakePHC); err != nil {
		t.Fatalf("primera: %v", err)
	}
	// Mismo nombre y mismo nombre en mayúsculas: el índice único es lower(username).
	for _, n := range []string{name, strings.ToUpper(name)} {
		_, err := st.CreateAccount(ctx, n, fakePHC)
		if !errors.Is(err, ErrUsernameTaken) {
			t.Fatalf("CreateAccount(%q) duplicada: err = %v, se esperaba ErrUsernameTaken", n, err)
		}
	}
}

// 20 inserciones simultáneas del mismo nombre: exactamente una gana y las demás
// reciben ErrUsernameTaken (nunca otro error).
func TestCreateAccountConcurrent(t *testing.T) {
	st := testStore(t)
	name := uniqueName(t, "conc_")
	cleanupAccount(t, st, name)

	const n = 20
	var wg sync.WaitGroup
	start := make(chan struct{})
	errs := make([]error, n)
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
			defer cancel()
			_, errs[i] = st.CreateAccount(ctx, name, fakePHC)
		}(i)
	}
	close(start)
	wg.Wait()
	ok, taken := 0, 0
	for _, err := range errs {
		switch {
		case err == nil:
			ok++
		case errors.Is(err, ErrUsernameTaken):
			taken++
		default:
			t.Errorf("error inesperado: %v", err)
		}
	}
	if ok != 1 || taken != n-1 {
		t.Fatalf("éxitos=%d ocupados=%d; se esperaba 1 y %d", ok, taken, n-1)
	}
}

func TestAudit(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	actor := uniqueName(t, "aud_")
	cleanupAccount(t, st, actor)

	if err := st.Audit(ctx, actor, "register", map[string]any{"account_id": "x-1", "n": 3}); err != nil {
		t.Fatalf("Audit: %v", err)
	}
	if err := st.Audit(ctx, actor, "otro", nil); err != nil {
		t.Fatalf("Audit con payload nil: %v", err)
	}
	rows, err := st.pool.Query(ctx, `select event_type, payload::text, world_id is null from audit_log where actor = $1 order by id`, actor)
	if err != nil {
		t.Fatal(err)
	}
	defer rows.Close()
	var got []string
	for rows.Next() {
		var ev, payload string
		var noWorld bool
		if err := rows.Scan(&ev, &payload, &noWorld); err != nil {
			t.Fatal(err)
		}
		if !noWorld {
			t.Errorf("world_id debería ser null")
		}
		got = append(got, ev+" "+payload)
	}
	if err := rows.Err(); err != nil {
		t.Fatal(err)
	}
	want := []string{`register {"n": 3, "account_id": "x-1"}`, `otro {}`}
	if strings.Join(got, "|") != strings.Join(want, "|") {
		t.Fatalf("filas = %q, se esperaba %q", got, want)
	}
}
