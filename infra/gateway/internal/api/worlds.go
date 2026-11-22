package api

import (
	"errors"
	"log/slog"
	"net/http"

	"github.com/cdda-coop/infra/gateway/internal/store"
	"github.com/cdda-coop/infra/gateway/internal/ticket"
)

// maxSlugLen: los slugs de mundo son ^[a-z0-9-]{1,64}$.
const maxSlugLen = 64

// validSlug comprueba ^[a-z0-9-]{1,64}$ byte a byte (sin regex ni Unicode).
func validSlug(s string) bool {
	if len(s) == 0 || len(s) > maxSlugLen {
		return false
	}
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !(c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '-') {
			return false
		}
	}
	return true
}

type worldResponse struct {
	Slug          string `json:"slug"`
	Name          string `json:"name"`
	PVP           bool   `json:"pvp"`
	MaxPlayers    int    `json:"max_players"`
	EngineAddress string `json:"engine_address"`
}

// handleWorlds: GET /v1/worlds (RequireAuth). 200 con un array JSON de los
// mundos 'active' ordenados por slug ([] si no hay ninguno, nunca null);
// 503 unavailable si la base falla. No re-comprueba el baneo (como el resto
// de rutas con RequireAuth; solo /v1/join lo hace).
func (s *Server) handleWorlds(w http.ResponseWriter, r *http.Request) {
	worlds, err := s.st.ListWorlds(r.Context())
	if err != nil {
		slog.Error("worlds: no se pudo listar", "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}
	out := make([]worldResponse, 0, len(worlds))
	for _, wd := range worlds {
		out = append(out, worldResponse{
			Slug: wd.Slug, Name: wd.Name, PVP: wd.PVP, MaxPlayers: wd.MaxPlayers, EngineAddress: wd.EngineAddress,
		})
	}
	writeJSON(w, http.StatusOK, out)
}

type joinRequest struct {
	WorldSlug string `json:"world_slug"`
}

type joinResponse struct {
	Ticket        string `json:"ticket"`
	ExpiresAt     int64  `json:"expires_at"` // segundos Unix (= exp del ticket)
	EngineAddress string `json:"engine_address"`
}

// handleJoin: POST /v1/join (RequireAuth + application/json) {"world_slug"}.
//
//   - 200 {"ticket","expires_at","engine_address"}: ticket firmado (ver paquete
//     ticket) con acc = la cuenta del Bearer, wld = id del mundo, chr = id de
//     su personaje vivo en ese mundo o null (el motor crea el personaje en la
//     primera entrada, fase I3), exp = ahora + 60 s; expires_at = exp.
//   - 401 unauthorized (idéntico a un token inválido, con WWW-Authenticate) si
//     la cuenta ya no existe o está baneada (Ruling 10: el access token sigue
//     siendo válido hasta 15 min, por eso se re-comprueba aquí).
//   - 404 unknown_world, idéntico, si el slug no cumple ^[a-z0-9-]{1,64}$ (sin
//     tocar la base), no existe o el mundo no está 'active'.
//   - 400 bad_request (JSON), 413, 415, 503 unavailable (base de datos).
//
// No comprueba max_players: el gateway no sabe cuántos jugadores hay dentro
// (lo decide el motor). Audita join_ticket sin el ticket.
func (s *Server) handleJoin(w http.ResponseWriter, r *http.Request) {
	accountID, ok := AccountIDFromContext(r.Context())
	if !ok { // RequireAuth lo garantiza; defensa por si se enruta mal.
		writeUnauthorized(w)
		return
	}
	var req *joinRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	if req == nil {
		writeError(w, http.StatusBadRequest, "bad_request")
		return
	}
	if !validSlug(req.WorldSlug) {
		writeError(w, http.StatusNotFound, "unknown_world")
		return
	}
	ctx := r.Context()

	acc, err := s.st.AccountByID(ctx, accountID)
	switch {
	case errors.Is(err, store.ErrNotFound):
		writeUnauthorized(w)
		return
	case err != nil:
		slog.Error("join: no se pudo leer la cuenta", "account_id", accountID, "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	case acc.Banned:
		writeUnauthorized(w)
		return
	}

	world, err := s.st.WorldBySlug(ctx, req.WorldSlug)
	if errors.Is(err, store.ErrNotFound) || (err == nil && world.Status != "active") {
		writeError(w, http.StatusNotFound, "unknown_world")
		return
	}
	if err != nil {
		slog.Error("join: no se pudo leer el mundo", "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}

	var chr *string
	cid, err := s.st.AliveCharacter(ctx, accountID, world.ID)
	switch {
	case err == nil:
		chr = &cid
	case errors.Is(err, store.ErrNotFound):
	default:
		slog.Error("join: no se pudo leer el personaje", "account_id", accountID, "err", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable")
		return
	}

	p := ticket.NewPayload(accountID, world.ID, chr, s.now())
	tok := ticket.Sign(s.ticketSecret, p)
	// Auditoría SIN el ticket (cualquiera con el ticket puede entrar hasta exp).
	s.audit(ctx, accountID, "join_ticket", map[string]any{
		"world_slug": world.Slug, "world_id": world.ID, "expires_at": p.Exp, "has_character": chr != nil,
	})
	writeJSON(w, http.StatusOK, joinResponse{Ticket: tok, ExpiresAt: p.Exp, EngineAddress: world.EngineAddress})
}
