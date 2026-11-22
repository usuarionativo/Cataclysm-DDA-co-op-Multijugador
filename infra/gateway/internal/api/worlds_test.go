package api

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/store"
	"github.com/cdda-coop/infra/gateway/internal/ticket"
)

// --- doble: mundos, personajes y cuenta por id --------------------------------

type fakeChar struct {
	id, account, world string
	alive              bool
}

func (f *fakeStore) ListWorlds(ctx context.Context) ([]store.World, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.worldLookups++
	if f.worldErr != nil {
		return nil, f.worldErr
	}
	var out []store.World // nil si no hay ninguno: el handler debe responder []
	for _, w := range f.worlds {
		if w.Status == "active" {
			out = append(out, w)
		}
	}
	return out, nil
}

func (f *fakeStore) WorldBySlug(ctx context.Context, slug string) (store.World, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.worldLookups++
	if f.worldErr != nil {
		return store.World{}, f.worldErr
	}
	for _, w := range f.worlds {
		if w.Slug == slug {
			return w, nil
		}
	}
	return store.World{}, store.ErrNotFound
}

func (f *fakeStore) AliveCharacter(ctx context.Context, accountID, worldID string) (string, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.charLookups++
	if f.charErr != nil {
		return "", f.charErr
	}
	for _, c := range f.chars {
		if c.account == accountID && c.world == worldID && c.alive {
			return c.id, nil
		}
	}
	return "", store.ErrNotFound
}

func (f *fakeStore) AccountByID(ctx context.Context, id string) (store.Account, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.accIDLookups++
	if f.accountIDErr != nil {
		return store.Account{}, f.accountIDErr
	}
	for _, a := range f.accounts {
		if a.ID == id {
			return a, nil
		}
	}
	return store.Account{}, store.ErrNotFound
}

func (f *fakeStore) lookups3() (int, int, int) {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.worldLookups, f.charLookups, f.accIDLookups
}

const (
	bodyUnknownWorld = `{"error":"unknown_world"}`
	fakeWorldID      = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"
)

func fakeWorld() store.World {
	return store.World{ID: fakeWorldID, Slug: "valle-muerto", Name: "Valle Muerto", EngineAddress: "127.0.0.1:7777", PVP: false, MaxPlayers: 8, Status: "active"}
}

// newFakeJoinServer: doble con una cuenta no baneada y el mundo valle-muerto.
func newFakeJoinServer(t *testing.T) (*Server, *fakeStore, string) {
	t.Helper()
	f := &fakeStore{worlds: []store.World{fakeWorld()}}
	id := f.addAccount("join_user", fakePHCFor("x"), false)
	return newTestServer(f), f, id
}

// --- utilidades HTTP ------------------------------------------------------------

func accessFor(t *testing.T, s *Server, accountID string) string {
	t.Helper()
	tok, err := auth.IssueAccessToken(s.jwtSecret, accountID, s.now())
	if err != nil {
		t.Fatal(err)
	}
	return tok
}

func getWorlds(h http.Handler, bearer string) *httptest.ResponseRecorder {
	req := httptest.NewRequest(http.MethodGet, "/v1/worlds", nil)
	if bearer != "" {
		req.Header.Set("Authorization", "Bearer "+bearer)
	}
	return serve(h, req)
}

func postJoin(h http.Handler, bearer, body string) *httptest.ResponseRecorder {
	return serve(h, newReq("/v1/join", body, "application/json", bearer))
}

func joinBody(t *testing.T, slug string) string {
	t.Helper()
	b, err := json.Marshal(map[string]string{"world_slug": slug})
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

type joinResp struct {
	Ticket        string `json:"ticket"`
	ExpiresAt     int64  `json:"expires_at"`
	EngineAddress string `json:"engine_address"`
}

// mustJoin comprueba un 200 con exactamente {"ticket","expires_at","engine_address"}
// y Cache-Control: no-store.
func mustJoin(t *testing.T, rec *httptest.ResponseRecorder) joinResp {
	t.Helper()
	if rec.Code != http.StatusOK {
		t.Fatalf("código = %d, se esperaba 200 (cuerpo %q)", rec.Code, rec.Body.String())
	}
	if cc := rec.Header().Get("Cache-Control"); cc != "no-store" {
		t.Fatalf("Cache-Control = %q", cc)
	}
	if ct := rec.Header().Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
	var m map[string]json.RawMessage
	if err := json.Unmarshal(rec.Body.Bytes(), &m); err != nil || len(m) != 3 {
		t.Fatalf("cuerpo = %q, se esperaban exactamente 3 campos", rec.Body.String())
	}
	var jr joinResp
	dec := json.NewDecoder(strings.NewReader(rec.Body.String()))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&jr); err != nil || jr.Ticket == "" || jr.ExpiresAt == 0 || jr.EngineAddress == "" {
		t.Fatalf("cuerpo = %q (%v)", rec.Body.String(), err)
	}
	return jr
}

func ticketSecret() []byte { return []byte(testConfig().TicketSecret) }

// --- /v1/worlds -------------------------------------------------------------------

func TestWorldsRequiresAuth(t *testing.T) {
	s, f, _ := newFakeJoinServer(t)
	for label, rec := range map[string]*httptest.ResponseRecorder{
		"worlds sin token":  getWorlds(s, ""),
		"worlds basura":     getWorlds(s, "basura"),
		"join sin token":    postJoin(s, "", joinBody(t, "valle-muerto")),
		"join token basura": postJoin(s, "x.y.z", joinBody(t, "valle-muerto")),
	} {
		assertJSON(t, rec, http.StatusUnauthorized, bodyUnauthorized)
		if wa := rec.Header().Get("WWW-Authenticate"); wa != "Bearer" {
			t.Fatalf("%s: WWW-Authenticate = %q", label, wa)
		}
	}
	if w, c, a := f.lookups3(); w+c+a != 0 {
		t.Fatalf("sin autenticar se consultó el almacén (%d, %d, %d)", w, c, a)
	}
	// POST /v1/worlds y GET /v1/join no existen.
	assertJSON(t, serve(s, newReq("/v1/worlds", `{}`, "application/json", accessFor(t, s, fakeAccountID))), http.StatusNotFound, `{"error":"not_found"}`)
	assertJSON(t, do(t, s, http.MethodGet, "/v1/join", nil), http.StatusNotFound, `{"error":"not_found"}`)
}

func TestWorldsEmptyIsArrayNotNull(t *testing.T) {
	f := &fakeStore{worlds: []store.World{{ID: fakeWorldID, Slug: "apagado", Name: "x", EngineAddress: "h:1", Status: "inactive"}}}
	s := newTestServer(f)
	id := f.addAccount("w_user", "x", false)
	assertJSON(t, getWorlds(s, accessFor(t, s, id)), http.StatusOK, `[]`)
}

func TestWorldsShapeAndStoreError(t *testing.T) {
	s, f, id := newFakeJoinServer(t)
	assertJSON(t, getWorlds(s, accessFor(t, s, id)), http.StatusOK,
		`[{"slug":"valle-muerto","name":"Valle Muerto","pvp":false,"max_players":8,"engine_address":"127.0.0.1:7777"}]`)
	f.worldErr = errors.New("db caída (detalle interno)")
	assertJSON(t, getWorlds(s, accessFor(t, s, id)), http.StatusServiceUnavailable, bodyUnavailable)
}

// --- /v1/join con el doble --------------------------------------------------------

func TestJoinInvalidSlug(t *testing.T) {
	s, f, id := newFakeJoinServer(t)
	access := accessFor(t, s, id)
	ref := postJoin(s, access, joinBody(t, "no-existe"))
	assertJSON(t, ref, http.StatusNotFound, bodyUnknownWorld)
	w0, c0, a0 := f.lookups3()
	for _, slug := range []string{
		"", "Valle-Muerto", "VALLE-MUERTO", "valle muerto", "valle_muerto", "valle-muerto ",
		" valle-muerto", "valle-muerto\n", "../etc/passwd", "valle-muerto'; drop table worlds; --",
		"vallé-muerto", "valleKmuerto", "valle-muerto\x00", strings.Repeat("a", 65), "%2e%2e",
	} {
		rec := postJoin(s, access, joinBody(t, slug))
		sameResponse(t, "slug "+slug, rec, ref)
	}
	if w, c, a := f.lookups3(); w != w0 || c != c0 || a != a0 {
		t.Fatalf("un slug inválido consultó el almacén: mundos %d→%d, personajes %d→%d, cuentas %d→%d", w0, w, c0, c, a0, a)
	}
	// 64 caracteres sí es sintácticamente válido (y desconocido).
	sameResponse(t, "64 caracteres", postJoin(s, access, joinBody(t, strings.Repeat("a", 64))), ref)
	if w, _, _ := f.lookups3(); w != w0+1 {
		t.Fatalf("el slug de 64 caracteres no se buscó")
	}
}

func TestJoinBadRequests(t *testing.T) {
	s, f, id := newFakeJoinServer(t)
	access := accessFor(t, s, id)
	for _, body := range []string{``, `null`, `[]`, `{"world_slug":1}`, `{"world_slug":"valle-muerto","x":1}`, `{"world_slug":"valle-muerto"} {}`, `no json`} {
		assertJSON(t, postJoin(s, access, body), http.StatusBadRequest, bodyBadRequest)
	}
	if w, c, _ := f.lookups3(); w+c != 0 {
		t.Fatalf("un cuerpo inválido consultó mundos/personajes")
	}
}

func TestJoinRequiresJSONContentType(t *testing.T) {
	s, f, id := newFakeJoinServer(t)
	access := accessFor(t, s, id)
	for _, ct := range []string{"", "text/plain", "application/x-www-form-urlencoded", "application/jsonx"} {
		rec := serve(s, newReq("/v1/join", joinBody(t, "valle-muerto"), ct, access))
		assertJSON(t, rec, http.StatusUnsupportedMediaType, bodyUnsupported)
	}
	if w, c, a := f.lookups3(); w+c+a != 0 {
		t.Fatalf("un Content-Type inválido consultó el almacén")
	}
	mustJoin(t, serve(s, newReq("/v1/join", joinBody(t, "valle-muerto"), "application/json; charset=utf-8", access)))
}

func TestJoinTicketLifetime60s(t *testing.T) {
	s, _, id := newFakeJoinServer(t)
	t0 := time.Date(2026, 11, 22, 13, 14, 15, 987_000_000, time.UTC)
	s.now = func() time.Time { return t0 }
	jr := mustJoin(t, postJoin(s, accessFor(t, s, id), joinBody(t, "valle-muerto")))
	if jr.ExpiresAt != t0.Unix()+60 {
		t.Fatalf("expires_at = %d, se esperaba %d", jr.ExpiresAt, t0.Unix()+60)
	}
	p, err := ticket.Verify(ticketSecret(), jr.Ticket, t0, fakeWorldID)
	if err != nil || p.Exp != t0.Unix()+60 {
		t.Fatalf("exp del ticket = %d (%v), se esperaba %d", p.Exp, err, t0.Unix()+60)
	}
	if _, err := ticket.Verify(ticketSecret(), jr.Ticket, time.Unix(t0.Unix()+59, 0), fakeWorldID); err != nil {
		t.Fatalf("a los 59 s: %v", err)
	}
	if _, err := ticket.Verify(ticketSecret(), jr.Ticket, time.Unix(t0.Unix()+60, 0), fakeWorldID); !errors.Is(err, ticket.ErrExpired) {
		t.Fatalf("a los 60 s: %v, se esperaba ErrExpired", err)
	}
	// No es de un solo uso: se puede pedir otro y el primero sigue valiendo.
	mustJoin(t, postJoin(s, accessFor(t, s, id), joinBody(t, "valle-muerto")))
	if _, err := ticket.Verify(ticketSecret(), jr.Ticket, t0, fakeWorldID); err != nil {
		t.Fatalf("el primer ticket dejó de valer: %v", err)
	}
}

func TestJoinDoesNotLogTicket(t *testing.T) {
	logs := captureLogs(t)
	s, f, id := newFakeJoinServer(t)
	f.auditErr = errors.New("auditoría caída") // fuerza un Warn en el registro
	jr := mustJoin(t, postJoin(s, accessFor(t, s, id), joinBody(t, "valle-muerto")))
	p64, sig, _ := strings.Cut(jr.Ticket, ".")
	out := logs.String()
	if out == "" {
		t.Fatal("no se capturó ningún registro (la prueba no probaría nada)")
	}
	for _, secret := range []string{jr.Ticket, p64, sig, testConfig().TicketSecret} {
		if strings.Contains(out, secret) {
			t.Fatalf("el registro contiene el ticket o el secreto:\n%s", out)
		}
	}
	f.mu.Lock()
	audits := append([]fakeAudit(nil), f.audits...)
	f.mu.Unlock()
	if len(audits) != 1 || audits[0].event != "join_ticket" || audits[0].actor != id {
		t.Fatalf("auditoría = %+v, se esperaba una join_ticket con actor = account id", audits)
	}
	b, _ := json.Marshal(audits[0].payload)
	if strings.Contains(string(b), p64) || strings.Contains(string(b), sig) {
		t.Fatalf("la auditoría contiene el ticket: %s", b)
	}
	if audits[0].payload["world_slug"] != "valle-muerto" || audits[0].payload["expires_at"] != jr.ExpiresAt {
		t.Fatalf("payload de auditoría = %s", b)
	}
}

func TestJoinStoreErrors(t *testing.T) {
	for name, set := range map[string]func(f *fakeStore){
		"cuenta":    func(f *fakeStore) { f.accountIDErr = errors.New("x") },
		"mundo":     func(f *fakeStore) { f.worldErr = errors.New("x") },
		"personaje": func(f *fakeStore) { f.charErr = errors.New("x") },
	} {
		s, f, id := newFakeJoinServer(t)
		set(f)
		rec := postJoin(s, accessFor(t, s, id), joinBody(t, "valle-muerto"))
		if rec.Code != http.StatusServiceUnavailable || rec.Body.String() != bodyUnavailable {
			t.Fatalf("%s: %d %q", name, rec.Code, rec.Body.String())
		}
	}
}

// Ruling 10 con el doble: la cuenta baneada o inexistente recibe exactamente
// la misma respuesta que un token inválido, sin mirar mundos.
func TestJoinBannedOrMissingAccountFake(t *testing.T) {
	s, f, _ := newFakeJoinServer(t)
	banned := f.addAccount("banned_user", "x", true)
	ref := postJoin(s, "basura", joinBody(t, "valle-muerto"))
	sameResponse(t, "baneada", postJoin(s, accessFor(t, s, banned), joinBody(t, "valle-muerto")), ref)
	sameResponse(t, "inexistente", postJoin(s, accessFor(t, s, "00000000-0000-4000-8000-00000000dead"), joinBody(t, "valle-muerto")), ref)
	if w, c, _ := f.lookups3(); w+c != 0 {
		t.Fatalf("una cuenta baneada/inexistente llegó a consultar mundos o personajes")
	}
}

// --- contra el PostgreSQL real ------------------------------------------------------

// cleanupJoin borra al acabar, en este orden: auditorías de las cuentas con
// token en el usuario (actor = account id) o con token en el actor, personajes
// de esas cuentas o de mundos con token en el slug, las cuentas, y los mundos
// con token en el slug (world_clock cae por cascade). Registrar ANTES de crear.
func cleanupJoin(t *testing.T, db *pgxpool.Pool, token string) {
	t.Helper()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		for _, q := range []string{
			`delete from audit_log where strpos(lower(actor), lower($1)) > 0
			   or actor in (select id::text from accounts where strpos(lower(username), lower($1)) > 0)`,
			`delete from characters where account_id in (select id from accounts where strpos(lower(username), lower($1)) > 0)
			   or world_id in (select id from worlds where strpos(slug, lower($1)) > 0)`,
			`delete from accounts where strpos(lower(username), lower($1)) > 0`,
			`delete from worlds where strpos(slug, lower($1)) > 0`,
		} {
			if _, err := db.Exec(ctx, q, token); err != nil {
				t.Errorf("limpieza: %v", err)
			}
		}
	})
}

// createWorld inserta un mundo de usar y tirar (slug con el token) y devuelve su id.
func createWorld(t *testing.T, db *pgxpool.Pool, slug, addr, status string) string {
	t.Helper()
	var id string
	if err := db.QueryRow(context.Background(),
		`insert into worlds (slug, name, engine_address, status, pvp, max_players) values ($1, $1, $2, $3, true, 3) returning id::text`,
		slug, addr, status).Scan(&id); err != nil {
		t.Fatalf("crear mundo %s: %v", slug, err)
	}
	return id
}

func createChar(t *testing.T, db *pgxpool.Pool, accountID, worldID, status string) string {
	t.Helper()
	var id string
	if err := db.QueryRow(context.Background(),
		`insert into characters (account_id, world_id, name, status) values ($1, $2, 'pj', $3) returning id::text`,
		accountID, worldID, status).Scan(&id); err != nil {
		t.Fatalf("crear personaje: %v", err)
	}
	return id
}

// fastAccount crea una cuenta real sin argon2 (el hash no se usa en estas pruebas).
func fastAccount(t *testing.T, st *store.Store, name string) string {
	t.Helper()
	id, err := st.CreateAccount(context.Background(), name, "$argon2id$v=19$m=65536,t=1,p=4$c2FsdHNhbHRzYWx0c2FsdA$aGFzaGhhc2hoYXNoaGFzaGhhc2hoYXNoaGFzaGhhc2g")
	if err != nil {
		t.Fatalf("CreateAccount(%q): %v", name, err)
	}
	return id
}

func TestWorldsListsOnlyActive(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	acc := fastAccount(t, st, "wl_"+token)
	on := "tw-" + token + "-on"
	off := "tw-" + token + "-off"
	createWorld(t, db, on, "10.0.0.1:7001", "active")
	createWorld(t, db, off, "10.0.0.2:7002", "inactive")

	list := func() []map[string]any {
		rec := getWorlds(s, accessFor(t, s, acc))
		if rec.Code != http.StatusOK || rec.Header().Get("Cache-Control") != "no-store" {
			t.Fatalf("GET /v1/worlds: %d %q", rec.Code, rec.Body.String())
		}
		var out []map[string]any
		if err := json.Unmarshal(rec.Body.Bytes(), &out); err != nil {
			t.Fatal(err)
		}
		return out
	}
	slugs := func(ws []map[string]any) []string {
		var out []string
		for _, w := range ws {
			out = append(out, w["slug"].(string))
		}
		return out
	}
	ws := list()
	got := slugs(ws)
	has := func(xs []string, x string) bool {
		for _, y := range xs {
			if y == x {
				return true
			}
		}
		return false
	}
	if !has(got, "valle-muerto") || !has(got, on) || has(got, off) {
		t.Fatalf("slugs = %v: se esperaba valle-muerto y %s, sin %s", got, on, off)
	}
	for i := 1; i < len(got); i++ {
		if got[i-1] >= got[i] {
			t.Fatalf("no ordenado por slug: %v", got)
		}
	}
	for _, w := range ws {
		if len(w) != 5 {
			t.Fatalf("campos = %v, se esperaban slug,name,pvp,max_players,engine_address", w)
		}
		if w["slug"] == on && (w["engine_address"] != "10.0.0.1:7001" || w["pvp"] != true || w["max_players"] != float64(3) || w["name"] != on) {
			t.Fatalf("mundo de prueba = %v", w)
		}
	}
	// Marcar inactivo el mundo de prueba lo oculta (valle-muerto no se toca).
	if _, err := db.Exec(context.Background(), `update worlds set status = 'inactive' where slug = $1`, on); err != nil {
		t.Fatal(err)
	}
	if has(slugs(list()), on) {
		t.Fatalf("un mundo inactivo sigue en la lista")
	}
}

func TestJoinUnknownWorld(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	acc := fastAccount(t, st, "ju_"+token)
	start := maxAuditID(t, db)
	assertJSON(t, postJoin(s, accessFor(t, s, acc), joinBody(t, "no-existe-"+token)), http.StatusNotFound, bodyUnknownWorld)
	var n int
	if err := db.QueryRow(context.Background(), `select count(*) from audit_log where id > $1 and actor = $2`, start, acc).Scan(&n); err != nil || n != 0 {
		t.Fatalf("auditorías tras un 404: %d (%v)", n, err)
	}
}

func TestJoinInactiveWorldSameAsUnknown(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	acc := fastAccount(t, st, "ji_"+token)
	off := "tw-" + token + "-off"
	createWorld(t, db, off, "10.0.0.3:7003", "inactive")
	access := accessFor(t, s, acc)
	unknown := postJoin(s, access, joinBody(t, "tw-"+token+"-nada"))
	inactive := postJoin(s, access, joinBody(t, off))
	assertJSON(t, unknown, http.StatusNotFound, bodyUnknownWorld)
	sameResponse(t, "mundo inactivo", inactive, unknown)
}

func TestJoinTicketBindsAccountAndWorld(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	accA := fastAccount(t, st, "ja_"+token)
	accB := fastAccount(t, st, "jb_"+token)
	slug := "tw-" + token
	wid := createWorld(t, db, slug, "10.0.0.4:7004", "active")
	other := createWorld(t, db, slug+"-otro", "10.0.0.5:7005", "active")

	for _, acc := range []string{accA, accB} {
		jr := mustJoin(t, postJoin(s, accessFor(t, s, acc), joinBody(t, slug)))
		if jr.EngineAddress != "10.0.0.4:7004" || jr.ExpiresAt != fixedNow().Unix()+60 {
			t.Fatalf("respuesta = %+v", jr)
		}
		p, err := ticket.Verify(ticketSecret(), jr.Ticket, fixedNow(), wid)
		if err != nil {
			t.Fatalf("Verify: %v", err)
		}
		if p.Acc != acc || p.Wld != wid || p.Chr != nil || p.Exp != jr.ExpiresAt {
			t.Fatalf("payload = %+v, se esperaba acc=%s wld=%s chr=nil", p, acc, wid)
		}
		if _, err := ticket.Verify(ticketSecret(), jr.Ticket, fixedNow(), other); !errors.Is(err, ticket.ErrWrongWorld) {
			t.Fatalf("el ticket vale para otro mundo: %v", err)
		}
		// Auditoría: una join_ticket con actor = account id y sin el ticket.
		var n int
		var payload string
		if err := db.QueryRow(context.Background(),
			`select count(*), coalesce(max(payload::text), '') from audit_log where actor = $1 and event_type = 'join_ticket'`, acc).
			Scan(&n, &payload); err != nil {
			t.Fatal(err)
		}
		p64, sig, _ := strings.Cut(jr.Ticket, ".")
		if n != 1 || !strings.Contains(payload, slug) || strings.Contains(payload, p64) || strings.Contains(payload, sig) {
			t.Fatalf("auditoría: %d filas, payload %s", n, payload)
		}
	}
}

func TestJoinWithAliveCharacterCarriesChr(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	acc := fastAccount(t, st, "jc_"+token)
	stranger := fastAccount(t, st, "jx_"+token)
	slug := "tw-" + token
	wid := createWorld(t, db, slug, "10.0.0.6:7006", "active")
	otherWorld := createWorld(t, db, slug+"-otro", "10.0.0.7:7007", "active")

	chrOf := func() *string {
		t.Helper()
		jr := mustJoin(t, postJoin(s, accessFor(t, s, acc), joinBody(t, slug)))
		p, err := ticket.Verify(ticketSecret(), jr.Ticket, fixedNow(), wid)
		if err != nil {
			t.Fatal(err)
		}
		return p.Chr
	}
	// Sin personajes: null. Un muerto, uno vivo en OTRO mundo y uno vivo de
	// OTRA cuenta en este mundo: sigue null.
	createChar(t, db, acc, wid, "dead")
	createChar(t, db, acc, otherWorld, "alive")
	createChar(t, db, stranger, wid, "alive")
	if c := chrOf(); c != nil {
		t.Fatalf("chr = %s, se esperaba null (solo hay un muerto propio y vivos ajenos)", *c)
	}
	alive := createChar(t, db, acc, wid, "alive")
	if c := chrOf(); c == nil || *c != alive {
		t.Fatalf("chr = %v, se esperaba %s", c, alive)
	}
}

func TestJoinBannedAccountDenied(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	acc := fastAccount(t, st, "jban_"+token)
	access := accessFor(t, s, acc)
	mustJoin(t, postJoin(s, access, joinBody(t, "valle-muerto"))) // control: antes del baneo entra
	if _, err := db.Exec(context.Background(), `update accounts set banned = true where id = $1`, acc); err != nil {
		t.Fatal(err)
	}
	start := maxAuditID(t, db)
	ref := postJoin(s, "basura", joinBody(t, "valle-muerto"))
	rec := postJoin(s, access, joinBody(t, "valle-muerto"))
	assertJSON(t, rec, http.StatusUnauthorized, bodyUnauthorized)
	sameResponse(t, "baneada", rec, ref)
	var n int
	if err := db.QueryRow(context.Background(), `select count(*) from audit_log where id > $1 and actor = $2`, start, acc).Scan(&n); err != nil || n != 0 {
		t.Fatalf("una cuenta baneada generó auditoría join_ticket: %d (%v)", n, err)
	}
	// RequireAuth sola NO mira el baneo (limitación documentada): /v1/worlds sigue respondiendo.
	if rec := getWorlds(s, access); rec.Code != http.StatusOK {
		t.Fatalf("GET /v1/worlds con cuenta baneada: %d", rec.Code)
	}
}

func TestJoinDeletedAccountDenied(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupJoin(t, db, token)
	acc := fastAccount(t, st, "jdel_"+token)
	access := accessFor(t, s, acc)
	if _, err := db.Exec(context.Background(), `delete from accounts where id = $1`, acc); err != nil {
		t.Fatal(err)
	}
	ref := postJoin(s, "basura", joinBody(t, "valle-muerto"))
	rec := postJoin(s, access, joinBody(t, "valle-muerto"))
	assertJSON(t, rec, http.StatusUnauthorized, bodyUnauthorized)
	if !reflect.DeepEqual(rec.Header(), ref.Header()) {
		t.Fatalf("cabeceras distintas de un token inválido: %v / %v", rec.Header(), ref.Header())
	}
	// Un sub UUID que nunca existió, igual.
	sameResponse(t, "uuid inexistente", postJoin(s, accessFor(t, s, "00000000-0000-4000-8000-0000000dead0"), joinBody(t, "valle-muerto")), ref)
}
