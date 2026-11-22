package api

import (
	"context"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"reflect"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
	"unicode/utf8"

	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/store"
)

// --- utilidades -------------------------------------------------------------

const (
	bodyInvalidCreds = `{"error":"invalid_credentials"}`
	bodyInvalidToken = `{"error":"invalid_token"}`
	bodyUnauthorized = `{"error":"unauthorized"}`
	bodyUnsupported  = `{"error":"unsupported_media_type"}`
	bodyUnavailable  = `{"error":"unavailable"}`
	bodyBadRequest   = `{"error":"bad_request"}`
)

// newReq construye una petición POST; ct vacío = sin Content-Type; bearer
// vacío = sin Authorization.
func newReq(path, body, ct, bearer string) *http.Request {
	req := httptest.NewRequest(http.MethodPost, path, strings.NewReader(body))
	if ct != "" {
		req.Header.Set("Content-Type", ct)
	}
	if bearer != "" {
		req.Header.Set("Authorization", "Bearer "+bearer)
	}
	return req
}

func serve(h http.Handler, req *http.Request) *httptest.ResponseRecorder {
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	return rec
}

// postJSON envía body con Content-Type: application/json.
func postJSON(t *testing.T, h http.Handler, path, body string) *httptest.ResponseRecorder {
	t.Helper()
	return serve(h, newReq(path, body, "application/json", ""))
}

func loginBody(t *testing.T, u, p string) string { return registerBody(t, u, p) }

func refreshBody(t *testing.T, tok string) string {
	t.Helper()
	b, err := json.Marshal(map[string]string{"refresh_token": tok})
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func postLogin(t *testing.T, h http.Handler, u, p string) *httptest.ResponseRecorder {
	t.Helper()
	return postJSON(t, h, "/v1/login", loginBody(t, u, p))
}

func postRefresh(t *testing.T, h http.Handler, tok string) *httptest.ResponseRecorder {
	t.Helper()
	return postJSON(t, h, "/v1/refresh", refreshBody(t, tok))
}

func postLogout(t *testing.T, h http.Handler, access, body string) *httptest.ResponseRecorder {
	t.Helper()
	return serve(h, newReq("/v1/logout", body, "application/json", access))
}

type tokenResp struct {
	Access, Refresh string
}

// mustTokens comprueba un 200 {"access_token","refresh_token","expires_in":900}
// (exactamente esos tres campos) con Cache-Control: no-store.
func mustTokens(t *testing.T, rec *httptest.ResponseRecorder) tokenResp {
	t.Helper()
	if rec.Code != http.StatusOK {
		t.Fatalf("código = %d, se esperaba 200 (cuerpo %q)", rec.Code, rec.Body.String())
	}
	if cc := rec.Header().Get("Cache-Control"); cc != "no-store" {
		t.Fatalf("Cache-Control = %q, se esperaba no-store", cc)
	}
	var m map[string]any
	if err := json.Unmarshal(rec.Body.Bytes(), &m); err != nil {
		t.Fatalf("cuerpo no JSON %q: %v", rec.Body.String(), err)
	}
	a, _ := m["access_token"].(string)
	r, _ := m["refresh_token"].(string)
	if len(m) != 3 || a == "" || r == "" || m["expires_in"] != float64(900) {
		t.Fatalf("cuerpo = %q, se esperaba access_token, refresh_token y expires_in 900", rec.Body.String())
	}
	if !auth.ValidRefreshTokenFormat(r) {
		t.Fatalf("refresh_token %q no es base64url de 32 bytes", r)
	}
	return tokenResp{a, r}
}

func assertCode(t *testing.T, rec *httptest.ResponseRecorder, code int, body string) {
	t.Helper()
	assertJSON(t, rec, code, body)
}

// verifySpy envuelve s.verifyPassword y anota contra qué hash se verificó.
type verifySpy struct {
	mu   sync.Mutex
	phcs []string
}

func spyVerifier(s *Server) *verifySpy {
	inner := s.verifyPassword
	sp := &verifySpy{}
	s.verifyPassword = func(pw, phc string) (bool, error) {
		sp.mu.Lock()
		sp.phcs = append(sp.phcs, phc)
		sp.mu.Unlock()
		return inner(pw, phc)
	}
	return sp
}

func (sp *verifySpy) reset() {
	sp.mu.Lock()
	sp.phcs = nil
	sp.mu.Unlock()
}

func (sp *verifySpy) get() []string {
	sp.mu.Lock()
	defer sp.mu.Unlock()
	return append([]string(nil), sp.phcs...)
}

// lookupSpy cuenta las búsquedas de cuenta por usuario.
type lookupSpy struct {
	Store
	mu    sync.Mutex
	names []string
}

func (l *lookupSpy) AccountByUsername(ctx context.Context, username string) (store.Account, error) {
	l.mu.Lock()
	l.names = append(l.names, username)
	l.mu.Unlock()
	return l.Store.AccountByUsername(ctx, username)
}

func (l *lookupSpy) reset() {
	l.mu.Lock()
	l.names = nil
	l.mu.Unlock()
}

func (l *lookupSpy) get() []string {
	l.mu.Lock()
	defer l.mu.Unlock()
	return append([]string(nil), l.names...)
}

// fakePHCFor / fakeVerify: verificador de pruebas barato para el doble.
func fakePHCFor(pw string) string { return "phc:" + pw }

func fakeVerify(pw, phc string) (bool, error) { return phc == fakePHCFor(pw), nil }

func newFakeLoginServer(t *testing.T) (*Server, *fakeStore) {
	t.Helper()
	f := &fakeStore{}
	s := newTestServer(f)
	s.verifyPassword = fakeVerify
	return s, f
}

// --- utilidades contra el PostgreSQL real ----------------------------------

func createRealAccount(t *testing.T, st *store.Store, name, pw string) string {
	t.Helper()
	phc, err := auth.HashPassword(pw)
	if err != nil {
		t.Fatal(err)
	}
	id, err := st.CreateAccount(context.Background(), name, phc)
	if err != nil {
		t.Fatalf("CreateAccount(%q): %v", name, err)
	}
	return id
}

func maxAuditID(t *testing.T, db *pgxpool.Pool) int64 {
	t.Helper()
	var id int64
	if err := db.QueryRow(context.Background(), `select coalesce(max(id), 0) from audit_log`).Scan(&id); err != nil {
		t.Fatal(err)
	}
	return id
}

// cleanupLogin borra al acabar: las auditorías cuyo actor contiene token, las
// que apuntan (payload.account_id) a cuentas con token, las login_fail con
// actor 'invalid' creadas durante la prueba, y las cuentas con token (sus
// sesiones caen por on delete cascade). Las pruebas corren en serie (-p 1).
func cleanupLogin(t *testing.T, db *pgxpool.Pool, token string) {
	t.Helper()
	start := maxAuditID(t, db)
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := db.Exec(ctx, `delete from audit_log
			where strpos(lower(actor), lower($1)) > 0
			   or payload->>'account_id' in (select id::text from accounts where strpos(lower(username), lower($1)) > 0)
			   or (actor = 'invalid' and event_type = 'login_fail' and id > $2)`, token, start); err != nil {
			t.Errorf("limpieza audit_log: %v", err)
		}
		if _, err := db.Exec(ctx, `delete from accounts where strpos(lower(username), lower($1)) > 0`, token); err != nil {
			t.Errorf("limpieza accounts: %v", err)
		}
	})
}

func liveSessionsDB(t *testing.T, db *pgxpool.Pool, accountID string) int {
	t.Helper()
	var n int
	if err := db.QueryRow(context.Background(), `select count(*) from sessions where account_id = $1 and not revoked`, accountID).Scan(&n); err != nil {
		t.Fatal(err)
	}
	return n
}

func totalSessionsDB(t *testing.T, db *pgxpool.Pool, accountID string) int {
	t.Helper()
	var n int
	if err := db.QueryRow(context.Background(), `select count(*) from sessions where account_id = $1`, accountID).Scan(&n); err != nil {
		t.Fatal(err)
	}
	return n
}

func lastLoginDB(t *testing.T, db *pgxpool.Pool, accountID string) *time.Time {
	t.Helper()
	var ll *time.Time
	if err := db.QueryRow(context.Background(), `select last_login from accounts where id = $1`, accountID).Scan(&ll); err != nil {
		t.Fatal(err)
	}
	return ll
}

func auditCount(t *testing.T, db *pgxpool.Pool, actor, event string) int {
	t.Helper()
	var n int
	if err := db.QueryRow(context.Background(), `select count(*) from audit_log where actor = $1 and event_type = $2`, actor, event).Scan(&n); err != nil {
		t.Fatal(err)
	}
	return n
}

// sameResponse exige mismo código, cuerpo byte a byte y mismas cabeceras.
func sameResponse(t *testing.T, what string, got, want *httptest.ResponseRecorder) {
	t.Helper()
	if got.Code != want.Code || got.Body.String() != want.Body.String() {
		t.Fatalf("%s: %d %q; se esperaba lo mismo que la referencia %d %q", what, got.Code, got.Body.String(), want.Code, want.Body.String())
	}
	if !reflect.DeepEqual(got.Header(), want.Header()) {
		t.Fatalf("%s: cabeceras %v; referencia %v", what, got.Header(), want.Header())
	}
}

// --- login contra el PostgreSQL real -----------------------------------------

func TestLoginOK(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6ok_" + token
	pw := "contraseña " + randHex(t, 4)
	id := createRealAccount(t, st, name, pw)

	// Mayúsculas ASCII: el usuario se normaliza.
	tk := mustTokens(t, postLogin(t, s, strings.ToUpper(name), pw))

	sub, err := auth.ParseAccessToken([]byte(testConfig().JWTSecret), tk.Access, fixedNow())
	if err != nil || sub != id {
		t.Fatalf("access_token: sub = %q, err %v; se esperaba %s", sub, err, id)
	}

	var raw []byte
	var exp time.Time
	var ip, ua string
	var revoked bool
	err = db.QueryRow(context.Background(),
		`select token_hash, expires_at, ip, coalesce(user_agent, ''), revoked from sessions where account_id = $1`, id).
		Scan(&raw, &exp, &ip, &ua, &revoked)
	if err != nil {
		t.Fatalf("sesión no encontrada: %v", err)
	}
	want := sha256.Sum256([]byte(tk.Refresh))
	if len(raw) != 32 || string(raw) != string(want[:]) {
		t.Fatalf("token_hash = %x (%d bytes); se esperaba SHA-256 del refresh", raw, len(raw))
	}
	if string(raw) == tk.Refresh || strings.Contains(string(raw), tk.Refresh) {
		t.Fatal("token_hash contiene el refresh en claro")
	}
	if !exp.Equal(fixedNow().Add(7*24*time.Hour)) || revoked || ip != "192.0.2.1" {
		t.Fatalf("sesión: expires_at %v, revoked %v, ip %q", exp, revoked, ip)
	}
	if n := totalSessionsDB(t, db, id); n != 1 {
		t.Fatalf("%d sesiones, se esperaba 1", n)
	}
	if ll := lastLoginDB(t, db, id); ll == nil || !ll.Equal(fixedNow()) {
		t.Fatalf("last_login = %v, se esperaba %v", ll, fixedNow())
	}
	var okRows int
	if err := db.QueryRow(context.Background(),
		`select count(*) from audit_log where actor = $1 and event_type = 'login_ok' and payload->>'account_id' = $2`, name, id).Scan(&okRows); err != nil {
		t.Fatal(err)
	}
	if okRows != 1 {
		t.Fatalf("filas login_ok = %d, se esperaba 1", okRows)
	}
	// Ni la contraseña ni los tokens aparecen en la fila de sesión ni en la auditoría.
	var dump string
	if err := db.QueryRow(context.Background(),
		`select coalesce(string_agg(x.r, ' '), '') from (
		   select row_to_json(s)::text as r from sessions s where account_id = $1
		   union all select row_to_json(l)::text from audit_log l where actor = $2) x`, id, name).Scan(&dump); err != nil {
		t.Fatal(err)
	}
	for _, secret := range []string{pw, tk.Access, tk.Refresh} {
		if strings.Contains(dump, secret) {
			t.Fatalf("un secreto aparece en la base: %s", dump)
		}
	}
}

// Review Focus 2: contraseña mala y usuario inexistente → misma respuesta (código,
// cuerpo y cabeceras) y exactamente UNA verificación argon2 en cada caso (el
// inexistente contra el hash señuelo).
func TestLoginWrongPasswordVsUnknownUser(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	spy := spyVerifier(s)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6wp_" + token
	id := createRealAccount(t, st, name, "la buena contraseña")

	wrong := postLogin(t, s, name, "la mala contraseña")
	assertCode(t, wrong, http.StatusUnauthorized, bodyInvalidCreds)
	if got := spy.get(); len(got) != 1 || got[0] == s.decoyHash {
		t.Fatalf("contraseña mala: %d verificaciones (señuelo=%v); se esperaba 1 contra el hash real", len(got), len(got) == 1 && got[0] == s.decoyHash)
	}

	spy.reset()
	unknown := postLogin(t, s, "t6nadie_"+token, "la mala contraseña")
	sameResponse(t, "usuario inexistente", unknown, wrong)
	if got := spy.get(); len(got) != 1 || got[0] != s.decoyHash {
		t.Fatalf("usuario inexistente: %d verificaciones; se esperaba exactamente 1 contra el hash señuelo", len(got))
	}

	if n := totalSessionsDB(t, db, id); n != 0 {
		t.Fatalf("%d sesiones creadas en fallos", n)
	}
	if ll := lastLoginDB(t, db, id); ll != nil {
		t.Fatalf("last_login actualizado en un fallo: %v", ll)
	}
	if auditCount(t, db, name, "login_fail") != 1 || auditCount(t, db, "t6nadie_"+token, "login_fail") != 1 {
		t.Fatal("falta la auditoría login_fail con el usuario normalizado")
	}
}

// Un usuario inválido (signo Kelvin, espacios, vacío, 33 caracteres, Unicode,
// enorme) responde EXACTAMENTE como una contraseña mala, con una verificación
// contra el señuelo, sin buscar en la base y sin encontrar la cuenta real
// aunque la contraseña sea la correcta. Contra el PostgreSQL real: con
// collation en_US.utf8, lower(U&'\212Aadm_…') = 'kadm_…', así que buscar sin
// normalizar encontraría la cuenta.
func TestLoginInvalidUsernameSameAsWrongPassword(t *testing.T) {
	realSt, db := realDB(t)
	ls := &lookupSpy{Store: realSt}
	s := newTestServer(ls)
	spy := spyVerifier(s)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "kadm_" + token
	pw := "Correcta-" + randHex(t, 4)
	id := createRealAccount(t, realSt, name, pw)

	ref := postLogin(t, s, name, "contraseña equivocada")
	assertCode(t, ref, http.StatusUnauthorized, bodyInvalidCreds)

	huge := strings.Repeat("x", 1000) + token
	cases := map[string]string{
		"signo Kelvin":    "Kadm_" + token,
		"espacio delante": " " + name,
		"espacio detrás":  name + " ",
		"espacio dentro":  "kadm _" + token,
		"vacío":           "",
		"33 caracteres":   strings.Repeat("a", 33),
		"Unicode":         "ñandú_" + token,
		"ancho cero":      name + "​",
		"s larga":         "ſadm_" + token,
		"enorme (1000+)":  huge,
		"demasiado corto": "ab",
		"salto de línea":  name + "\n",
	}
	for label, u := range cases {
		t.Run(label, func(t *testing.T) {
			spy.reset()
			ls.reset()
			rec := postLogin(t, s, u, pw) // contraseña CORRECTA de la cuenta real
			sameResponse(t, label, rec, ref)
			got := spy.get()
			if len(got) != 1 || got[0] != s.decoyHash {
				t.Fatalf("%d verificaciones; se esperaba exactamente 1 contra el señuelo", len(got))
			}
			if l := ls.get(); len(l) != 0 {
				t.Fatalf("se buscó en la base un usuario inválido: %q", l)
			}
		})
	}
	if n := totalSessionsDB(t, db, id); n != 0 {
		t.Fatalf("un usuario inválido abrió %d sesiones de la cuenta real", n)
	}
	if ll := lastLoginDB(t, db, id); ll != nil {
		t.Fatalf("last_login actualizado: %v", ll)
	}
	// Auditoría: actor 'invalid', nunca el texto recibido.
	var leaked int
	if err := db.QueryRow(context.Background(),
		`select count(*) from audit_log where strpos(actor, 'xxxxxxxxxx') > 0 or strpos(actor, U&'\212A') > 0 or strpos(payload::text, 'xxxxxxxxxx') > 0`).Scan(&leaked); err != nil {
		t.Fatal(err)
	}
	if leaked != 0 {
		t.Fatalf("%d filas de auditoría contienen el usuario inválido en bruto", leaked)
	}
}

func TestLoginBannedAccount(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	spy := spyVerifier(s)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6ban_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)
	if _, err := db.Exec(context.Background(), `update accounts set banned = true where id = $1`, id); err != nil {
		t.Fatal(err)
	}

	ref := postLogin(t, s, name, "contraseña equivocada")
	assertCode(t, ref, http.StatusUnauthorized, bodyInvalidCreds)

	spy.reset()
	rec := postLogin(t, s, name, pw) // contraseña correcta, cuenta baneada
	sameResponse(t, "cuenta baneada con la contraseña correcta", rec, ref)
	if got := spy.get(); len(got) != 1 {
		t.Fatalf("%d verificaciones; se esperaba exactamente 1", len(got))
	}
	if n := totalSessionsDB(t, db, id); n != 0 {
		t.Fatalf("la cuenta baneada abrió %d sesiones", n)
	}
	if ll := lastLoginDB(t, db, id); ll != nil {
		t.Fatalf("last_login actualizado en una cuenta baneada: %v", ll)
	}
}

// IP de RemoteAddr (no de X-Forwarded-For) y User-Agent saneado y truncado.
func TestLoginSessionIPAndUserAgent(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6ip_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)

	req := newReq("/v1/login", loginBody(t, name, pw), "application/json", "")
	req.RemoteAddr = "203.0.113.9:5555"
	req.Header.Set("X-Forwarded-For", "1.1.1.1")
	req.Header.Set("X-Real-IP", "8.8.8.8")
	req.Header.Set("User-Agent", strings.Repeat("é", 300)+"\x00\x01\x7f\xff fin")
	mustTokens(t, serve(s, req))

	var ip, ua string
	if err := db.QueryRow(context.Background(), `select ip, user_agent from sessions where account_id = $1`, id).Scan(&ip, &ua); err != nil {
		t.Fatal(err)
	}
	if ip != "203.0.113.9" {
		t.Fatalf("ip = %q, se esperaba la de RemoteAddr 203.0.113.9", ip)
	}
	if len(ua) > maxUserAgentBytes || !utf8.ValidString(ua) || strings.ContainsAny(ua, "\x00\x01\x7f") || !strings.HasPrefix(ua, "éé") {
		t.Fatalf("user_agent no saneado: %d bytes %q", len(ua), ua)
	}
}

// --- login con doble ----------------------------------------------------------

// Cola de argon2 saturada: 503 unavailable + Retry-After igual para usuario
// conocido, desconocido e inválido, sin verificar más allá del cupo.
func TestLoginSaturatedQueueReturns503(t *testing.T) {
	s, f := newFakeLoginServer(t)
	f.addAccount("conocido", fakePHCFor("clave correcta"), false)
	s.argonSem = make(chan struct{}, 1)
	s.argonWait = 50 * time.Millisecond

	var calls atomic.Int64
	unblock := make(chan struct{})
	var once sync.Once
	release := func() { once.Do(func() { close(unblock) }) }
	t.Cleanup(release)
	s.verifyPassword = func(pw, phc string) (bool, error) {
		calls.Add(1)
		<-unblock
		return fakeVerify(pw, phc)
	}

	first := make(chan *httptest.ResponseRecorder, 1)
	go func() {
		first <- serve(s, newReq("/v1/login", loginBody(t, "conocido", "clave correcta"), "application/json", ""))
	}()
	deadline := time.Now().Add(2 * time.Second)
	for calls.Load() != 1 {
		if time.Now().After(deadline) {
			t.Fatal("la 1.ª petición no llegó al verificador en 2 s")
		}
		time.Sleep(time.Millisecond)
	}

	var ref *httptest.ResponseRecorder
	for _, u := range []string{"conocido", "desconocido", "Konocido"} {
		done := make(chan *httptest.ResponseRecorder, 1)
		go func() { done <- serve(s, newReq("/v1/login", loginBody(t, u, "x"), "application/json", "")) }()
		var rec *httptest.ResponseRecorder
		select {
		case rec = <-done:
		case <-time.After(2 * time.Second):
			t.Fatalf("%q: sigue esperando turno tras 2 s", u)
		}
		assertCode(t, rec, http.StatusServiceUnavailable, bodyUnavailable)
		if ra := rec.Header().Get("Retry-After"); ra != "1" {
			t.Fatalf("%q: Retry-After = %q", u, ra)
		}
		if ref == nil {
			ref = rec
		} else {
			sameResponse(t, u, rec, ref)
		}
	}
	if n := calls.Load(); n != 1 {
		t.Fatalf("%d verificaciones; con la cola llena no debía verificarse nada más", n)
	}
	release()
	select {
	case rec := <-first:
		mustTokens(t, rec)
	case <-time.After(2 * time.Second):
		t.Fatal("la 1.ª petición no terminó")
	}
	if len(s.argonSem) != 0 {
		t.Fatalf("quedan %d huecos del semáforo ocupados", len(s.argonSem))
	}
}

// Errores estructurales del cuerpo: 400 sin verificar; usuario o contraseña
// ausentes cuentan como credenciales malas (401 uniforme, 1 verificación).
func TestLoginBadRequests(t *testing.T) {
	s, _ := newFakeLoginServer(t)
	spy := spyVerifier(s)
	for _, body := range []string{``, `null`, `[]`, `{"username":`, `{"username":1,"password":"x"}`,
		`{"username":"a","password":"b","extra":1}`, `{"username":"a","password":"b"} basura`} {
		spy.reset()
		assertCode(t, postJSON(t, s, "/v1/login", body), http.StatusBadRequest, bodyBadRequest)
		if n := len(spy.get()); n != 0 {
			t.Fatalf("cuerpo %q: %d verificaciones; se esperaban 0", body, n)
		}
	}
	for _, body := range []string{`{}`, `{"username":"alguien"}`, `{"password":"x"}`} {
		spy.reset()
		assertCode(t, postJSON(t, s, "/v1/login", body), http.StatusUnauthorized, bodyInvalidCreds)
		if n := len(spy.get()); n != 1 {
			t.Fatalf("cuerpo %q: %d verificaciones; se esperaba 1", body, n)
		}
	}
	rec := serve(s, newReq("/v1/login", `{"username":"`+strings.Repeat("a", 5000)+`"}`, "application/json", ""))
	assertCode(t, rec, http.StatusRequestEntityTooLarge, `{"error":"payload_too_large"}`)
}

// Un hash guardado corrupto da el mismo 401 (no 500): no revela nada.
func TestLoginMalformedStoredHash(t *testing.T) {
	f := &fakeStore{}
	s := newTestServer(f) // verificador real
	f.addAccount("corrupto", "$argon2id$v=19$m=1,t=1,p=1$xx$yy", false)
	assertCode(t, postLogin(t, s, "corrupto", "lo que sea 123"), http.StatusUnauthorized, bodyInvalidCreds)
}

// Fallos del store: búsqueda o sesión → 503 sin verificar de más; fallo de
// last_login o de auditoría → login correcto igualmente.
func TestLoginStoreErrors(t *testing.T) {
	s, f := newFakeLoginServer(t)
	f.addAccount("usuario1", fakePHCFor("clave correcta"), false)
	f.lookupErr = errors.New("conexión rechazada")
	assertCode(t, postLogin(t, s, "usuario1", "clave correcta"), http.StatusServiceUnavailable, bodyUnavailable)
	f.lookupErr = nil
	f.sessionErr = errors.New("conexión rechazada")
	assertCode(t, postLogin(t, s, "usuario1", "clave correcta"), http.StatusServiceUnavailable, bodyUnavailable)
	f.sessionErr = nil
	f.touchErr = errors.New("conexión rechazada")
	f.auditErr = errors.New("audit caído")
	mustTokens(t, postLogin(t, s, "usuario1", "clave correcta"))
}

// --- refresh ----------------------------------------------------------------

func TestRefreshRotation(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6rot_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)

	t1 := mustTokens(t, postLogin(t, s, name, pw))
	t2 := mustTokens(t, postRefresh(t, s, t1.Refresh))
	if t2.Refresh == t1.Refresh {
		t.Fatal("refresh no rotado")
	}
	if sub, err := auth.ParseAccessToken([]byte(testConfig().JWTSecret), t2.Access, fixedNow()); err != nil || sub != id {
		t.Fatalf("access nuevo: %q, %v", sub, err)
	}
	h1 := sha256.Sum256([]byte(t1.Refresh))
	var revoked bool
	if err := db.QueryRow(context.Background(), `select revoked from sessions where token_hash = $1`, h1[:]).Scan(&revoked); err != nil || !revoked {
		t.Fatalf("la sesión vieja no quedó revocada: %v, %v", revoked, err)
	}
	if n := liveSessionsDB(t, db, id); n != 1 {
		t.Fatalf("%d sesiones vivas tras rotar, se esperaba 1", n)
	}
	t3 := mustTokens(t, postRefresh(t, s, t2.Refresh)) // la cadena sigue
	// El refresh viejo ya no sirve.
	assertCode(t, postRefresh(t, s, t1.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	_ = t3
}

// Reutilizar un refresh ya rotado → 401 y se revocan TODAS las sesiones de la
// cuenta, incluida la recién rotada; las de otra cuenta no se tocan.
func TestRefreshReuseRevokesAll(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6reu_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)
	otherName := "t6otr_" + token
	otherID := createRealAccount(t, st, otherName, pw)

	a := mustTokens(t, postLogin(t, s, name, pw))
	b := mustTokens(t, postLogin(t, s, name, pw)) // otro dispositivo
	o := mustTokens(t, postLogin(t, s, otherName, pw))
	a2 := mustTokens(t, postRefresh(t, s, a.Refresh))
	if n := liveSessionsDB(t, db, id); n != 2 {
		t.Fatalf("%d sesiones vivas antes del reuso, se esperaban 2", n)
	}

	assertCode(t, postRefresh(t, s, a.Refresh), http.StatusUnauthorized, bodyInvalidToken) // reuso
	if n := liveSessionsDB(t, db, id); n != 0 {
		t.Fatalf("tras el reuso quedan %d sesiones vivas; se esperaba 0", n)
	}
	assertCode(t, postRefresh(t, s, a2.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	assertCode(t, postRefresh(t, s, b.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	if auditCount(t, db, name, "refresh_reuse_detected") < 1 {
		t.Fatal("falta la auditoría refresh_reuse_detected")
	}
	if n := liveSessionsDB(t, db, otherID); n != 1 {
		t.Fatalf("la otra cuenta tiene %d sesiones vivas, se esperaba 1", n)
	}
	mustTokens(t, postRefresh(t, s, o.Refresh))
	// Se puede volver a entrar con la contraseña.
	mustTokens(t, postLogin(t, s, name, pw))
}

// Caducidad con el reloj inyectado: vale hasta 7 días menos 1 s; a los 7 días
// exactos y a los 8 → 401, sin revocar en bloque (no es un reuso).
func TestRefreshExpired(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6exp_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)

	r1 := mustTokens(t, postLogin(t, s, name, pw))
	r2 := mustTokens(t, postLogin(t, s, name, pw))
	r3 := mustTokens(t, postLogin(t, s, name, pw))

	var mu sync.Mutex
	now := fixedNow()
	s.now = func() time.Time { mu.Lock(); defer mu.Unlock(); return now }
	set := func(d time.Duration) { mu.Lock(); now = fixedNow().Add(d); mu.Unlock() }

	set(7*24*time.Hour - time.Second)
	mustTokens(t, postRefresh(t, s, r1.Refresh))
	set(7 * 24 * time.Hour)
	assertCode(t, postRefresh(t, s, r2.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	set(8 * 24 * time.Hour)
	assertCode(t, postRefresh(t, s, r3.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	// r2 y r3 siguen sin revocar (caducados) y la sesión rotada de r1 sigue viva.
	var live int
	if err := db.QueryRow(context.Background(),
		`select count(*) from sessions where account_id = $1 and not revoked and expires_at > $2`, id, fixedNow().Add(8*24*time.Hour)).Scan(&live); err != nil {
		t.Fatal(err)
	}
	if live != 1 {
		t.Fatalf("sesiones vivas no caducadas = %d; se esperaba 1 (la rotada)", live)
	}
	if n := totalSessionsDB(t, db, id); n != 4 {
		t.Fatalf("%d sesiones; se esperaban 4 (3 logins + 1 rotación)", n)
	}
}

func TestRefreshBannedAccount(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6rbn_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)

	tk := mustTokens(t, postLogin(t, s, name, pw))
	if _, err := db.Exec(context.Background(), `update accounts set banned = true where id = $1`, id); err != nil {
		t.Fatal(err)
	}
	assertCode(t, postRefresh(t, s, tk.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	if n := totalSessionsDB(t, db, id); n != 1 {
		t.Fatalf("%d sesiones; una cuenta baneada no debe rotar", n)
	}
}

// Refresh desconocido, mal formado o ausente: nada más que 401/400.
func TestRefreshInvalidInputs(t *testing.T) {
	s, _ := newFakeLoginServer(t)
	unknown, _, err := auth.NewRefreshToken()
	if err != nil {
		t.Fatal(err)
	}
	var ref *httptest.ResponseRecorder
	for _, tok := range []string{unknown, "abc", strings.Repeat("A", 44), unknown + "=", "not base64 !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!"} {
		rec := postRefresh(t, s, tok)
		assertCode(t, rec, http.StatusUnauthorized, bodyInvalidToken)
		if ref == nil {
			ref = rec
		} else {
			sameResponse(t, tok, rec, ref)
		}
	}
	for _, body := range []string{`{}`, `{"refresh_token":""}`, `null`, `{"refresh_token":1}`, `{"refresh_token":"x","otro":1}`} {
		assertCode(t, postJSON(t, s, "/v1/refresh", body), http.StatusBadRequest, bodyBadRequest)
	}
}

func TestRefreshStoreErrors(t *testing.T) {
	s, f := newFakeLoginServer(t)
	f.addAccount("usuario1", fakePHCFor("clave correcta"), false)
	tk := mustTokens(t, postLogin(t, s, "usuario1", "clave correcta"))
	f.sessionErr = errors.New("conexión rechazada")
	assertCode(t, postRefresh(t, s, tk.Refresh), http.StatusServiceUnavailable, bodyUnavailable)
	f.sessionErr = nil
	mustTokens(t, postRefresh(t, s, tk.Refresh)) // el fallo no consumió el refresh
}

// --- logout -------------------------------------------------------------------

func TestLogoutRevokes(t *testing.T) {
	st, db := realDB(t)
	s := newTestServer(st)
	token := randHex(t, 6)
	cleanupLogin(t, db, token)
	name := "t6out_" + token
	pw := "contraseña correcta"
	id := createRealAccount(t, st, name, pw)

	tk := mustTokens(t, postLogin(t, s, name, pw))
	other := mustTokens(t, postLogin(t, s, name, pw)) // otra sesión de la misma cuenta
	rec := postLogout(t, s, tk.Access, refreshBody(t, tk.Refresh))
	if rec.Code != http.StatusNoContent || rec.Body.Len() != 0 {
		t.Fatalf("logout: %d %q; se esperaba 204 sin cuerpo", rec.Code, rec.Body.String())
	}
	h := sha256.Sum256([]byte(tk.Refresh))
	var revoked bool
	if err := db.QueryRow(context.Background(), `select revoked from sessions where token_hash = $1`, h[:]).Scan(&revoked); err != nil || !revoked {
		t.Fatalf("la sesión no quedó revocada: %v, %v", revoked, err)
	}
	if n := liveSessionsDB(t, db, id); n != 1 {
		t.Fatalf("logout solo debe revocar la sesión indicada: quedan %d vivas, se esperaba 1", n)
	}
	if auditCount(t, db, name, "logout") != 1 {
		t.Fatal("falta la auditoría logout")
	}
	// Idempotente.
	rec = postLogout(t, s, tk.Access, refreshBody(t, tk.Refresh))
	if rec.Code != http.StatusNoContent {
		t.Fatalf("segundo logout: %d %q; se esperaba 204", rec.Code, rec.Body.String())
	}
	if n := liveSessionsDB(t, db, id); n != 1 {
		t.Fatalf("el segundo logout revocó otras sesiones: quedan %d", n)
	}
	// El refresh cerrado ya no rota.
	assertCode(t, postRefresh(t, s, tk.Refresh), http.StatusUnauthorized, bodyInvalidToken)
	_ = other
}

// Contrato del logout: Bearer obligatorio; cuerpo {"refresh_token"} obligatorio;
// el refresh debe ser de la cuenta autenticada (si no, 401 invalid_token y no se
// toca); 204 idempotente.
func TestLogoutContract(t *testing.T) {
	s, f := newFakeLoginServer(t)
	idA := f.addAccount("cuenta_a", fakePHCFor("clave a"), false)
	idB := f.addAccount("cuenta_b", fakePHCFor("clave b"), false)
	ta := mustTokens(t, postLogin(t, s, "cuenta_a", "clave a"))
	tb := mustTokens(t, postLogin(t, s, "cuenta_b", "clave b"))

	// Sin Bearer / Bearer inválido.
	assertCode(t, postLogout(t, s, "", refreshBody(t, ta.Refresh)), http.StatusUnauthorized, bodyUnauthorized)
	assertCode(t, postLogout(t, s, "basura", refreshBody(t, ta.Refresh)), http.StatusUnauthorized, bodyUnauthorized)
	// Cuerpo inválido o sin refresh_token.
	for _, body := range []string{``, `{}`, `{"refresh_token":""}`, `null`, `{"refresh_token":"x","y":1}`} {
		assertCode(t, postLogout(t, s, ta.Access, body), http.StatusBadRequest, bodyBadRequest)
	}
	// Refresh de OTRA cuenta, desconocido o mal formado: 401 invalid_token idéntico.
	unknown, _, _ := auth.NewRefreshToken()
	foreign := postLogout(t, s, ta.Access, refreshBody(t, tb.Refresh))
	assertCode(t, foreign, http.StatusUnauthorized, bodyInvalidToken)
	sameResponse(t, "refresh desconocido", postLogout(t, s, ta.Access, refreshBody(t, unknown)), foreign)
	sameResponse(t, "refresh mal formado", postLogout(t, s, ta.Access, refreshBody(t, "abc")), foreign)
	if f.liveSessions(idB) != 1 {
		t.Fatal("el logout de A revocó la sesión de B")
	}
	// Propio: 204, dos veces.
	for i := 0; i < 2; i++ {
		rec := postLogout(t, s, ta.Access, refreshBody(t, ta.Refresh))
		if rec.Code != http.StatusNoContent {
			t.Fatalf("logout %d: %d %q", i, rec.Code, rec.Body.String())
		}
	}
	if f.liveSessions(idA) != 0 || f.liveSessions(idB) != 1 {
		t.Fatalf("sesiones vivas A=%d B=%d; se esperaba 0 y 1", f.liveSessions(idA), f.liveSessions(idB))
	}
	// Access caducado → 401 unauthorized.
	s.now = func() time.Time { return fixedNow().Add(16 * time.Minute) }
	assertCode(t, postLogout(t, s, tb.Access, refreshBody(t, tb.Refresh)), http.StatusUnauthorized, bodyUnauthorized)
}

// --- RequireAuth --------------------------------------------------------------

func TestRequireAuthMissingOrBadToken(t *testing.T) {
	s := newTestServer(&fakeStore{})
	secret := []byte(testConfig().JWTSecret)
	h := s.RequireAuth(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		id, ok := AccountIDFromContext(r.Context())
		if !ok {
			t.Error("RequireAuth dejó pasar sin account_id en el contexto")
		}
		writeJSON(w, http.StatusOK, map[string]string{"account_id": id})
	}))
	get := func(authz string) *httptest.ResponseRecorder {
		req := httptest.NewRequest(http.MethodGet, "/protegido", nil)
		if authz != "" {
			req.Header.Set("Authorization", authz)
		}
		return serve(h, req)
	}

	valid, err := auth.IssueAccessToken(secret, fakeAccountID, fixedNow())
	if err != nil {
		t.Fatal(err)
	}
	for _, authz := range []string{"Bearer " + valid, "bearer " + valid, "BEARER " + valid} {
		assertJSON(t, get(authz), http.StatusOK, `{"account_id":"`+fakeAccountID+`"}`)
	}

	expired, _ := auth.IssueAccessToken(secret, fakeAccountID, fixedNow().Add(-16*time.Minute))
	otherSecret, _ := auth.IssueAccessToken([]byte(strings.Repeat("z", 32)), fakeAccountID, fixedNow())
	parts := strings.Split(valid, ".")
	sig := []byte(parts[2])
	sig[3] ^= 1
	tampered := parts[0] + "." + parts[1] + "." + string(sig)
	header := base64.RawURLEncoding.EncodeToString([]byte(`{"alg":"none","typ":"JWT"}`))
	none := header + "." + parts[1] + "."
	refreshTok, _, _ := auth.NewRefreshToken()

	for label, authz := range map[string]string{
		"sin cabecera":        "",
		"esquema Basic":       "Basic dXNlcjpwYXNz",
		"solo Bearer":         "Bearer",
		"Bearer y espacio":    "Bearer ",
		"basura":              "Bearer basura",
		"caducado":            "Bearer " + expired,
		"firma alterada":      "Bearer " + tampered,
		"otro secreto":        "Bearer " + otherSecret,
		"alg none":            "Bearer " + none,
		"refresh como Bearer": "Bearer " + refreshTok,
		"token sin esquema":   valid,
		"doble espacio":       "Bearer  " + valid,
		"token y basura":      "Bearer " + valid + " extra",
	} {
		rec := get(authz)
		assertJSON(t, rec, http.StatusUnauthorized, bodyUnauthorized)
		if wa := rec.Header().Get("WWW-Authenticate"); wa != "Bearer" {
			t.Fatalf("%s: WWW-Authenticate = %q", label, wa)
		}
	}
}

// RequireAuth va por ruta: /healthz y el 404 siguen sin autenticación.
func TestRequireAuthDoesNotWrapHealthz(t *testing.T) {
	h := newTestServer(&fakeStore{})
	assertJSON(t, do(t, h, http.MethodGet, "/healthz", nil), http.StatusOK, `{"status":"ok"}`)
	assertJSON(t, do(t, h, http.MethodGet, "/no/existe", nil), http.StatusNotFound, `{"error":"not_found"}`)
	assertJSON(t, do(t, h, http.MethodGet, "/v1/logout", nil), http.StatusNotFound, `{"error":"not_found"}`)
	assertJSON(t, serve(h, newReq("/v1/logout", `{}`, "application/json", "")), http.StatusUnauthorized, bodyUnauthorized)
}

// --- Content-Type (Ruling 8) ----------------------------------------------------

// readSpy cuenta si alguien leyó el cuerpo.
type readSpy struct {
	r     io.Reader
	reads atomic.Int64
}

func (r *readSpy) Read(p []byte) (int, error) {
	r.reads.Add(1)
	return r.r.Read(p)
}

func TestContentTypeRequired(t *testing.T) {
	s, f := newFakeLoginServer(t)
	f.addAccount("ct_user", fakePHCFor("clave correcta"), false)
	tk := mustTokens(t, postLogin(t, s, "ct_user", "clave correcta"))
	spy := spyVerifier(s)
	var hashes atomic.Int64
	s.hashPassword = func(string) (string, error) { hashes.Add(1); return "phc:x", nil }

	routes := map[string]string{
		"/v1/register": registerBody(t, "nuevo_user", "contraseña valida"),
		"/v1/login":    loginBody(t, "ct_user", "clave correcta"),
		"/v1/refresh":  refreshBody(t, tk.Refresh),
		"/v1/logout":   refreshBody(t, tk.Refresh),
	}
	bad := [][]string{
		nil, {""}, {"text/plain"}, {"text/plain; charset=utf-8"}, {"application/x-www-form-urlencoded"},
		{"multipart/form-data; boundary=x"}, {"application/json; charset=latin1"}, {"application/jsonp"},
		{"application/json, text/plain"}, {"application/json; foo=bar"}, {"json"}, {"application/*"},
		{"application/json", "text/plain"},
	}
	f.mu.Lock()
	lookupsBefore, createsBefore := len(f.lookups), len(f.creates)
	f.mu.Unlock()
	for path, body := range routes {
		for _, cts := range bad {
			rs := &readSpy{r: strings.NewReader(body)}
			req := httptest.NewRequest(http.MethodPost, path, rs)
			for _, ct := range cts {
				req.Header.Add("Content-Type", ct)
			}
			req.Header.Set("Authorization", "Bearer "+tk.Access)
			rec := serve(s, req)
			assertJSON(t, rec, http.StatusUnsupportedMediaType, bodyUnsupported)
			if rs.reads.Load() != 0 {
				t.Fatalf("%s con Content-Type %q: se leyó el cuerpo antes del 415", path, cts)
			}
		}
	}
	f.mu.Lock()
	lookups, creates := len(f.lookups)-lookupsBefore, len(f.creates)-createsBefore
	f.mu.Unlock()
	if n := len(spy.get()); n != 0 || hashes.Load() != 0 || lookups != 0 || creates != 0 {
		t.Fatalf("un 415 hizo trabajo: %d verificaciones, %d hashes, %d búsquedas, %d altas", n, hashes.Load(), lookups, creates)
	}
	if f.liveSessions(f.accounts[0].ID) != 1 {
		t.Fatal("un 415 tocó las sesiones")
	}

	// Variantes aceptadas: llegan al handler (no 415).
	for _, ct := range []string{"application/json", "application/json; charset=utf-8", "Application/JSON; Charset=UTF-8", `application/json;charset="utf-8"`} {
		rec := serve(s, newReq("/v1/login", loginBody(t, "ct_user", "clave correcta"), ct, ""))
		if rec.Code != http.StatusOK {
			t.Fatalf("Content-Type %q: %d %q; se esperaba 200", ct, rec.Code, rec.Body.String())
		}
	}
}

// Ruling 8 aplicado a /v1/register: sin cabecera o text/plain → 415 sin hash ni
// store; application/json; charset=utf-8 → 201.
func TestRegisterContentType(t *testing.T) {
	st := &fakeStore{}
	s := newTestServer(st)
	var hashes atomic.Int64
	s.hashPassword = func(string) (string, error) { hashes.Add(1); return "$argon2id$x", nil }
	body := registerBody(t, "ct_registro", "contraseña valida")

	assertJSON(t, serve(s, newReq("/v1/register", body, "", "")), http.StatusUnsupportedMediaType, bodyUnsupported)
	assertJSON(t, serve(s, newReq("/v1/register", body, "text/plain", "")), http.StatusUnsupportedMediaType, bodyUnsupported)
	if hashes.Load() != 0 || len(st.creates) != 0 {
		t.Fatalf("un 415 hizo trabajo: %d hashes, %d altas", hashes.Load(), len(st.creates))
	}
	accountID(t, serve(s, newReq("/v1/register", body, "application/json; charset=utf-8", "")))
	if hashes.Load() != 1 || len(st.creates) != 1 {
		t.Fatalf("registro con charset: %d hashes, %d altas", hashes.Load(), len(st.creates))
	}
}

// --- registros (logs) -------------------------------------------------------------

// Ni la contraseña ni ningún token (ni el hash del refresh) aparecen en los
// registros, en caminos de éxito y de fallo.
func TestLoginNeverLogsSecrets(t *testing.T) {
	logs := captureLogs(t)
	pw := "NoMeLogees-" + randHex(t, 8)
	s, f := newFakeLoginServer(t)
	f.addAccount("logs_user", fakePHCFor(pw), false)
	var secrets []string
	collect := func(tk tokenResp) {
		h := sha256.Sum256([]byte(tk.Refresh))
		secrets = append(secrets, tk.Access, tk.Refresh, hex.EncodeToString(h[:]),
			base64.StdEncoding.EncodeToString(h[:]), strings.Split(tk.Access, ".")[2])
	}

	t1 := mustTokens(t, postLogin(t, s, "logs_user", pw))
	collect(t1)
	assertCode(t, postLogin(t, s, "logs_user", pw+"x"), http.StatusUnauthorized, bodyInvalidCreds)

	f.auditErr = errors.New("audit caído")
	f.touchErr = errors.New("touch caído")
	t2 := mustTokens(t, postLogin(t, s, "logs_user", pw))
	collect(t2)
	f.auditErr, f.touchErr = nil, nil

	f.sessionErr = errors.New("insert caído")
	assertCode(t, postLogin(t, s, "logs_user", pw), http.StatusServiceUnavailable, bodyUnavailable)
	assertCode(t, postRefresh(t, s, t2.Refresh), http.StatusServiceUnavailable, bodyUnavailable)
	f.sessionErr = nil

	f.lookupErr = errors.New("select caído")
	assertCode(t, postLogin(t, s, "logs_user", pw), http.StatusServiceUnavailable, bodyUnavailable)
	f.lookupErr = nil

	t3 := mustTokens(t, postRefresh(t, s, t1.Refresh))
	collect(t3)
	f.auditErr = errors.New("audit caído")
	assertCode(t, postRefresh(t, s, t1.Refresh), http.StatusUnauthorized, bodyInvalidToken) // reuso
	f.auditErr = nil
	t4 := mustTokens(t, postLogin(t, s, "logs_user", pw))
	collect(t4)
	f.auditErr = errors.New("audit caído")
	if rec := postLogout(t, s, t4.Access, refreshBody(t, t4.Refresh)); rec.Code != http.StatusNoContent {
		t.Fatalf("logout: %d", rec.Code)
	}
	f.auditErr = nil

	out := logs.String()
	if out == "" || !strings.Contains(out, "level=WARN") {
		t.Fatalf("no se capturaron los avisos esperados; la prueba no comprobaría nada:\n%s", out)
	}
	for _, sec := range append(secrets, pw, pw[len("NoMeLogees-"):]) {
		if sec != "" && strings.Contains(out, sec) {
			t.Fatalf("un secreto aparece en los registros (%q…):\n%s", sec[:8], out)
		}
	}
}
