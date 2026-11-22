package api

import (
	"context"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/cdda-coop/infra/gateway/internal/config"
)

// fakeStore implementa Store; pingErr decide la respuesta de Ping. createErr y
// auditErr deciden las de CreateAccount y Audit (register_test.go). Seguro para
// uso concurrente.
type fakeStore struct {
	mu        sync.Mutex
	pingErr   error
	pings     int
	createErr error
	auditErr  error
	creates   []string // usuarios recibidos por CreateAccount
	hashes    []string // hashes recibidos por CreateAccount
	audits    []fakeAudit
}

type fakeAudit struct {
	actor, event string
	payload      map[string]any
}

const fakeAccountID = "00000000-0000-4000-8000-000000000001"

func (f *fakeStore) Ping(ctx context.Context) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.pings++
	return f.pingErr
}

func (f *fakeStore) CreateAccount(ctx context.Context, username, hash string) (string, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.creates = append(f.creates, username)
	f.hashes = append(f.hashes, hash)
	if f.createErr != nil {
		return "", f.createErr
	}
	return fakeAccountID, nil
}

func (f *fakeStore) Audit(ctx context.Context, actor, event string, payload map[string]any) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.audits = append(f.audits, fakeAudit{actor, event, payload})
	return f.auditErr
}

// allowAll implementa RateLimiter dejando pasar todo (solo pruebas).
type allowAll struct{}

func (allowAll) Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, error) {
	return true, nil
}

func testConfig() config.Config {
	return config.Config{
		DatabaseURL:  "postgres://unused",
		RedisURL:     "redis://unused",
		JWTSecret:    strings.Repeat("j", 32),
		TicketSecret: strings.Repeat("t", 32),
		ListenAddr:   ":0",
	}
}

func fixedNow() time.Time { return time.Date(2026, 11, 22, 12, 0, 0, 0, time.UTC) }

func do(t *testing.T, h http.Handler, method, path string, body io.Reader) *httptest.ResponseRecorder {
	t.Helper()
	req := httptest.NewRequest(method, path, body)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	return rec
}

func assertJSON(t *testing.T, rec *httptest.ResponseRecorder, wantCode int, wantBody string) {
	t.Helper()
	if rec.Code != wantCode {
		t.Fatalf("código = %d, se esperaba %d (cuerpo %q)", rec.Code, wantCode, rec.Body.String())
	}
	if got := rec.Body.String(); got != wantBody {
		t.Fatalf("cuerpo = %q, se esperaba %q", got, wantBody)
	}
	if ct := rec.Header().Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q, se esperaba application/json", ct)
	}
}

func TestHealthzOK(t *testing.T) {
	st := &fakeStore{}
	h := NewServer(testConfig(), st, allowAll{}, fixedNow)
	rec := do(t, h, http.MethodGet, "/healthz", nil)
	assertJSON(t, rec, http.StatusOK, `{"status":"ok"}`)
	if st.pings != 1 {
		t.Fatalf("Ping llamado %d veces, se esperaba 1", st.pings)
	}
}

func TestHealthzDBDown(t *testing.T) {
	st := &fakeStore{pingErr: errors.New("connection refused (detalle interno)")}
	h := NewServer(testConfig(), st, allowAll{}, fixedNow)
	rec := do(t, h, http.MethodGet, "/healthz", nil)
	assertJSON(t, rec, http.StatusServiceUnavailable, `{"error":"unavailable"}`)
}

func TestUnknownPathNotFound(t *testing.T) {
	h := NewServer(testConfig(), &fakeStore{}, allowAll{}, fixedNow)
	for _, tc := range []struct{ method, path string }{
		{http.MethodGet, "/"},
		{http.MethodGet, "/no/existe"},
		{http.MethodPost, "/v1/nada"},
		{http.MethodGet, "/healthz/extra"},
		{http.MethodDelete, "/v1/worlds/%00"},
	} {
		rec := do(t, h, tc.method, tc.path, nil)
		assertJSON(t, rec, http.StatusNotFound, `{"error":"not_found"}`)
	}
}

// readAllHandler simula un manejador POST: lee el cuerpo entero y responde 413
// si el límite se superó al leer (cuerpos sin Content-Length).
func readAllHandler(t *testing.T, seen *int) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, err := io.ReadAll(r.Body)
		if err != nil {
			if isBodyTooLarge(err) {
				writeError(w, http.StatusRequestEntityTooLarge, "payload_too_large")
				return
			}
			t.Errorf("error de lectura inesperado: %v", err)
			writeError(w, http.StatusBadRequest, "bad_request")
			return
		}
		*seen = len(b)
		writeJSON(w, http.StatusOK, map[string]int{"len": len(b)})
	})
}

func TestBodyLimit(t *testing.T) {
	var seen int
	h := limitBody(maxBodyBytes, readAllHandler(t, &seen))

	// Exactamente 4 KiB: pasa.
	rec := do(t, h, http.MethodPost, "/x", strings.NewReader(strings.Repeat("a", 4096)))
	if rec.Code != http.StatusOK || seen != 4096 {
		t.Fatalf("4096 bytes: código %d, leídos %d", rec.Code, seen)
	}

	// 4 KiB + 1 con Content-Length: el middleware corta antes de llamar al manejador.
	seen = -1
	rec = do(t, h, http.MethodPost, "/x", strings.NewReader(strings.Repeat("a", 4097)))
	assertJSON(t, rec, http.StatusRequestEntityTooLarge, `{"error":"payload_too_large"}`)
	if seen != -1 {
		t.Fatalf("el manejador se ejecutó con un cuerpo demasiado grande")
	}

	// Sin Content-Length (chunked): MaxBytesReader corta durante la lectura.
	req := httptest.NewRequest(http.MethodPost, "/x", io.MultiReader(strings.NewReader(strings.Repeat("b", 10000))))
	req.ContentLength = -1
	rec = httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	assertJSON(t, rec, http.StatusRequestEntityTooLarge, `{"error":"payload_too_large"}`)
}

// El servidor completo aplica el límite a cualquier ruta (aunque aún no haya rutas POST).
func TestServerAppliesBodyLimit(t *testing.T) {
	h := NewServer(testConfig(), &fakeStore{}, allowAll{}, fixedNow)
	rec := do(t, h, http.MethodPost, "/v1/register", strings.NewReader(strings.Repeat("a", 5000)))
	assertJSON(t, rec, http.StatusRequestEntityTooLarge, `{"error":"payload_too_large"}`)
}

func TestRecoverPanic(t *testing.T) {
	h := recoverPanics(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		panic("boom")
	}))
	rec := do(t, h, http.MethodGet, "/", nil)
	assertJSON(t, rec, http.StatusInternalServerError, `{"error":"internal"}`)
}
