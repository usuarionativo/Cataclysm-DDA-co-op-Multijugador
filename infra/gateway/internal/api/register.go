package api

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"net/http"
	"runtime"
	"time"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/store"
)

// maxArgonOps es el tope absoluto de operaciones argon2id simultáneas.
const maxArgonOps = 4

// argonWaitTimeout: lo máximo que una petición espera turno de argon2 antes de
// recibir 503 unavailable (con Retry-After: 1).
const argonWaitTimeout = 3 * time.Second

// auditTimeout limita la escritura del evento de auditoría.
const auditTimeout = 3 * time.Second

// maxConcurrentArgon = min(runtime.NumCPU(), 4), al menos 1. Cada operación
// argon2id reserva 64 MiB y usa 4 hilos: con el tope, una avalancha de
// registros (o, desde la Task 6, de logins) no puede reservar más de
// 4 × 64 MiB = 256 MiB; las peticiones de más esperan su turno.
func maxConcurrentArgon() int {
	n := runtime.NumCPU()
	if n > maxArgonOps {
		n = maxArgonOps
	}
	if n < 1 {
		n = 1
	}
	return n
}

// errArgonUnavailable: no hubo turno de argon2 a tiempo (cola llena durante
// argonWait) o el cliente ya se fue. El handler responde 503 unavailable.
var errArgonUnavailable = errors.New("api: sin turno de argon2")

// acquireArgon espera un hueco en argonSem como mucho s.argonWait. Ojo: en
// net/http r.Context() solo se cancela si el cliente se desconecta (ni
// WriteTimeout ni ReadTimeout lo cancelan una vez leído el cuerpo), por eso
// la espera lleva su propio plazo. Tras adquirir se vuelve a mirar el
// contexto: si ya estaba cancelado y había hueco, select elige rama al azar.
func (s *Server) acquireArgon(ctx context.Context) (release func(), err error) {
	wctx, cancel := context.WithTimeout(ctx, s.argonWait)
	defer cancel()
	select {
	case s.argonSem <- struct{}{}:
	case <-wctx.Done():
		return nil, errArgonUnavailable
	}
	release = func() { <-s.argonSem }
	if wctx.Err() != nil {
		release()
		return nil, errArgonUnavailable
	}
	return release, nil
}

// hash calcula el hash de pw con s.hashPassword respetando el semáforo.
func (s *Server) hash(ctx context.Context, pw string) (string, error) {
	release, err := s.acquireArgon(ctx)
	if err != nil {
		return "", err
	}
	defer release()
	return s.hashPassword(pw)
}

// verify comprueba pw contra phc con s.verifyPassword respetando el semáforo.
// La usará el login (Task 6).
func (s *Server) verify(ctx context.Context, pw, phc string) (bool, error) {
	release, err := s.acquireArgon(ctx)
	if err != nil {
		return false, err
	}
	defer release()
	return s.verifyPassword(pw, phc)
}

// decodeJSON lee del cuerpo exactamente UN valor JSON en dst, sin campos
// desconocidos y sin nada detrás salvo espacios. Si falla responde
// 413 payload_too_large (cuerpo de más de 4 KiB, también sin Content-Length)
// o 400 bad_request, y devuelve false.
func decodeJSON(w http.ResponseWriter, r *http.Request, dst any) bool {
	dec := json.NewDecoder(r.Body)
	dec.DisallowUnknownFields()
	err := dec.Decode(dst)
	if err == nil {
		// Debe seguir EOF: rechaza basura o un segundo valor. Leer hasta aquí
		// también detecta un relleno que pase del límite de 4 KiB.
		if _, terr := dec.Token(); terr != io.EOF {
			err = terr
			if err == nil {
				err = errors.New("datos detrás del objeto JSON")
			}
		}
	}
	if err != nil {
		// Un error de sintaxis puede aparecer antes de llegar al límite: se lee
		// el resto (MaxBytesReader lo acota a 4 KiB) para que todo cuerpo de más
		// de 4 KiB reciba 413, con o sin Content-Length.
		if !isBodyTooLarge(err) {
			if _, derr := io.Copy(io.Discard, r.Body); isBodyTooLarge(derr) {
				err = derr
			}
		}
		if isBodyTooLarge(err) {
			writeError(w, http.StatusRequestEntityTooLarge, "payload_too_large")
		} else {
			writeError(w, http.StatusBadRequest, "bad_request")
		}
		return false
	}
	return true
}

type registerRequest struct {
	Username string `json:"username"`
	Password string `json:"password"`
}

// handleRegister: POST /v1/register {"username","password"}.
// 201 {"account_id"}; 400 invalid_username | invalid_password | bad_request;
// 409 username_taken; 413 payload_too_large; 503 unavailable (base de datos);
// 500 internal (fallo del hash). Nunca registra la contraseña ni el cuerpo.
func (s *Server) handleRegister(w http.ResponseWriter, r *http.Request) {
	var req *registerRequest // puntero: el literal null se rechaza como bad_request
	if !decodeJSON(w, r, &req) {
		return
	}
	if req == nil {
		writeError(w, http.StatusBadRequest, "bad_request")
		return
	}
	username, ok := auth.NormalizeUsername(req.Username)
	if !ok {
		writeError(w, http.StatusBadRequest, "invalid_username")
		return
	}
	if !auth.ValidPassword(req.Password) {
		writeError(w, http.StatusBadRequest, "invalid_password")
		return
	}

	ctx := r.Context()
	phc, err := s.hash(ctx, req.Password)
	if err != nil {
		if errors.Is(err, errArgonUnavailable) {
			// Cola de argon2 llena durante argonWait, o el cliente se fue.
			w.Header().Set("Retry-After", "1")
			writeError(w, http.StatusServiceUnavailable, "unavailable")
			return
		}
		slog.Error("registro: no se pudo calcular el hash", "err", err)
		writeError(w, http.StatusInternalServerError, "internal")
		return
	}
	// Si el cliente se fue durante el hash, no crear una cuenta que no sabrá
	// que existe (su reintento daría 409).
	if ctx.Err() != nil {
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}

	id, err := s.st.CreateAccount(ctx, username, phc)
	if errors.Is(err, store.ErrUsernameTaken) {
		writeError(w, http.StatusConflict, "username_taken")
		return
	}
	if err != nil {
		slog.Error("registro: no se pudo crear la cuenta", "username", username, "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}

	// La cuenta ya existe: un fallo de auditoría se registra (sin secretos)
	// pero no convierte el registro en un error. Contexto propio: si el cliente
	// corta ahora, el evento se guarda igualmente.
	actx, cancel := context.WithTimeout(context.WithoutCancel(ctx), auditTimeout)
	defer cancel()
	if err := s.st.Audit(actx, username, "register", map[string]any{"account_id": id}); err != nil {
		slog.Warn("auditoría: no se pudo guardar el evento", "event", "register", "account_id", id, "err", err)
	}
	writeJSON(w, http.StatusCreated, map[string]string{"account_id": id})
}
