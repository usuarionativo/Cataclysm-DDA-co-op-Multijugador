package api

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"os"
	"regexp"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/cdda-coop/infra/gateway/internal/auth"
	"github.com/cdda-coop/infra/gateway/internal/store"
)

// --- utilidades -------------------------------------------------------------

var uuidRe = regexp.MustCompile(`^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$`)

func newTestServer(st Store) *Server {
	return NewServer(testConfig(), st, allowAll{}, fixedNow).(*Server)
}

func randHex(t *testing.T, n int) string {
	t.Helper()
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		t.Fatal(err)
	}
	return hex.EncodeToString(b)
}

func registerBody(t *testing.T, username, password string) string {
	t.Helper()
	b, err := json.Marshal(map[string]string{"username": username, "password": password})
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

// postRegister envía el cuerpo con Content-Type: application/json (Ruling 8).
func postRegister(t *testing.T, h http.Handler, body string) *httptest.ResponseRecorder {
	t.Helper()
	return postJSON(t, h, "/v1/register", body)
}

// postRegisterChunked envía el cuerpo sin Content-Length (como un cliente chunked).
func postRegisterChunked(t *testing.T, h http.Handler, body string) *httptest.ResponseRecorder {
	t.Helper()
	req := httptest.NewRequest(http.MethodPost, "/v1/register", io.MultiReader(strings.NewReader(body)))
	req.Header.Set("Content-Type", "application/json")
	req.ContentLength = -1
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	return rec
}

// accountID comprueba un 201 {"account_id":"<uuid>"} (sin más campos) y devuelve el id.
func accountID(t *testing.T, rec *httptest.ResponseRecorder) string {
	t.Helper()
	if rec.Code != http.StatusCreated {
		t.Fatalf("código = %d, se esperaba 201 (cuerpo %q)", rec.Code, rec.Body.String())
	}
	if ct := rec.Header().Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
	var m map[string]string
	if err := json.Unmarshal(rec.Body.Bytes(), &m); err != nil {
		t.Fatalf("cuerpo no JSON %q: %v", rec.Body.String(), err)
	}
	if len(m) != 1 || !uuidRe.MatchString(m["account_id"]) {
		t.Fatalf("cuerpo = %q, se esperaba solo {\"account_id\":\"<uuid>\"}", rec.Body.String())
	}
	return m["account_id"]
}

// realDB abre DOS conexiones a la base de PRUEBAS (I3, Ruling 3):
//   - el store real (sistema bajo prueba) con DATABASE_URL = rol cdda_gateway,
//     el mismo con el que corre el gateway: el servidor y el store solo pueden
//     hacer lo que el rol permite;
//   - un pool de FIXTURES con TEST_FIXTURE_DATABASE_URL = propietario de la base,
//     solo para preparar y comprobar (crear/borrar mundos, personajes y cuentas de
//     usar y tirar, marcar baneos, leer audit_log y sessions). Debe apuntar a una
//     base *_test: si no, la prueba falla (nunca el propietario sobre desarrollo).
//
// Las pruebas que lo usan se ejecutan en serie (go test -p 1, sin t.Parallel)
// y borran en t.Cleanup lo que crean (Ruling 4).
func realDB(t *testing.T) (*store.Store, *pgxpool.Pool) {
	t.Helper()
	url := os.Getenv("DATABASE_URL")
	if url == "" {
		t.Skip("DATABASE_URL no definida: se omite la prueba contra PostgreSQL")
	}
	fxURL := os.Getenv("TEST_FIXTURE_DATABASE_URL")
	if fxURL == "" {
		t.Fatal("TEST_FIXTURE_DATABASE_URL no definida (la define el servicio gateway-test de compose): sin ella no hay conexión de fixtures")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	st, err := store.New(ctx, url)
	if err != nil {
		t.Fatalf("store.New: %v", err)
	}
	t.Cleanup(st.Close)
	cfg, err := pgxpool.ParseConfig(fxURL)
	if err != nil {
		t.Fatal("TEST_FIXTURE_DATABASE_URL no es una URL de PostgreSQL válida")
	}
	db, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		t.Fatal("no se pudo crear el pool de fixtures")
	}
	t.Cleanup(db.Close)
	var name string
	if err := db.QueryRow(ctx, `select current_database()`).Scan(&name); err != nil {
		t.Fatalf("conexión de fixtures: %v", err)
	}
	if !strings.HasSuffix(name, "_test") {
		t.Fatalf("TEST_FIXTURE_DATABASE_URL apunta a la base %q: solo se admite una base *_test", name)
	}
	return st, db
}

// cleanupUser borra (sin distinguir mayúsculas) la cuenta y su auditoría al acabar.
func cleanupUser(t *testing.T, db *pgxpool.Pool, username string) {
	t.Helper()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := db.Exec(ctx, `delete from audit_log where lower(actor) = lower($1)`, username); err != nil {
			t.Errorf("limpieza audit_log: %v", err)
		}
		if _, err := db.Exec(ctx, `delete from accounts where lower(username) = lower($1)`, username); err != nil {
			t.Errorf("limpieza accounts: %v", err)
		}
	})
}

// cleanupContaining borra al acabar toda cuenta (y su auditoría) cuyo usuario
// contenga token (un sufijo aleatorio único de la prueba). Cubre variantes del
// nombre que una regresión dejara pasar (p. ej. "K"+nombre plegado a "k"+nombre).
func cleanupContaining(t *testing.T, db *pgxpool.Pool, token string) {
	t.Helper()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := db.Exec(ctx, `delete from audit_log where strpos(lower(actor), lower($1)) > 0`, token); err != nil {
			t.Errorf("limpieza audit_log: %v", err)
		}
		if _, err := db.Exec(ctx, `delete from accounts where strpos(lower(username), lower($1)) > 0`, token); err != nil {
			t.Errorf("limpieza accounts: %v", err)
		}
	})
}

// countTokenRows cuenta solo las filas de la prueba: cuentas cuyo usuario contiene
// token y filas de audit_log cuyo actor o payload lo contienen (sin distinguir
// mayúsculas, sin comodines de LIKE). Lo usa la conexión de fixtures (el gateway no
// puede leer audit_log).
func countTokenRows(t *testing.T, db *pgxpool.Pool, token string) (accounts, audit int) {
	t.Helper()
	ctx := context.Background()
	if err := db.QueryRow(ctx, `select count(*) from accounts where strpos(lower(username), lower($1)) > 0`, token).Scan(&accounts); err != nil {
		t.Fatalf("count accounts: %v", err)
	}
	if err := db.QueryRow(ctx,
		`select count(*) from audit_log where strpos(lower(actor), lower($1)) > 0 or strpos(lower(payload::text), lower($1)) > 0`,
		token).Scan(&audit); err != nil {
		t.Fatalf("count audit_log: %v", err)
	}
	return accounts, audit
}

// countingStore envuelve un Store y cuenta TODAS las llamadas (para afirmar
// que una petición inválida no toca la base de datos).
type countingStore struct {
	Store
	calls atomic.Int64
}

func (c *countingStore) Ping(ctx context.Context) error {
	c.calls.Add(1)
	return c.Store.Ping(ctx)
}

func (c *countingStore) CreateAccount(ctx context.Context, username, hash string) (string, error) {
	c.calls.Add(1)
	return c.Store.CreateAccount(ctx, username, hash)
}

func (c *countingStore) Audit(ctx context.Context, actor, event string, payload map[string]any) error {
	c.calls.Add(1)
	return c.Store.Audit(ctx, actor, event, payload)
}

// syncBuffer es un io.Writer seguro para varias goroutines (salida del logger).
type syncBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *syncBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *syncBuffer) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

// captureLogs redirige el logger por defecto (nivel Debug) hasta el final de la prueba.
func captureLogs(t *testing.T) *syncBuffer {
	t.Helper()
	buf := &syncBuffer{}
	prev := slog.Default()
	slog.SetDefault(slog.New(slog.NewTextHandler(buf, &slog.HandlerOptions{Level: slog.LevelDebug})))
	t.Cleanup(func() { slog.SetDefault(prev) })
	return buf
}

// --- pruebas contra el PostgreSQL real ------------------------------------

func TestRegisterOK(t *testing.T) {
	st, db := realDB(t)
	h := newTestServer(st)
	name := "t5ok_" + randHex(t, 6)
	cleanupUser(t, db, name)

	id := accountID(t, postRegister(t, h, registerBody(t, name, "contraseña segura")))

	var gotName, gotHash string
	err := db.QueryRow(context.Background(), `select username, password_hash from accounts where id = $1`, id).Scan(&gotName, &gotHash)
	if err != nil {
		t.Fatalf("la cuenta %s no está en la base: %v", id, err)
	}
	if gotName != name {
		t.Fatalf("username guardado = %q, se esperaba %q", gotName, name)
	}
	if ok, err := auth.VerifyPassword("contraseña segura", gotHash); err != nil || !ok {
		t.Fatalf("el hash guardado no verifica la contraseña: %v, %v", ok, err)
	}
}

// `Ana…` y luego `ana…`: la misma cuenta. Se guarda normalizado en minúsculas.
func TestRegisterCaseCollision(t *testing.T) {
	st, db := realDB(t)
	h := newTestServer(st)
	suffix := randHex(t, 6)
	lower := "ana_" + suffix
	cleanupUser(t, db, lower)

	id := accountID(t, postRegister(t, h, registerBody(t, "Ana_"+suffix, "contraseña uno")))
	var stored string
	if err := db.QueryRow(context.Background(), `select username from accounts where id = $1`, id).Scan(&stored); err != nil {
		t.Fatal(err)
	}
	if stored != lower {
		t.Fatalf("username guardado = %q, se esperaba el normalizado %q", stored, lower)
	}

	for _, variant := range []string{lower, strings.ToUpper(lower), "aNA_" + suffix} {
		rec := postRegister(t, h, registerBody(t, variant, "contraseña dos"))
		assertJSON(t, rec, http.StatusConflict, `{"error":"username_taken"}`)
	}
	var n int
	if err := db.QueryRow(context.Background(), `select count(*) from accounts where lower(username) = $1`, lower).Scan(&n); err != nil {
		t.Fatal(err)
	}
	if n != 1 {
		t.Fatalf("hay %d cuentas para %q, se esperaba 1", n, lower)
	}
}

// Entradas inválidas: 400/413 con el código exacto y SIN tocar la base de datos
// (ninguna llamada al store y mismo número de filas antes y después).
func TestRegisterInvalidInputs(t *testing.T) {
	realSt, db := realDB(t)
	st := &countingStore{Store: realSt}
	h := newTestServer(st)
	token := randHex(t, 6)
	okName := "t5inv_" + token // válido: si alguna petición se colara, se borra igual
	cleanupContaining(t, db, token)

	// Conteos acotados a las filas que llevan el token de ESTA prueba (todos los
	// usuarios válidos de la tabla lo contienen): una escritura ajena durante la
	// ejecución (otro paquete de pruebas, el e2e) no puede volverla inestable.
	accountsBefore, auditBefore := countTokenRows(t, db, token)

	big := strings.Repeat("a", 5000)
	validObj := registerBody(t, okName, "contraseña valida")
	type tc struct {
		name    string
		body    string
		chunked bool
		code    int
		want    string
	}
	const (
		badUser = `{"error":"invalid_username"}`
		badPw   = `{"error":"invalid_password"}`
		badReq  = `{"error":"bad_request"}`
		tooBig  = `{"error":"payload_too_large"}`
	)
	cases := []tc{
		{"contraseña de 7", registerBody(t, okName, "1234567"), false, 400, badPw},
		{"contraseña vacía", registerBody(t, okName, ""), false, 400, badPw},
		{"contraseña de 129", registerBody(t, okName, strings.Repeat("p", 129)), false, 400, badPw},
		{"contraseña de 7 ñ (14 bytes)", registerBody(t, okName, strings.Repeat("ñ", 7)), false, 400, badPw},
		{"contraseña de 129 ñ", registerBody(t, okName, strings.Repeat("ñ", 129)), false, 400, badPw},
		{"sin campo password", `{"username":"` + okName + `"}`, false, 400, badPw},
		{"usuario corto", registerBody(t, "ab", "contraseña valida"), false, 400, badUser},
		{"usuario vacío", registerBody(t, "", "contraseña valida"), false, 400, badUser},
		{"sin campo username", `{"password":"contraseña valida"}`, false, 400, badUser},
		{"usuario Unicode", registerBody(t, "ñandú_"+token, "contraseña valida"), false, 400, badUser},
		{"usuario signo Kelvin", registerBody(t, "K"+okName, "contraseña valida"), false, 400, badUser},
		{"usuario s larga", registerBody(t, "ſ"+okName, "contraseña valida"), false, 400, badUser},
		{"usuario con espacio final", registerBody(t, okName+" ", "contraseña valida"), false, 400, badUser},
		{"usuario de 33", registerBody(t, strings.Repeat("a", 33), "contraseña valida"), false, 400, badUser},
		{"usuario y contraseña inválidos: gana usuario", registerBody(t, "a", "x"), false, 400, badUser},
		{"JSON malformado", `{"username":`, false, 400, badReq},
		{"JSON roto", `{username: "x"}`, false, 400, badReq},
		{"cuerpo vacío", ``, false, 400, badReq},
		{"null", `null`, false, 400, badReq},
		{"array", `[]`, false, 400, badReq},
		{"cadena", `"hola"`, false, 400, badReq},
		{"tipo erróneo", `{"username":123,"password":"contraseña valida"}`, false, 400, badReq},
		{"campo desconocido", `{"username":"` + okName + `","password":"contraseña valida","email":"a@b.c"}`, false, 400, badReq},
		{"basura detrás", validObj + `basura`, false, 400, badReq},
		{"dos objetos", validObj + validObj, false, 400, badReq},
		{"objeto y coma", validObj + `,`, false, 400, badReq},
		{"> 4 KiB con Content-Length", `{"username":"` + big + `","password":"x"}`, false, 413, tooBig},
		{"> 4 KiB chunked (JSON abierto)", `{"username":"` + big + `","password":"x"}`, true, 413, tooBig},
		// Objeto válido y completo, seguido de relleno hasta pasar de 4 KiB: el
		// relleno se lee al comprobar que no hay datos detrás, y debe dar 413, no 201.
		{"> 4 KiB chunked (objeto válido + relleno)", validObj + strings.Repeat(" ", 5000), true, 413, tooBig},
		{"> 4 KiB chunked (objeto válido + basura)", validObj + big, true, 413, tooBig},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			var rec *httptest.ResponseRecorder
			if c.chunked {
				rec = postRegisterChunked(t, h, c.body)
			} else {
				rec = postRegister(t, h, c.body)
			}
			assertJSON(t, rec, c.code, c.want)
		})
	}

	// La misma ruta servida por HTTP real, con un cuerpo de longitud desconocida
	// (el cliente lo envía con Transfer-Encoding: chunked).
	t.Run("> 4 KiB chunked por HTTP real", func(t *testing.T) {
		srv := httptest.NewServer(h)
		defer srv.Close()
		req, err := http.NewRequest(http.MethodPost, srv.URL+"/v1/register",
			io.MultiReader(strings.NewReader(validObj), strings.NewReader(strings.Repeat(" ", 10000))))
		if err != nil {
			t.Fatal(err)
		}
		req.Header.Set("Content-Type", "application/json")
		resp, err := srv.Client().Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer resp.Body.Close()
		b, _ := io.ReadAll(resp.Body)
		if resp.StatusCode != http.StatusRequestEntityTooLarge || string(b) != tooBig {
			t.Fatalf("HTTP real chunked: %d %q, se esperaba 413 %s", resp.StatusCode, b, tooBig)
		}
	})

	if n := st.calls.Load(); n != 0 {
		t.Fatalf("las peticiones inválidas hicieron %d llamadas al store; se esperaban 0", n)
	}
	accountsAfter, auditAfter := countTokenRows(t, db, token)
	if accountsAfter != accountsBefore {
		t.Fatalf("accounts con el token: %d filas antes, %d después", accountsBefore, accountsAfter)
	}
	if auditAfter != auditBefore {
		t.Fatalf("audit_log con el token: %d filas antes, %d después", auditBefore, auditAfter)
	}
}

// El conteo acotado de TestRegisterInvalidInputs ignora las filas ajenas (otra cuenta
// creada a la vez no lo mueve) y sí ve las que llevan el token (en el usuario, en el
// actor o en el payload de auditoría), sin distinguir mayúsculas.
func TestRegisterInvalidInputsScopedCounts(t *testing.T) {
	_, db := realDB(t)
	ctx := context.Background()
	token := randHex(t, 6)
	other := randHex(t, 6)
	cleanupContaining(t, db, token)
	cleanupContaining(t, db, other)
	a0, l0 := countTokenRows(t, db, token)
	if a0 != 0 || l0 != 0 {
		t.Fatalf("token nuevo con filas previas: %d cuentas, %d auditoría", a0, l0)
	}
	// Escrituras ajenas: no cuentan.
	if _, err := db.Exec(ctx, `insert into accounts (username, password_hash) values ($1, 'x')`, "ajena_"+other); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(ctx, `insert into audit_log (actor, event_type) values ($1, 'register')`, "ajena_"+other); err != nil {
		t.Fatal(err)
	}
	if a, l := countTokenRows(t, db, token); a != 0 || l != 0 {
		t.Fatalf("filas ajenas contadas: %d cuentas, %d auditoría", a, l)
	}
	// Filas con el token: sí cuentan (usuario en mayúsculas; actor; payload).
	if _, err := db.Exec(ctx, `insert into accounts (username, password_hash) values ($1, 'x')`, "PROPIA_"+strings.ToUpper(token)); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(ctx, `insert into audit_log (actor, event_type) values ($1, 'register')`, "propia_"+token); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(ctx, `insert into audit_log (actor, event_type, payload) values ('invalid', 'login_fail', jsonb_build_object('u', $1::text))`, "x_"+token); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		_, _ = db.Exec(context.Background(), `delete from audit_log where strpos(payload::text, $1) > 0`, token)
	})
	if a, l := countTokenRows(t, db, token); a != 1 || l != 2 {
		t.Fatalf("filas con el token: %d cuentas, %d auditoría; se esperaban 1 y 2", a, l)
	}
}

// Review Focus 1: el mismo usuario registrado a la vez desde 20 goroutines →
// exactamente un 201 y diecinueve 409; nunca 5xx. Usa el hasher real (argon2id
// 64 MiB): el semáforo del servidor limita los hashes simultáneos.
func TestRegisterConcurrentSameUsername(t *testing.T) {
	st, db := realDB(t)
	h := newTestServer(st)
	// La prueba trata de 201/409, no del plazo de la cola: 20 hashes reales con
	// cupo de 4 pueden tardar más de los 3 s de producción en una VM cargada
	// (daba 503 intermitentes). El plazo de espera lo prueba
	// TestRegisterArgonWaitTimeout.
	h.argonWait = 60 * time.Second
	name := "t5conc_" + randHex(t, 6)
	cleanupUser(t, db, name)

	const n = 20
	codes := make([]int, n)
	bodies := make([]string, n)
	start := make(chan struct{})
	var wg sync.WaitGroup
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			// Mayúsculas distintas en cada goroutine: todas son la misma cuenta.
			u := name
			if i%2 == 1 {
				u = strings.ToUpper(name)
			}
			body := registerBody(t, u, "contraseña concurrente")
			<-start
			req := httptest.NewRequest(http.MethodPost, "/v1/register", strings.NewReader(body))
			req.Header.Set("Content-Type", "application/json")
			rec := httptest.NewRecorder()
			h.ServeHTTP(rec, req)
			codes[i], bodies[i] = rec.Code, rec.Body.String()
		}(i)
	}
	close(start)
	wg.Wait()

	created, conflict := 0, 0
	for i, c := range codes {
		switch {
		case c == http.StatusCreated:
			created++
		case c == http.StatusConflict && bodies[i] == `{"error":"username_taken"}`:
			conflict++
		default:
			t.Errorf("goroutine %d: %d %q", i, c, bodies[i])
		}
	}
	if created != 1 || conflict != n-1 {
		t.Fatalf("201=%d 409=%d; se esperaba exactamente 1 y %d (códigos %v)", created, conflict, n-1, codes)
	}
	var rows int
	if err := db.QueryRow(context.Background(), `select count(*) from accounts where lower(username) = $1`, name).Scan(&rows); err != nil {
		t.Fatal(err)
	}
	if rows != 1 {
		t.Fatalf("%d filas para %q, se esperaba 1", rows, name)
	}
}

func TestRegisterAuditAndNoPlaintext(t *testing.T) {
	st, db := realDB(t)
	h := newTestServer(st)
	name := "t5aud_" + randHex(t, 6)
	cleanupUser(t, db, name)
	password := "Clave-" + randHex(t, 12) // distintiva: no puede aparecer por casualidad

	id := accountID(t, postRegister(t, h, registerBody(t, name, password)))
	ctx := context.Background()

	// Fila de auditoría `register` con actor = usuario normalizado y el id de la cuenta.
	var auditRows int
	err := db.QueryRow(ctx, `select count(*) from audit_log where actor = $1 and event_type = 'register' and payload->>'account_id' = $2 and world_id is null`, name, id).Scan(&auditRows)
	if err != nil {
		t.Fatal(err)
	}
	if auditRows != 1 {
		t.Fatalf("filas audit_log register para %q = %d, se esperaba 1", name, auditRows)
	}

	// Ninguna columna (toda la fila como JSON) contiene la contraseña.
	var accRow, hash string
	if err := db.QueryRow(ctx, `select row_to_json(a)::text, a.password_hash from accounts a where a.id = $1`, id).Scan(&accRow, &hash); err != nil {
		t.Fatal(err)
	}
	rows, err := db.Query(ctx, `select row_to_json(l)::text from audit_log l where lower(l.actor) = $1`, name)
	if err != nil {
		t.Fatal(err)
	}
	all := []string{accRow}
	for rows.Next() {
		var s string
		if err := rows.Scan(&s); err != nil {
			t.Fatal(err)
		}
		all = append(all, s)
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		t.Fatal(err)
	}
	secret := password[len("Clave-"):]
	for _, row := range all {
		for _, needle := range []string{password, secret, strings.ToLower(password)} {
			if strings.Contains(strings.ToLower(row), strings.ToLower(needle)) {
				t.Fatalf("una fila contiene la contraseña en claro: %s", row)
			}
		}
	}
	if !strings.HasPrefix(hash, "$argon2id$v=19$m=65536,t=1,p=4$") {
		t.Fatalf("password_hash = %q, se esperaba argon2id PHC", hash)
	}
	if ok, err := auth.VerifyPassword(password, hash); err != nil || !ok {
		t.Fatalf("el hash no verifica: %v %v", ok, err)
	}
}

// --- pruebas con doble (sin base de datos) --------------------------------

// Ninguna línea de registro contiene la contraseña, en ningún camino: éxito,
// fallo de auditoría, fallo del store, fallo del hasher, duplicado, inválida.
func TestRegisterNeverLogsPassword(t *testing.T) {
	logs := captureLogs(t)
	pw := "NoMeLogees-" + randHex(t, 8)

	scenarios := []struct {
		name     string
		st       *fakeStore
		hashErr  error
		password string
		code     int
	}{
		{"éxito", &fakeStore{}, nil, pw, 201},
		{"fallo de auditoría", &fakeStore{auditErr: errors.New("audit caído")}, nil, pw, 201},
		{"store caído", &fakeStore{createErr: errors.New("conexión rechazada")}, nil, pw, 503},
		{"duplicado", &fakeStore{createErr: store.ErrUsernameTaken}, nil, pw, 409},
		{"hasher falla", &fakeStore{}, errors.New("sin entropía"), pw, 500},
		{"contraseña demasiado larga", &fakeStore{}, nil, pw + strings.Repeat("x", 130), 400},
	}
	for _, sc := range scenarios {
		t.Run(sc.name, func(t *testing.T) {
			s := newTestServer(sc.st)
			if sc.hashErr != nil {
				s.hashPassword = func(string) (string, error) { return "", sc.hashErr }
			}
			rec := postRegister(t, s, registerBody(t, "logtest_user", sc.password))
			if rec.Code != sc.code {
				t.Fatalf("código = %d, se esperaba %d (%q)", rec.Code, sc.code, rec.Body.String())
			}
			if strings.Contains(rec.Body.String(), pw) {
				t.Fatalf("la respuesta contiene la contraseña: %q", rec.Body.String())
			}
		})
	}
	out := logs.String()
	if out == "" {
		t.Fatal("no se capturó ningún registro: la prueba no comprobaría nada")
	}
	if strings.Contains(out, pw) || strings.Contains(out, pw[len("NoMeLogees-"):]) {
		t.Fatalf("la contraseña aparece en los registros:\n%s", out)
	}
}

// Política: si la auditoría falla, la cuenta YA está creada → 201 igualmente, y
// el fallo se registra (sin secretos).
func TestRegisterAuditFailureStillCreated(t *testing.T) {
	logs := captureLogs(t)
	st := &fakeStore{auditErr: errors.New("audit_log no disponible")}
	h := newTestServer(st)
	rec := postRegister(t, h, registerBody(t, "AudFail_1", "contraseña valida"))
	if id := accountID(t, rec); id != fakeAccountID {
		t.Fatalf("account_id = %q", id)
	}
	if len(st.audits) != 1 || st.audits[0].actor != "audfail_1" || st.audits[0].event != "register" {
		t.Fatalf("auditoría recibida: %+v", st.audits)
	}
	if got := st.audits[0].payload; len(got) != 1 || got["account_id"] != fakeAccountID {
		t.Fatalf("payload de auditoría = %v, se esperaba solo account_id", got)
	}
	if !strings.Contains(logs.String(), "register") || !strings.Contains(logs.String(), "level=WARN") {
		t.Fatalf("el fallo de auditoría no se registró:\n%s", logs.String())
	}
}

// El handler pasa al store el usuario normalizado y un hash del hasher inyectado
// (nunca la contraseña).
func TestRegisterUsesInjectedHasher(t *testing.T) {
	st := &fakeStore{}
	s := newTestServer(st)
	var calls atomic.Int64
	s.hashPassword = func(pw string) (string, error) {
		calls.Add(1)
		return "$argon2id$hash-de-prueba", nil
	}
	accountID(t, postRegister(t, s, registerBody(t, "MiUsuario", "contraseña valida")))
	if calls.Load() != 1 {
		t.Fatalf("hasher llamado %d veces", calls.Load())
	}
	if len(st.creates) != 1 || st.creates[0] != "miusuario" || st.hashes[0] != "$argon2id$hash-de-prueba" {
		t.Fatalf("CreateAccount recibió %v / %v", st.creates, st.hashes)
	}
}

// Un error genérico del store (PostgreSQL caído) → 503 unavailable, sin detalles.
func TestRegisterStoreErrorIs503(t *testing.T) {
	st := &fakeStore{createErr: errors.New("dial tcp 10.0.0.1:5432: connection refused")}
	rec := postRegister(t, newTestServer(st), registerBody(t, "usuario_x", "contraseña valida"))
	assertJSON(t, rec, http.StatusServiceUnavailable, `{"error":"unavailable"}`)
}

// Solo POST: otros métodos sobre /v1/register → 404 JSON (como el resto de rutas).
func TestRegisterWrongMethod(t *testing.T) {
	h := newTestServer(&fakeStore{})
	rec := do(t, h, http.MethodGet, "/v1/register", nil)
	assertJSON(t, rec, http.StatusNotFound, `{"error":"not_found"}`)
}

// La espera por el semáforo tiene su propio límite: con el único hueco ocupado,
// la 2.ª petición recibe 503 al vencer argonWait SIN llamar al hasher ni al
// store; al liberar la 1.ª, esta termina con 201. Plazos acotados: la prueba
// no puede colgar make test.
func TestRegisterArgonWaitTimeout(t *testing.T) {
	st := &fakeStore{}
	s := newTestServer(st)
	s.argonSem = make(chan struct{}, 1)
	s.argonWait = 50 * time.Millisecond

	var hashCalls atomic.Int64
	unblock := make(chan struct{})
	var unblockOnce sync.Once
	release := func() { unblockOnce.Do(func() { close(unblock) }) }
	t.Cleanup(release) // si la prueba falla a medias, no deja goroutines bloqueadas
	s.hashPassword = func(pw string) (string, error) {
		hashCalls.Add(1)
		<-unblock
		return "$argon2id$bloqueante", nil
	}

	first := make(chan *httptest.ResponseRecorder, 1)
	go func() { first <- postRegister(t, s, registerBody(t, "primero_1", "contraseña valida")) }()
	deadline := time.Now().Add(2 * time.Second)
	for hashCalls.Load() != 1 {
		if time.Now().After(deadline) {
			t.Fatal("la 1.ª petición no llegó al hasher en 2 s")
		}
		time.Sleep(time.Millisecond)
	}

	second := make(chan *httptest.ResponseRecorder, 1)
	start := time.Now()
	go func() { second <- postRegister(t, s, registerBody(t, "segundo_1", "contraseña valida")) }()
	var rec *httptest.ResponseRecorder
	select {
	case rec = <-second:
	case <-time.After(2 * time.Second):
		t.Fatal("la 2.ª petición sigue esperando el semáforo tras 2 s: la espera no tiene límite")
	}
	if waited := time.Since(start); waited < s.argonWait {
		t.Fatalf("la 2.ª petición respondió en %v, antes del límite de espera %v", waited, s.argonWait)
	}
	assertJSON(t, rec, http.StatusServiceUnavailable, `{"error":"unavailable"}`)
	if ra := rec.Header().Get("Retry-After"); ra != "1" {
		t.Fatalf("Retry-After = %q, se esperaba \"1\"", ra)
	}
	if n := hashCalls.Load(); n != 1 {
		t.Fatalf("hasher llamado %d veces; la 2.ª petición no debía hashear", n)
	}
	st.mu.Lock()
	creates := len(st.creates)
	st.mu.Unlock()
	if creates != 0 {
		t.Fatalf("CreateAccount llamado %d veces antes de liberar la 1.ª", creates)
	}

	release()
	select {
	case rec = <-first:
	case <-time.After(2 * time.Second):
		t.Fatal("la 1.ª petición no terminó tras liberar el hasher")
	}
	accountID(t, rec)
	if len(st.creates) != 1 || st.creates[0] != "primero_1" {
		t.Fatalf("CreateAccount recibió %v; se esperaba solo primero_1", st.creates)
	}
	if len(s.argonSem) != 0 {
		t.Fatalf("quedan %d huecos del semáforo sin liberar", len(s.argonSem))
	}
}

// Con el contexto ya cancelado (el cliente se fue) y huecos libres, NO se
// hashea ni se toca el store. Se repite: sin la comprobación tras adquirir, el
// select de Go elegiría al azar entre el hueco libre y ctx.Done().
func TestRegisterCanceledContextDoesNotHash(t *testing.T) {
	st := &fakeStore{}
	s := newTestServer(st)
	var hashCalls atomic.Int64
	s.hashPassword = func(pw string) (string, error) {
		hashCalls.Add(1)
		return "$argon2id$x", nil
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	for i := 0; i < 50; i++ {
		req := httptest.NewRequest(http.MethodPost, "/v1/register",
			strings.NewReader(registerBody(t, "cancelado_1", "contraseña valida"))).WithContext(ctx)
		req.Header.Set("Content-Type", "application/json")
		rec := httptest.NewRecorder()
		s.ServeHTTP(rec, req)
		assertJSON(t, rec, http.StatusServiceUnavailable, `{"error":"unavailable"}`)
	}
	if n := hashCalls.Load(); n != 0 {
		t.Fatalf("hasher llamado %d veces con el contexto cancelado", n)
	}
	if len(st.creates) != 0 || len(st.audits) != 0 {
		t.Fatalf("store tocado con el contexto cancelado: %v / %v", st.creates, st.audits)
	}
	if len(s.argonSem) != 0 {
		t.Fatalf("quedan %d huecos del semáforo sin liberar", len(s.argonSem))
	}
}

// El semáforo limita las operaciones argon2 simultáneas a cap(argonSem), aunque
// lleguen muchas más peticiones a la vez.
func TestHashConcurrencyLimited(t *testing.T) {
	st := &fakeStore{}
	s := newTestServer(st)
	limit := cap(s.argonSem)
	if limit < 1 {
		t.Fatalf("cap(argonSem) = %d", limit)
	}
	var cur, peak atomic.Int64
	s.hashPassword = func(pw string) (string, error) {
		n := cur.Add(1)
		for {
			p := peak.Load()
			if n <= p || peak.CompareAndSwap(p, n) {
				break
			}
		}
		time.Sleep(20 * time.Millisecond)
		cur.Add(-1)
		return "$argon2id$x", nil
	}
	total := limit*3 + 2
	var wg sync.WaitGroup
	start := make(chan struct{})
	for i := 0; i < total; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			rec := postRegister(t, s, registerBody(t, "limite_user", "contraseña valida"))
			if rec.Code != http.StatusCreated {
				t.Errorf("código %d", rec.Code)
			}
		}(i)
	}
	close(start)
	wg.Wait()
	if p := peak.Load(); p > int64(limit) {
		t.Fatalf("pico de hashes simultáneos = %d, límite %d", p, limit)
	}
}
