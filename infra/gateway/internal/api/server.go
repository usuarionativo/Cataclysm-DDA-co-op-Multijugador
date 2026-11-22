// Package api contiene el servidor HTTP del gateway: rutas, middleware y
// respuestas JSON. Todas las respuestas de error tienen la forma
// {"error":"<código>"} y nunca incluyen detalles internos.
package api

import (
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"time"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/config"
)

// maxBodyBytes es el tamaño máximo de un cuerpo de petición (4 KiB).
const maxBodyBytes = 4 << 10

// pingTimeout limita lo que espera /healthz a PostgreSQL.
const pingTimeout = 2 * time.Second

// Store es lo que el servidor necesita del almacén. *store.Store la implementa;
// las pruebas usan un doble. Las tareas siguientes añaden métodos aquí
// (Ruling 1).
type Store interface {
	Ping(ctx context.Context) error
	// CreateAccount inserta la cuenta y devuelve su uuid; store.ErrUsernameTaken
	// si el usuario ya existe (sin distinguir mayúsculas).
	CreateAccount(ctx context.Context, username, hash string) (string, error)
	// Audit añade una fila a audit_log (world_id null). payload nunca lleva secretos.
	Audit(ctx context.Context, actor, event string, payload map[string]any) error
}

// RateLimiter decide si una petición con esa clave cabe en el límite
// (limit peticiones por ventana). Lo implementa el paquete ratelimit (Task 7).
type RateLimiter interface {
	Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, error)
}

// Server es el http.Handler del gateway. Sus campos son reemplazables desde las
// pruebas del paquete (p. ej. un verificador de contraseñas que cuente llamadas,
// Ruling 5): NewServer(...).(*Server).
type Server struct {
	cfg     config.Config
	st      Store
	rl      RateLimiter
	now     func() time.Time
	handler http.Handler

	// hashPassword y verifyPassword son auth.HashPassword y auth.VerifyPassword
	// en producción; las pruebas los sustituyen (p. ej. para contar
	// verificaciones, Ruling 5). Llamarlos SIEMPRE a través de s.hash / s.verify,
	// que respetan argonSem.
	hashPassword   func(pw string) (string, error)
	verifyPassword func(pw, phc string) (bool, error)
	// argonSem limita las operaciones argon2id simultáneas (cada una reserva
	// 64 MiB): capacidad maxConcurrentArgon().
	argonSem chan struct{}
	// argonWait es lo máximo que una petición espera un hueco de argonSem antes
	// de recibir 503 (argonWaitTimeout en producción; las pruebas lo acortan).
	argonWait time.Duration
}

// NewServer construye el handler con todas las rutas y middlewares.
// now se inyecta para que las pruebas controlen el reloj.
func NewServer(cfg config.Config, st Store, rl RateLimiter, now func() time.Time) http.Handler {
	s := &Server{
		cfg: cfg, st: st, rl: rl, now: now,
		hashPassword:   auth.HashPassword,
		verifyPassword: auth.VerifyPassword,
		argonSem:       make(chan struct{}, maxConcurrentArgon()),
		argonWait:      argonWaitTimeout,
	}

	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", s.handleHealthz)
	mux.HandleFunc("POST /v1/register", s.handleRegister)
	mux.HandleFunc("/", handleNotFound)

	// Orden: el recover es el más externo; el límite de cuerpo se aplica a todo.
	s.handler = recoverPanics(limitBody(maxBodyBytes, mux))
	return s
}

func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	s.handler.ServeHTTP(w, r)
}

func (s *Server) handleHealthz(w http.ResponseWriter, r *http.Request) {
	ctx, cancel := context.WithTimeout(r.Context(), pingTimeout)
	defer cancel()
	if err := s.st.Ping(ctx); err != nil {
		// El error de pgx no lleva la contraseña; se registra para diagnosticar.
		slog.Warn("healthz: PostgreSQL no responde", "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}
	writeJSON(w, http.StatusOK, map[string]string{"status": "ok"})
}

func handleNotFound(w http.ResponseWriter, r *http.Request) {
	writeError(w, http.StatusNotFound, "not_found")
}

// limitBody limita el cuerpo de cada petición a max bytes. Si Content-Length ya
// lo supera responde 413 sin llamar al siguiente handler; si no (p. ej. cuerpo
// chunked), envuelve el cuerpo con http.MaxBytesReader y el handler que lo lea
// recibe un *http.MaxBytesError (comprobar con isBodyTooLarge y responder 413).
func limitBody(max int64, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.ContentLength > max {
			writeError(w, http.StatusRequestEntityTooLarge, "payload_too_large")
			return
		}
		r.Body = http.MaxBytesReader(w, r.Body, max)
		next.ServeHTTP(w, r)
	})
}

// isBodyTooLarge indica si err viene de superar el límite de limitBody.
func isBodyTooLarge(err error) bool {
	var mbe *http.MaxBytesError
	return errors.As(err, &mbe)
}

// recoverPanics convierte un pánico en un 500 {"error":"internal"} y lo
// registra sin el cuerpo de la petición.
func recoverPanics(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		defer func() {
			if v := recover(); v != nil {
				if v == http.ErrAbortHandler {
					panic(v)
				}
				slog.Error("pánico en handler", "method", r.Method, "path", r.URL.Path, "panic", v)
				writeError(w, http.StatusInternalServerError, "internal")
			}
		}()
		next.ServeHTTP(w, r)
	})
}

// writeJSON escribe v como JSON (sin salto de línea final).
func writeJSON(w http.ResponseWriter, code int, v any) {
	b, err := json.Marshal(v)
	if err != nil {
		code = http.StatusInternalServerError
		b = []byte(`{"error":"internal"}`)
	}
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	_, _ = w.Write(b)
}

// writeError escribe {"error":"<code>"}.
func writeError(w http.ResponseWriter, status int, code string) {
	writeJSON(w, status, map[string]string{"error": code})
}
