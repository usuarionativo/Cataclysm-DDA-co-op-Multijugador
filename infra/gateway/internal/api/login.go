package api

import (
	"context"
	"errors"
	"log/slog"
	"net"
	"net/http"
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/store"
)

const (
	// maxUserAgentBytes: el User-Agent se guarda en sessions saneado (solo
	// caracteres imprimibles, UTF-8 válido) y truncado a este tamaño.
	maxUserAgentBytes = 256
	// maxIPBytes: tope defensivo de la IP guardada (sale de RemoteAddr).
	maxIPBytes = 64
	// invalidActor es el actor de auditoría de un login_fail con un usuario
	// que no supera auth.NormalizeUsername: nunca se guarda el texto recibido
	// (podría ser enorme u hostil).
	invalidActor = "invalid"
)

// accountIDKey es la clave de contexto donde RequireAuth deja el account_id.
type accountIDKey struct{}

// AccountIDFromContext devuelve el account_id que RequireAuth puso en el
// contexto (sub del access token ya validado).
func AccountIDFromContext(ctx context.Context) (string, bool) {
	id, ok := ctx.Value(accountIDKey{}).(string)
	return id, ok && id != ""
}

// RequireAuth exige "Authorization: Bearer <access token>" válido (HS256, no
// caducado, con el reloj s.now). Si lo es, pasa al siguiente handler con el
// account_id en el contexto (AccountIDFromContext); si no, responde
// 401 {"error":"unauthorized"} con WWW-Authenticate: Bearer sin leer el cuerpo.
// Se aplica POR RUTA en NewServer. No consulta la base: un baneo no invalida
// los access tokens ya emitidos (como mucho 15 min).
func (s *Server) RequireAuth(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		id, ok := s.bearerAccount(r)
		if !ok {
			writeUnauthorized(w)
			return
		}
		next.ServeHTTP(w, r.WithContext(context.WithValue(r.Context(), accountIDKey{}, id)))
	})
}

// writeUnauthorized es la respuesta única de "no autenticado": 401
// {"error":"unauthorized"} con WWW-Authenticate: Bearer. La usan RequireAuth y
// /v1/join (cuenta borrada o baneada), para que ambos casos sean idénticos.
func writeUnauthorized(w http.ResponseWriter) {
	w.Header().Set("WWW-Authenticate", "Bearer")
	writeError(w, http.StatusUnauthorized, "unauthorized")
}

// bearerAccount valida la cabecera Authorization: exactamente una, esquema
// "Bearer" (sin distinguir mayúsculas), un espacio y el token.
func (s *Server) bearerAccount(r *http.Request) (string, bool) {
	vals := r.Header.Values("Authorization")
	if len(vals) != 1 {
		return "", false
	}
	scheme, tok, found := strings.Cut(vals[0], " ")
	if !found || !strings.EqualFold(scheme, "Bearer") || tok == "" {
		return "", false
	}
	id, err := auth.ParseAccessToken(s.jwtSecret, tok, s.now())
	if err != nil {
		return "", false
	}
	return id, true
}

type loginRequest struct {
	Username string `json:"username"`
	Password string `json:"password"`
}

type refreshRequest struct {
	RefreshToken string `json:"refresh_token"`
}

type tokenResponse struct {
	AccessToken  string `json:"access_token"`
	RefreshToken string `json:"refresh_token"`
	ExpiresIn    int    `json:"expires_in"`
}

// handleLogin: POST /v1/login {"username","password"}.
// 200 {"access_token","refresh_token","expires_in":900}; 401 invalid_credentials
// IDÉNTICO (código, cuerpo, cabeceras y una verificación argon2) para usuario
// inválido, inexistente, contraseña mala o cuenta baneada; 400 bad_request;
// 413; 415; 503 unavailable (base de datos, o sin turno de argon2 a tiempo,
// con Retry-After: 1, igual para cualquier usuario).
func (s *Server) handleLogin(w http.ResponseWriter, r *http.Request) {
	var req *loginRequest // puntero: el literal null se rechaza como bad_request
	if !decodeJSON(w, r, &req) {
		return
	}
	if req == nil {
		writeError(w, http.StatusBadRequest, "bad_request")
		return
	}
	ctx := r.Context()

	// Normalizar SIEMPRE antes de buscar: con collation en_US.utf8,
	// lower('Kadmin') = 'kadmin' y la búsqueda encontraría otra cuenta.
	username, valid := auth.NormalizeUsername(req.Username)

	// Límite de login por IP + usuario normalizado (o invalidActor si no es
	// válido; el usuario normalizado solo tiene [a-z0-9_], así que no puede
	// inyectar nada en la clave). AQUÍ, antes de tocar la base y antes de
	// s.verify: un intento bloqueado no cuesta argon2, ni búsqueda, ni
	// auditoría. Respuesta idéntica exista o no la cuenta. No hay clave solo
	// por usuario (Ruling 9: permitiría bloquear a una víctima a voluntad).
	limitUser := username
	if !valid {
		limitUser = invalidActor
	}
	if !s.allowRequest(w, r, "login:"+rateLimitIP(r.RemoteAddr)+":"+limitUser, loginLimit) {
		return
	}

	var acc store.Account
	found := false
	if valid {
		a, err := s.st.AccountByUsername(ctx, username)
		switch {
		case err == nil:
			acc, found = a, true
		case errors.Is(err, store.ErrNotFound):
		default:
			slog.Error("login: no se pudo leer la cuenta", "err", err)
			writeError(w, http.StatusServiceUnavailable, "unavailable")
			return
		}
	}

	// Siempre exactamente una verificación: contra el hash real o el señuelo.
	phc := s.decoyHash
	if found {
		phc = acc.PasswordHash
	}
	match, err := s.verify(ctx, req.Password, phc)
	if errors.Is(err, errArgonUnavailable) {
		w.Header().Set("Retry-After", "1")
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}
	if err != nil {
		// Hash guardado ilegible: mismo 401 que una contraseña mala.
		slog.Error("login: hash de contraseña guardado ilegible", "account_id", acc.ID, "err", err)
		match = false
	}

	ip := clientIP(r)
	if !found || !match || acc.Banned {
		actor, reason := invalidActor, "invalid_username"
		switch {
		case !valid:
		case !found:
			actor, reason = username, "unknown_user"
		case !match:
			actor, reason = username, "wrong_password"
		default:
			actor, reason = username, "banned"
		}
		s.audit(ctx, actor, "login_fail", map[string]any{"reason": reason, "ip": ip})
		writeError(w, http.StatusUnauthorized, "invalid_credentials")
		return
	}
	// Si el cliente se fue durante la verificación, no abrir una sesión que
	// nunca recibirá.
	if ctx.Err() != nil {
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}

	now := s.now()
	refresh, hash, err := auth.NewRefreshToken()
	if err != nil {
		slog.Error("login: no se pudo generar el refresh", "err", err)
		writeError(w, http.StatusInternalServerError, "internal")
		return
	}
	access, err := auth.IssueAccessToken(s.jwtSecret, acc.ID, now)
	if err != nil {
		slog.Error("login: no se pudo firmar el access token", "err", err)
		writeError(w, http.StatusInternalServerError, "internal")
		return
	}
	sid, err := s.st.CreateSession(ctx, acc.ID, hash, now.Add(auth.RefreshTokenTTL), ip, userAgent(r))
	if err != nil {
		slog.Error("login: no se pudo crear la sesión", "account_id", acc.ID, "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}
	// La sesión ya existe: last_login y la auditoría no convierten el login en
	// un error si fallan (se registran sin secretos).
	tctx, cancel := detached(ctx)
	if err := s.st.TouchLastLogin(tctx, acc.ID, now); err != nil {
		slog.Warn("login: no se pudo actualizar last_login", "account_id", acc.ID, "err", err)
	}
	cancel()
	s.audit(ctx, username, "login_ok", map[string]any{"account_id": acc.ID, "session_id": sid, "ip": ip})
	writeTokens(w, access, refresh)
}

// handleRefresh: POST /v1/refresh {"refresh_token"}.
// 200 con tokens nuevos (rotación: el refresh usado queda revocado);
// 401 invalid_token si es desconocido, mal formado, caducado, de una cuenta
// baneada o ya revocado (esto último = REUSO: se revocan todas las sesiones de
// la cuenta); 400 bad_request (JSON o refresh_token vacío); 503 unavailable.
func (s *Server) handleRefresh(w http.ResponseWriter, r *http.Request) {
	tok, ok := decodeRefreshToken(w, r)
	if !ok {
		return
	}
	ctx := r.Context()
	now := s.now()
	ip := clientIP(r)

	sess, ok := s.lookupSession(ctx, w, tok)
	if !ok {
		return
	}
	// Caducado: muerto sin efectos secundarios (no cuenta como reuso).
	if !now.Before(sess.ExpiresAt) {
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return
	}
	if sess.Revoked {
		s.reuseDetected(ctx, sess, ip)
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return
	}
	if sess.AccountBanned {
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return
	}

	refresh, hash, err := auth.NewRefreshToken()
	if err != nil {
		slog.Error("refresh: no se pudo generar el refresh", "err", err)
		writeError(w, http.StatusInternalServerError, "internal")
		return
	}
	access, err := auth.IssueAccessToken(s.jwtSecret, sess.AccountID, now)
	if err != nil {
		slog.Error("refresh: no se pudo firmar el access token", "err", err)
		writeError(w, http.StatusInternalServerError, "internal")
		return
	}
	_, err = s.st.RotateSession(ctx, sess.ID, sess.AccountID, hash, now.Add(auth.RefreshTokenTTL), ip, userAgent(r))
	if errors.Is(err, store.ErrSessionRevoked) {
		// Otro uso del mismo refresh rotó primero: también es un reuso.
		s.reuseDetected(ctx, sess, ip)
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return
	}
	if err != nil {
		slog.Error("refresh: no se pudo rotar la sesión", "account_id", sess.AccountID, "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}
	writeTokens(w, access, refresh)
}

// handleLogout: POST /v1/logout con Bearer (RequireAuth) y {"refresh_token"}.
// Revoca esa sesión si pertenece a la cuenta autenticada → 204 sin cuerpo
// (idempotente: si ya estaba revocada o caducada, 204 igual). 400 bad_request
// (JSON o refresh_token vacío); 401 invalid_token si el refresh es desconocido,
// mal formado o de OTRA cuenta (no se toca); 503 unavailable.
func (s *Server) handleLogout(w http.ResponseWriter, r *http.Request) {
	accountID, ok := AccountIDFromContext(r.Context())
	if !ok { // RequireAuth lo garantiza; defensa por si se enruta mal.
		writeError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	tok, ok := decodeRefreshToken(w, r)
	if !ok {
		return
	}
	ctx := r.Context()
	sess, ok := s.lookupSession(ctx, w, tok)
	if !ok {
		return
	}
	if sess.AccountID != accountID {
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return
	}
	// La propiedad se comprueba arriba y OTRA vez en el SQL (predicado account_id):
	// ErrNotFound aquí = ya revocada (o carrera con otra revocación): 204 idempotente
	// sin auditoría.
	err := s.st.RevokeSession(ctx, sess.ID, accountID)
	switch {
	case err == nil:
		s.audit(ctx, sess.Username, "logout", map[string]any{"account_id": accountID, "session_id": sess.ID})
	case errors.Is(err, store.ErrNotFound):
	default:
		slog.Error("logout: no se pudo revocar la sesión", "account_id", accountID, "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusNoContent)
}

// decodeRefreshToken lee {"refresh_token"} (400 si el JSON es inválido o el
// campo falta o está vacío) y comprueba su forma (401 invalid_token sin tocar
// la base si no es un refresh emitido por nosotros).
func decodeRefreshToken(w http.ResponseWriter, r *http.Request) (string, bool) {
	var req *refreshRequest
	if !decodeJSON(w, r, &req) {
		return "", false
	}
	if req == nil || req.RefreshToken == "" {
		writeError(w, http.StatusBadRequest, "bad_request")
		return "", false
	}
	if !auth.ValidRefreshTokenFormat(req.RefreshToken) {
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return "", false
	}
	return req.RefreshToken, true
}

// lookupSession busca la sesión por el SHA-256 del refresh: 401 invalid_token
// si no existe, 503 si la base falla.
func (s *Server) lookupSession(ctx context.Context, w http.ResponseWriter, tok string) (store.Session, bool) {
	sess, err := s.st.SessionByHash(ctx, auth.HashRefreshToken(tok))
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusUnauthorized, "invalid_token")
		return store.Session{}, false
	}
	if err != nil {
		slog.Error("sesiones: no se pudo leer la sesión", "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return store.Session{}, false
	}
	return sess, true
}

// reuseDetected: alguien presentó un refresh ya revocado (rotado o cerrado).
// Puede ser un robo: se revocan TODAS las sesiones de la cuenta (con contexto
// propio, para que ocurra aunque el cliente corte) y se audita.
func (s *Server) reuseDetected(ctx context.Context, sess store.Session, ip string) {
	rctx, cancel := detached(ctx)
	n, err := s.st.RevokeAllSessions(rctx, sess.AccountID)
	cancel()
	if err != nil {
		slog.Error("refresh: reuso detectado pero no se pudieron revocar las sesiones", "account_id", sess.AccountID, "err", err)
	} else {
		slog.Warn("refresh: reuso de un refresh revocado; sesiones revocadas", "account_id", sess.AccountID, "session_id", sess.ID, "revoked", n)
	}
	s.audit(ctx, sess.Username, "refresh_reuse_detected",
		map[string]any{"account_id": sess.AccountID, "session_id": sess.ID, "revoked": n, "ip": ip})
}

// audit guarda un evento con contexto propio (3 s, sobrevive a que el cliente
// corte). Si falla, se registra sin secretos y la petición sigue.
func (s *Server) audit(ctx context.Context, actor, event string, payload map[string]any) {
	actx, cancel := detached(ctx)
	defer cancel()
	if err := s.st.Audit(actx, actor, event, payload); err != nil {
		slog.Warn("auditoría: no se pudo guardar el evento", "event", event, "err", err)
	}
}

// detached devuelve un contexto que no se cancela con la petición, con el
// plazo auditTimeout.
func detached(ctx context.Context) (context.Context, context.CancelFunc) {
	return context.WithTimeout(context.WithoutCancel(ctx), auditTimeout)
}

func writeTokens(w http.ResponseWriter, access, refresh string) {
	// writeJSON pone Cache-Control: no-store.
	writeJSON(w, http.StatusOK, tokenResponse{
		AccessToken:  access,
		RefreshToken: refresh,
		ExpiresIn:    int(auth.AccessTokenTTL.Seconds()),
	})
}

// clientIP es el host de r.RemoteAddr. NO se miran X-Forwarded-For ni
// X-Real-IP: no hay proxy de confianza delante y el cliente los falsifica.
func clientIP(r *http.Request) string {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		host = r.RemoteAddr
	}
	return sanitizeText(host, maxIPBytes)
}

// userAgent es la cabecera User-Agent saneada y truncada.
func userAgent(r *http.Request) string {
	return sanitizeText(r.Header.Get("User-Agent"), maxUserAgentBytes)
}

// sanitizeText conserva solo caracteres imprimibles (unicode.IsPrint: fuera
// controles, NUL, bytes UTF-8 inválidos y U+FFFD) y corta en max bytes sin
// partir un carácter.
func sanitizeText(s string, max int) string {
	var b strings.Builder
	for _, r := range s {
		if r == utf8.RuneError || !unicode.IsPrint(r) {
			continue
		}
		if b.Len()+utf8.RuneLen(r) > max {
			break
		}
		b.WriteRune(r)
	}
	return b.String()
}
