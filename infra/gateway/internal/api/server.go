// Package api contiene el servidor HTTP del gateway: rutas, middleware y
// respuestas JSON. Todas las respuestas de error tienen la forma
// {"error":"<código>"} y nunca incluyen detalles internos.
package api

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"log/slog"
	"mime"
	"net"
	"net/http"
	"net/netip"
	"strconv"
	"strings"
	"time"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/config"
	"github.com/cdda-coop/infra/gateway/internal/store"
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

	// --- Task 6: login y sesiones ---

	// AccountByUsername busca con lower(username) = lower($1); store.ErrNotFound
	// si no existe. Llamarlo SOLO con un usuario ya normalizado por
	// auth.NormalizeUsername (con collation en_US.utf8, lower() pliega Unicode:
	// el signo Kelvin encontraría la cuenta "k…").
	AccountByUsername(ctx context.Context, username string) (store.Account, error)
	// TouchLastLogin fija accounts.last_login = at.
	TouchLastLogin(ctx context.Context, accountID string, at time.Time) error
	// CreateSession guarda una sesión (solo el SHA-256 del refresh) y devuelve su id.
	CreateSession(ctx context.Context, accountID string, tokenHash [32]byte, expires time.Time, ip, ua string) (string, error)
	// SessionByHash devuelve la sesión con ese hash (revocada o caducada
	// incluidas) junto con el usuario y el baneo de su cuenta; store.ErrNotFound
	// si no existe.
	SessionByHash(ctx context.Context, tokenHash [32]byte) (store.Session, error)
	// RotateSession revoca oldID y crea la sesión nueva en UNA transacción;
	// store.ErrSessionRevoked si oldID ya estaba revocada (otro la rotó antes).
	RotateSession(ctx context.Context, oldID, accountID string, newHash [32]byte, expires time.Time, ip, ua string) (string, error)
	// RevokeSession revoca la sesión SOLO si es de accountID y está viva (predicado
	// en el SQL); nil si esta llamada la revocó, store.ErrNotFound si no existe, es
	// de otra cuenta o ya estaba revocada (sin distinguir).
	RevokeSession(ctx context.Context, sessionID, accountID string) error
	// RevokeAllSessions revoca todas las sesiones vivas de la cuenta y devuelve cuántas.
	RevokeAllSessions(ctx context.Context, accountID string) (int64, error)

	// --- Task 8: mundos y ticket de entrada ---

	// AccountByID busca la cuenta por id (UUID canónico); store.ErrNotFound si
	// no existe. /v1/join la usa para re-comprobar existencia y baneo.
	AccountByID(ctx context.Context, id string) (store.Account, error)
	// ListWorlds devuelve solo los mundos 'active', ordenados por slug.
	ListWorlds(ctx context.Context) ([]store.World, error)
	// WorldBySlug devuelve el mundo sea cual sea su status; store.ErrNotFound
	// si no existe.
	WorldBySlug(ctx context.Context, slug string) (store.World, error)
	// AliveCharacter devuelve el id del personaje vivo de la cuenta en el
	// mundo; store.ErrNotFound si no tiene.
	AliveCharacter(ctx context.Context, accountID, worldID string) (string, error)
}

// RateLimiter cuenta un intento con esa clave y decide si cabe en el límite
// (limit intentos por ventana fija). retryAfter es lo que falta para que acabe
// la ventana actual (para la cabecera Retry-After). Un error (p. ej. Redis
// caído) hace que el servidor responda 503: nunca se omite el límite.
// Lo implementa ratelimit.Redis (Task 7).
type RateLimiter interface {
	Allow(ctx context.Context, key string, limit int, window time.Duration) (allowed bool, retryAfter time.Duration, err error)
}

// Límites de peticiones (Task 7): ventana fija de 60 s.
const (
	rateWindow = 60 * time.Second
	// globalLimit: peticiones por IP (clave "ip:<ip>") a CUALQUIER ruta.
	globalLimit = 60
	// loginLimit: intentos de login por IP y usuario normalizado (clave
	// "login:<ip>:<usuario>" o "login:<ip>:invalid").
	loginLimit = 5
)

// rateLimitIP es la IP que identifica al cliente en las claves de límite: el
// host de RemoteAddr (la conexión TCP; NUNCA X-Forwarded-For, X-Real-IP ni
// Forwarded, que el cliente falsifica; detrás de un proxy habrá que cambiarlo).
// IPv4 tal cual; IPv4 mapeada en IPv6 → IPv4; IPv6 → su prefijo /64 sin zona
// (un cliente IPv6 suele controlar un /64 entero). Si no es una IP válida →
// "unknown" (nunca el texto recibido; en la práctica net/http siempre da ip:puerto).
func rateLimitIP(remoteAddr string) string {
	host := remoteAddr
	if h, _, err := net.SplitHostPort(remoteAddr); err == nil {
		host = h
	}
	addr, err := netip.ParseAddr(host)
	if err != nil {
		return "unknown"
	}
	addr = addr.WithZone("").Unmap()
	if addr.Is4() {
		return addr.String()
	}
	p, err := addr.Prefix(64)
	if err != nil {
		return "unknown"
	}
	return p.String()
}

// retryAfterSeconds convierte lo que falta de ventana en segundos para
// Retry-After: redondeo hacia arriba, entre 1 y la ventana.
func retryAfterSeconds(d, window time.Duration) int {
	secs := int((d + time.Second - 1) / time.Second)
	maxSecs := int((window + time.Second - 1) / time.Second)
	if secs < 1 {
		secs = 1
	}
	if secs > maxSecs {
		secs = maxSecs
	}
	return secs
}

// allowRequest consulta el limitador. Si la petición cabe devuelve true; si
// no, responde 429 {"error":"rate_limited"} con Retry-After (mismo cuerpo y
// cabeceras sea cual sea la clave: no es un oráculo de cuentas) o, si el
// limitador falla (Redis caído o lento), 503 {"error":"unavailable"} con
// Retry-After: 1 (la misma política que el 503 de la cola de argon2): el límite
// falla CERRADO, nunca se omite. Vale para los dos puntos que lo llaman (límite
// global y límite de login).
func (s *Server) allowRequest(w http.ResponseWriter, r *http.Request, key string, limit int) bool {
	ok, retry, err := s.rl.Allow(r.Context(), key, limit, rateWindow)
	if err != nil {
		slog.Warn("límite de peticiones: el limitador falló; se responde 503", "err", err)
		w.Header().Set("Retry-After", "1")
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return false
	}
	if !ok {
		w.Header().Set("Retry-After", strconv.Itoa(retryAfterSeconds(retry, rateWindow)))
		writeError(w, http.StatusTooManyRequests, "rate_limited")
		return false
	}
	return true
}

// limitGlobal aplica el límite global por IP a TODA petición (todas las rutas,
// /healthz incluido) antes de leer el cuerpo.
func (s *Server) limitGlobal(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if !s.allowRequest(w, r, "ip:"+rateLimitIP(r.RemoteAddr), globalLimit) {
			return
		}
		next.ServeHTTP(w, r)
	})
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

	// decoyHash es un hash PHC de una contraseña aleatoria que nadie conoce,
	// calculado UNA vez en NewServer con s.hashPassword (mismos parámetros que
	// las cuentas reales). El login verifica contra él cuando el usuario no
	// existe o es inválido, para que el coste (una verificación argon2 por
	// s.verify: mismo semáforo, misma espera) sea igual que con una contraseña
	// mala (Review Focus 2).
	decoyHash string
	// jwtSecret es cfg.JWTSecret como bytes (firma de los access tokens).
	jwtSecret []byte
	// ticketSecret es cfg.TicketSecret como bytes (firma de los tickets de
	// entrada; el motor C++ comparte este secreto).
	ticketSecret []byte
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
		jwtSecret:      []byte(cfg.JWTSecret),
		ticketSecret:   []byte(cfg.TicketSecret),
	}
	s.decoyHash = mustDecoyHash(s.hashPassword)

	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", s.handleHealthz)
	// Los POST JSON exigen Content-Type application/json (Ruling 8) antes de
	// leer el cuerpo. RequireAuth va POR RUTA (nunca envolviendo el mux), para
	// que /healthz y el 404 sigan sin autenticación.
	// Límites (Task 7): el global por IP va en la cadena de abajo; el de login
	// (IP + usuario), dentro de handleLogin tras normalizar el usuario y antes
	// de buscar la cuenta y de s.verify (ver login.go).
	mux.Handle("POST /v1/register", requireJSON(http.HandlerFunc(s.handleRegister)))
	mux.Handle("POST /v1/login", requireJSON(http.HandlerFunc(s.handleLogin)))
	mux.Handle("POST /v1/refresh", requireJSON(http.HandlerFunc(s.handleRefresh)))
	mux.Handle("POST /v1/logout", s.RequireAuth(requireJSON(http.HandlerFunc(s.handleLogout))))
	// Task 8: solo el límite global por IP; /v1/join además re-comprueba en la
	// base que la cuenta existe y no está baneada (worlds.go).
	mux.Handle("GET /v1/worlds", s.RequireAuth(http.HandlerFunc(s.handleWorlds)))
	mux.Handle("POST /v1/join", s.RequireAuth(requireJSON(http.HandlerFunc(s.handleJoin))))
	mux.HandleFunc("/", handleNotFound)

	// Orden: el recover es el más externo; después el límite global por IP
	// (antes de leer nada del cuerpo, en todas las rutas); después el límite de
	// cuerpo, que se aplica a todo.
	s.handler = recoverPanics(s.limitGlobal(limitBody(maxBodyBytes, mux)))
	return s
}

// mustDecoyHash calcula el hash señuelo de una contraseña aleatoria de 32
// bytes. Falla solo si no hay entropía: entonces el gateway no debe arrancar.
func mustDecoyHash(hash func(string) (string, error)) string {
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		panic("api: sin entropía para el hash señuelo")
	}
	phc, err := hash(hex.EncodeToString(b))
	if err != nil {
		panic("api: no se pudo calcular el hash señuelo")
	}
	return phc
}

// requireJSON responde 415 {"error":"unsupported_media_type"} SIN leer el
// cuerpo salvo que haya exactamente una cabecera Content-Type con el tipo
// application/json (sin distinguir mayúsculas) y, como mucho, el parámetro
// charset=utf-8. Un formulario HTML cruzado no puede enviar ese tipo sin
// preflight CORS (Ruling 8).
func requireJSON(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if !isJSONContentType(r.Header.Values("Content-Type")) {
			writeError(w, http.StatusUnsupportedMediaType, "unsupported_media_type")
			return
		}
		next.ServeHTTP(w, r)
	})
}

func isJSONContentType(values []string) bool {
	if len(values) != 1 {
		return false
	}
	mt, params, err := mime.ParseMediaType(values[0])
	if err != nil || mt != "application/json" {
		return false
	}
	for k, v := range params {
		if k != "charset" || !strings.EqualFold(v, "utf-8") {
			return false
		}
	}
	return true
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
