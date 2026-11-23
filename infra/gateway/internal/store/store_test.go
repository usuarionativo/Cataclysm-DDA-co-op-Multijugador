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

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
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
//
// DOS conexiones (I3, Ruling 3), ambas a la base de PRUEBAS cdda_test:
//   - testStore: el sistema bajo prueba, con DATABASE_URL = rol cdda_gateway (el
//     mismo con el que corre el gateway): si el código necesitara un privilegio
//     que el rol no tiene, la prueba falla;
//   - fixtures: TEST_FIXTURE_DATABASE_URL = propietario de cdda_test, SOLO para
//     preparar y comprobar (crear/borrar mundos y cuentas, marcar baneos, leer
//     audit_log, que el gateway puede escribir pero no leer).

var (
	fixtureOnce sync.Once
	fixturePool *pgxpool.Pool
	fixtureErr  error
)

// fixtures devuelve la conexión de fixtures (compartida por todo el paquete; se
// cierra al terminar el proceso). Se omite la prueba si no hay base (como
// testStore); si hay DATABASE_URL pero falta TEST_FIXTURE_DATABASE_URL, o esta
// no apunta a una base *_test, falla (nunca se usa el propietario sobre la base
// de desarrollo).
func fixtures(t *testing.T) *pgxpool.Pool {
	t.Helper()
	if os.Getenv("DATABASE_URL") == "" {
		t.Skip("DATABASE_URL no definida: se omite la prueba contra PostgreSQL")
	}
	fixtureOnce.Do(func() { fixturePool, fixtureErr = openFixtures() })
	if fixtureErr != nil {
		t.Fatal(fixtureErr)
	}
	return fixturePool
}

func openFixtures() (*pgxpool.Pool, error) {
	url := os.Getenv("TEST_FIXTURE_DATABASE_URL")
	if url == "" {
		return nil, errors.New("TEST_FIXTURE_DATABASE_URL no definida (la define el servicio gateway-test de compose): sin ella no hay conexión de fixtures")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	cfg, err := pgxpool.ParseConfig(url)
	if err != nil {
		return nil, errors.New("TEST_FIXTURE_DATABASE_URL no es una URL de PostgreSQL válida")
	}
	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		return nil, errors.New("no se pudo crear el pool de fixtures")
	}
	var db string
	if err := pool.QueryRow(ctx, `select current_database()`).Scan(&db); err != nil {
		pool.Close()
		return nil, errors.New("la conexión de fixtures no responde")
	}
	if !strings.HasSuffix(db, "_test") {
		pool.Close()
		return nil, errors.New("TEST_FIXTURE_DATABASE_URL apunta a la base " + db + ": solo se admite una base *_test")
	}
	return pool, nil
}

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
// La borra la conexión de fixtures (el gateway no puede borrar cuentas ni auditoría).
func cleanupAccount(t *testing.T, _ *Store, username string) {
	t.Helper()
	fx := fixtures(t)
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := fx.Exec(ctx, `delete from audit_log where lower(actor) = lower($1)`, username); err != nil {
			t.Errorf("limpieza audit_log: %v", err)
		}
		if _, err := fx.Exec(ctx, `delete from accounts where lower(username) = lower($1)`, username); err != nil {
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
	rows, err := fixtures(t).Query(ctx, `select event_type, payload::text, world_id is null from audit_log where actor = $1 order by id`, actor)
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

// --- Sesiones (Task 6). PostgreSQL real; la cuenta se borra en t.Cleanup y
// sus sesiones caen con ella (on delete cascade).

func sessionAccount(t *testing.T, st *Store, prefix string) string {
	t.Helper()
	name := uniqueName(t, prefix)
	cleanupAccount(t, st, name)
	id, err := st.CreateAccount(context.Background(), name, fakePHC)
	if err != nil {
		t.Fatalf("CreateAccount: %v", err)
	}
	return id
}

func randHash(t *testing.T) [32]byte {
	t.Helper()
	var h [32]byte
	if _, err := rand.Read(h[:]); err != nil {
		t.Fatal(err)
	}
	return h
}

var sessNow = time.Date(2026, 11, 22, 12, 0, 0, 0, time.UTC)

func TestCreateSessionAndLookup(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "ss6_")
	h := randHash(t)
	exp := sessNow.Add(7 * 24 * time.Hour)

	id, err := st.CreateSession(ctx, acc, h, exp, "10.1.2.3", "curl/8")
	if err != nil {
		t.Fatalf("CreateSession: %v", err)
	}
	s, err := st.SessionByHash(ctx, h)
	if err != nil {
		t.Fatalf("SessionByHash: %v", err)
	}
	if s.ID != id || s.AccountID != acc || s.Revoked || !s.ExpiresAt.Equal(exp) || s.AccountBanned || !strings.HasPrefix(s.Username, "ss6_") {
		t.Fatalf("sesión leída inesperada: %+v", s)
	}
	var raw []byte
	var ip, ua string
	if err := fixtures(t).QueryRow(ctx, `select token_hash, ip, user_agent from sessions where id = $1`, id).Scan(&raw, &ip, &ua); err != nil {
		t.Fatal(err)
	}
	if len(raw) != 32 || string(raw) != string(h[:]) || ip != "10.1.2.3" || ua != "curl/8" {
		t.Fatalf("fila guardada: hash %x (%d bytes), ip %q, ua %q", raw, len(raw), ip, ua)
	}
	if _, err := st.SessionByHash(ctx, randHash(t)); !errors.Is(err, ErrNotFound) {
		t.Fatalf("hash desconocido: err = %v, se esperaba ErrNotFound", err)
	}
}

// La caducidad la decide el llamador con su reloj: el store devuelve la fila
// tal cual, también si expires_at ya pasó.
func TestSessionExpiryIsReturned(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sx6_")
	h := randHash(t)
	past := sessNow.Add(-time.Hour)
	if _, err := st.CreateSession(ctx, acc, h, past, "", ""); err != nil {
		t.Fatal(err)
	}
	s, err := st.SessionByHash(ctx, h)
	if err != nil {
		t.Fatal(err)
	}
	if !s.ExpiresAt.Equal(past) {
		t.Fatalf("expires_at = %v, se esperaba %v", s.ExpiresAt, past)
	}
	// ip/ua vacíos se guardan como NULL.
	var ipNull, uaNull bool
	if err := fixtures(t).QueryRow(ctx, `select ip is null, user_agent is null from sessions where id = $1`, s.ID).Scan(&ipNull, &uaNull); err != nil {
		t.Fatal(err)
	}
	if !ipNull || !uaNull {
		t.Fatalf("ip/ua vacíos no son NULL: %v %v", ipNull, uaNull)
	}
}

func TestDuplicateSessionHashRejected(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sd6_")
	h := randHash(t)
	if _, err := st.CreateSession(ctx, acc, h, sessNow, "", ""); err != nil {
		t.Fatal(err)
	}
	if _, err := st.CreateSession(ctx, acc, h, sessNow, "", ""); err == nil {
		t.Fatal("dos sesiones con el mismo token_hash")
	}
}

func TestRevokeSession(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sr6_")
	h := randHash(t)
	id, err := st.CreateSession(ctx, acc, h, sessNow, "", "")
	if err != nil {
		t.Fatal(err)
	}
	if err := st.RevokeSession(ctx, id, acc); err != nil {
		t.Fatalf("primera revocación: %v; se esperaba nil", err)
	}
	if err := st.RevokeSession(ctx, id, acc); !errors.Is(err, ErrNotFound) {
		t.Fatalf("segunda revocación: %v; se esperaba ErrNotFound (ya revocada)", err)
	}
	s, err := st.SessionByHash(ctx, h)
	if err != nil || !s.Revoked {
		t.Fatalf("sesión tras revocar: %+v, %v", s, err)
	}
	// Un uuid inexistente: ErrNotFound, no revoca nada.
	if err := st.RevokeSession(ctx, "00000000-0000-4000-8000-00000000dead", acc); !errors.Is(err, ErrNotFound) {
		t.Fatalf("uuid inexistente: %v; se esperaba ErrNotFound", err)
	}
}

// La propiedad la impone el SQL (`where id = $1 and account_id = $2`), no solo el
// código Go del logout: la cuenta B no puede revocar la sesión de A aunque conozca su
// id, y recibe EXACTAMENTE el mismo error que con un id inexistente (sin oráculo).
// La sesión de A sigue viva; A sí puede revocarla.
func TestRevokeSessionRequiresOwner(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	accA := sessionAccount(t, st, "sra_")
	accB := sessionAccount(t, st, "srb_")
	hA := randHash(t)
	idA, err := st.CreateSession(ctx, accA, hA, sessNow.Add(time.Hour), "", "")
	if err != nil {
		t.Fatal(err)
	}
	errB := st.RevokeSession(ctx, idA, accB)
	errUnknown := st.RevokeSession(ctx, "00000000-0000-4000-8000-00000000beef", accB)
	if !errors.Is(errB, ErrNotFound) || !errors.Is(errUnknown, ErrNotFound) || errB.Error() != errUnknown.Error() {
		t.Fatalf("B revoca la sesión de A: err = %v; id inexistente: err = %v; se esperaba el mismo ErrNotFound", errB, errUnknown)
	}
	if s, err := st.SessionByHash(ctx, hA); err != nil || s.Revoked {
		t.Fatalf("la cuenta B revocó la sesión de A: %+v, %v", s, err)
	}
	if err := st.RevokeSession(ctx, idA, accA); err != nil {
		t.Fatalf("A revoca su propia sesión: %v", err)
	}
	if s, err := st.SessionByHash(ctx, hA); err != nil || !s.Revoked {
		t.Fatalf("A no pudo revocar su sesión: %+v, %v", s, err)
	}
}

// PurgeExpiredSessions borra SOLO las sesiones con expires_at < now (estricto), por el
// rol restringido. Las revocadas aún no caducadas se conservan (las necesita la
// detección de reuso del refresh hasta que caducan); expires_at == now se conserva.
// Para no tocar las sesiones de otras pruebas que corren a la vez contra cdda_test, el
// "ahora" inyectado es una fecha del año 2001 que ninguna otra prueba usa: con él, la
// purga solo puede alcanzar las filas de esta prueba (el recuento lo confirma).
func TestPurgeExpiredSessions(t *testing.T) {
	st := testStore(t)
	fx := fixtures(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sp_")
	now := time.Date(2001, 3, 4, 5, 6, 7, 0, time.UTC)
	type row struct {
		name    string
		expires time.Time
		revoked bool
		kept    bool
	}
	rows := []row{
		{"caducada", now.Add(-time.Hour), false, false},
		{"viva", now.Add(time.Hour), false, true},
		{"revocada sin caducar", now.Add(time.Hour), true, true},
		{"caducada y revocada", now.Add(-time.Second), true, false},
		{"límite expires_at == now", now, false, true},
		{"un microsegundo antes", now.Add(-time.Microsecond), false, false},
	}
	ids := make([]string, len(rows))
	for i, r := range rows {
		h := randHash(t)
		if err := fx.QueryRow(ctx,
			`insert into sessions (account_id, token_hash, expires_at, revoked) values ($1, $2, $3, $4) returning id::text`,
			acc, h[:], r.expires, r.revoked).Scan(&ids[i]); err != nil {
			t.Fatalf("fixture %s: %v", r.name, err)
		}
	}
	n, err := st.PurgeExpiredSessions(ctx, now)
	if err != nil {
		t.Fatalf("PurgeExpiredSessions: %v", err)
	}
	if n != 3 {
		t.Fatalf("PurgeExpiredSessions borró %d filas; se esperaban 3", n)
	}
	for i, r := range rows {
		var exists bool
		if err := fx.QueryRow(ctx, `select exists (select 1 from sessions where id = $1)`, ids[i]).Scan(&exists); err != nil {
			t.Fatal(err)
		}
		if exists != r.kept {
			t.Errorf("%s: existe = %v; se esperaba %v", r.name, exists, r.kept)
		}
	}
	// Segunda pasada con el mismo reloj: nada más que borrar.
	if n, err := st.PurgeExpiredSessions(ctx, now); err != nil || n != 0 {
		t.Fatalf("segunda purga = %d, %v; se esperaba 0", n, err)
	}
}

func TestRevokeAllSessions(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sa6_")
	other := sessionAccount(t, st, "so6_")
	var hashes [][32]byte
	for i := 0; i < 3; i++ {
		h := randHash(t)
		hashes = append(hashes, h)
		if _, err := st.CreateSession(ctx, acc, h, sessNow, "", ""); err != nil {
			t.Fatal(err)
		}
	}
	oh := randHash(t)
	if _, err := st.CreateSession(ctx, other, oh, sessNow, "", ""); err != nil {
		t.Fatal(err)
	}
	n, err := st.RevokeAllSessions(ctx, acc)
	if err != nil || n != 3 {
		t.Fatalf("RevokeAllSessions = %d, %v; se esperaban 3", n, err)
	}
	for _, h := range hashes {
		if s, err := st.SessionByHash(ctx, h); err != nil || !s.Revoked {
			t.Fatalf("sesión no revocada: %+v, %v", s, err)
		}
	}
	if s, err := st.SessionByHash(ctx, oh); err != nil || s.Revoked {
		t.Fatalf("se revocó la sesión de OTRA cuenta: %+v, %v", s, err)
	}
	if n, err := st.RevokeAllSessions(ctx, acc); err != nil || n != 0 {
		t.Fatalf("segunda RevokeAllSessions = %d, %v; se esperaba 0", n, err)
	}
}

func TestRotateSession(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sw6_")
	oldH, newH := randHash(t), randHash(t)
	oldID, err := st.CreateSession(ctx, acc, oldH, sessNow, "", "")
	if err != nil {
		t.Fatal(err)
	}
	newID, err := st.RotateSession(ctx, oldID, acc, newH, sessNow.Add(time.Hour), "1.2.3.4", "ua")
	if err != nil || newID == "" || newID == oldID {
		t.Fatalf("RotateSession = %q, %v", newID, err)
	}
	if s, _ := st.SessionByHash(ctx, oldH); !s.Revoked {
		t.Fatal("la sesión vieja no quedó revocada")
	}
	if s, err := st.SessionByHash(ctx, newH); err != nil || s.Revoked || s.ID != newID {
		t.Fatalf("sesión nueva: %+v, %v", s, err)
	}
	// Rotar otra vez la vieja (ya revocada) → ErrSessionRevoked y NO se crea nada.
	h3 := randHash(t)
	if _, err := st.RotateSession(ctx, oldID, acc, h3, sessNow, "", ""); !errors.Is(err, ErrSessionRevoked) {
		t.Fatalf("rotar una revocada: err = %v, se esperaba ErrSessionRevoked", err)
	}
	if _, err := st.SessionByHash(ctx, h3); !errors.Is(err, ErrNotFound) {
		t.Fatalf("se creó una sesión al rotar una revocada: %v", err)
	}
}

// 10 rotaciones simultáneas de la misma sesión: exactamente una gana; las
// demás reciben ErrSessionRevoked y no crean sesión.
func TestRotateSessionConcurrent(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sc6_")
	oldID, err := st.CreateSession(ctx, acc, randHash(t), sessNow, "", "")
	if err != nil {
		t.Fatal(err)
	}
	const n = 10
	var wg sync.WaitGroup
	start := make(chan struct{})
	errs := make([]error, n)
	hs := make([][32]byte, n)
	for i := range hs {
		hs[i] = randHash(t)
	}
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			_, errs[i] = st.RotateSession(ctx, oldID, acc, hs[i], sessNow, "", "")
		}(i)
	}
	close(start)
	wg.Wait()
	won, lost := 0, 0
	for _, err := range errs {
		switch {
		case err == nil:
			won++
		case errors.Is(err, ErrSessionRevoked):
			lost++
		default:
			t.Errorf("error inesperado: %v", err)
		}
	}
	var live int
	if err := fixtures(t).QueryRow(ctx, `select count(*) from sessions where account_id = $1 and not revoked`, acc).Scan(&live); err != nil {
		t.Fatal(err)
	}
	if won != 1 || lost != n-1 || live != 1 {
		t.Fatalf("ganadas=%d perdidas=%d vivas=%d; se esperaba 1, %d, 1", won, lost, live, n-1)
	}
}

func TestTouchLastLogin(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	name := uniqueName(t, "tl6_")
	cleanupAccount(t, st, name)
	id, err := st.CreateAccount(ctx, name, fakePHC)
	if err != nil {
		t.Fatal(err)
	}
	at := sessNow.Add(3 * time.Minute)
	if err := st.TouchLastLogin(ctx, id, at); err != nil {
		t.Fatalf("TouchLastLogin: %v", err)
	}
	acc, err := st.AccountByUsername(ctx, name)
	if err != nil {
		t.Fatal(err)
	}
	if acc.LastLogin == nil || !acc.LastLogin.Equal(at) {
		t.Fatalf("last_login = %v, se esperaba %v", acc.LastLogin, at)
	}
}

// SessionByHash refleja el baneo de la cuenta (lo usa /v1/refresh).
func TestSessionByHashReportsBanned(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	acc := sessionAccount(t, st, "sb6_")
	h := randHash(t)
	if _, err := st.CreateSession(ctx, acc, h, sessNow, "", ""); err != nil {
		t.Fatal(err)
	}
	if _, err := fixtures(t).Exec(ctx, `update accounts set banned = true where id = $1`, acc); err != nil {
		t.Fatal(err)
	}
	s, err := st.SessionByHash(ctx, h)
	if err != nil || !s.AccountBanned {
		t.Fatalf("sesión de cuenta baneada: %+v, %v", s, err)
	}
}

// --- Mundos (I3, Task 1): ListWorlds ordena por slug en orden de BYTES (collate "C"):
// "…-a-c" antes que "…-ab", porque '-' (0x2d) < 'b' (0x62). Esta prueba usa la tabla
// real; en la imagen postgres:16-alpine (musl) en_US.utf8 ya compara por bytes, así que
// por sí sola NO detecta la falta de collate "C" (con glibc sí cambiaría el orden). Eso
// lo fija TestListWorldsByteOrderIgnoresColumnCollation con una intercalación ICU.
func TestListWorldsByteOrder(t *testing.T) {
	st := testStore(t)
	ctx := context.Background()
	var b [6]byte
	if _, err := rand.Read(b[:]); err != nil {
		t.Fatal(err)
	}
	prefix := "st-" + hex.EncodeToString(b[:]) + "-" // cumple ^[a-z0-9-]{1,64}$ (CHECK de 000003)
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		// prefijo literal (starts_with, sin comodines de LIKE)
		if _, err := fixtures(t).Exec(ctx, `delete from worlds where starts_with(slug, $1)`, prefix); err != nil {
			t.Errorf("limpieza worlds: %v", err)
		}
	})
	// se insertan en el orden contrario al esperado
	for _, s := range []string{prefix + "ab", prefix + "a-c"} {
		if _, err := fixtures(t).Exec(ctx,
			`insert into worlds (slug, name, engine_address) values ($1, $1, '10.0.0.9:7009')`, s); err != nil {
			t.Fatalf("crear mundo %s: %v", s, err)
		}
	}
	ws, err := st.ListWorlds(ctx)
	if err != nil {
		t.Fatalf("ListWorlds: %v", err)
	}
	var got []string
	for _, w := range ws {
		if strings.HasPrefix(w.Slug, prefix) {
			got = append(got, w.Slug)
		}
	}
	want := []string{prefix + "a-c", prefix + "ab"}
	if len(got) != 2 || got[0] != want[0] || got[1] != want[1] {
		t.Fatalf("orden = %v, se esperaba %v (orden de bytes)", got, want)
	}
	// y toda la lista está en orden de bytes (el mismo que usa Go al comparar strings)
	for i := 1; i < len(ws); i++ {
		if ws[i-1].Slug >= ws[i].Slug {
			t.Fatalf("lista no ordenada por bytes: %q >= %q", ws[i-1].Slug, ws[i].Slug)
		}
	}
}

// La imagen postgres:16-alpine usa musl, cuyo en_US.utf8 ya compara por bytes: contra
// la tabla real la prueba anterior pasaría también SIN collate "C". Esta prueba fija que
// es la CONSULTA la que impone el orden de bytes, sea cual sea la intercalación de la
// columna. La conexión de FIXTURES (propietario) crea un esquema de usar y tirar con una
// tabla `worlds` cuyo slug usa una intercalación ICU que ignora la puntuación (como
// en_US.utf8 de glibc, imagen Debian) y da al rol del gateway solo USAGE en el esquema y
// SELECT en esa tabla. ListWorlds corre por el ROL RESTRINGIDO (DATABASE_URL) con ese
// esquema primero en el search_path, así que `worlds` es la tabla de prueba (el rol no
// tiene TEMP: no puede crear tablas temporales). Sin collate "C" ListWorlds devolvería
// "x-ab" antes que "x-a-c". No toca public.worlds; el esquema se borra al terminar.
func TestListWorldsByteOrderIgnoresColumnCollation(t *testing.T) {
	url := os.Getenv("DATABASE_URL")
	if url == "" {
		t.Skip("DATABASE_URL no definida: se omite la prueba contra PostgreSQL")
	}
	fx := fixtures(t)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	var b [6]byte
	if _, err := rand.Read(b[:]); err != nil {
		t.Fatal(err)
	}
	schema := "icu_" + hex.EncodeToString(b[:])
	sch := pgx.Identifier{schema}.Sanitize()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := fx.Exec(ctx, `drop schema if exists `+sch+` cascade`); err != nil {
			t.Errorf("limpieza del esquema %s: %v", schema, err)
		}
	})
	cfg, err := pgxpool.ParseConfig(url)
	if err != nil {
		t.Fatal("DATABASE_URL inválida")
	}
	cfg.ConnConfig.RuntimeParams["search_path"] = schema
	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		t.Fatal("pool del rol restringido: no se pudo crear")
	}
	t.Cleanup(pool.Close)
	st := &Store{pool: pool}
	var role string
	if err := pool.QueryRow(ctx, `select current_user`).Scan(&role); err != nil {
		t.Fatal(err)
	}
	r := pgx.Identifier{role}.Sanitize()
	for _, q := range []string{
		`create schema ` + sch,
		`create collation ` + sch + `.ignora_puntuacion (provider = icu, locale = 'und-u-ka-shifted')`,
		`create table ` + sch + `.worlds (
			id uuid primary key default gen_random_uuid(), slug text collate ` + sch + `.ignora_puntuacion not null,
			name text not null, engine_address text not null, pvp boolean not null default false,
			max_players int not null default 8, status text not null default 'active')`,
		`insert into ` + sch + `.worlds (slug, name, engine_address) values ('x-ab', 'x', 'h:1'), ('x-a-c', 'x', 'h:1')`,
		`grant usage on schema ` + sch + ` to ` + r,
		`grant select on ` + sch + `.worlds to ` + r,
	} {
		if _, err := fx.Exec(ctx, q); err != nil {
			t.Fatalf("preparar el esquema de prueba: %v", err)
		}
	}
	// control (por el rol restringido): `worlds` es la tabla de prueba y su intercalación
	// ordena "x-ab" primero
	var natural string
	if err := pool.QueryRow(ctx, `select string_agg(slug, ',' order by slug) from worlds`).Scan(&natural); err != nil {
		t.Fatal(err)
	}
	if natural != "x-ab,x-a-c" {
		t.Fatalf("control: la intercalación de prueba ordena %q; se esperaba x-ab,x-a-c (la prueba no discriminaría)", natural)
	}
	ws, err := st.ListWorlds(ctx)
	if err != nil {
		t.Fatalf("ListWorlds: %v", err)
	}
	if len(ws) != 2 || ws[0].Slug != "x-a-c" || ws[1].Slug != "x-ab" {
		var got []string
		for _, w := range ws {
			got = append(got, w.Slug)
		}
		t.Fatalf("ListWorlds = %v; se esperaba [x-a-c x-ab] (orden de bytes, collate \"C\")", got)
	}
}

// Las pruebas del store corren con el rol RESTRINGIDO (no por accidente como
// propietario): DATABASE_URL es un rol sin superusuario, en la misma base *_test que
// la conexión de fixtures, y no puede leer audit_log (42501) ni crear tablas.
func TestStoreTestsRunAsRestrictedRole(t *testing.T) {
	st := testStore(t)
	fx := fixtures(t)
	ctx := context.Background()
	var user, db string
	var super bool
	if err := st.pool.QueryRow(ctx,
		`select current_user, current_database(), rolsuper from pg_roles where rolname = current_user`).Scan(&user, &db, &super); err != nil {
		t.Fatal(err)
	}
	var fxDB string
	if err := fx.QueryRow(ctx, `select current_database()`).Scan(&fxDB); err != nil {
		t.Fatal(err)
	}
	if super || db != fxDB || !strings.HasSuffix(db, "_test") {
		t.Fatalf("DATABASE_URL: usuario %q superusuario=%v base %q (fixtures en %q); se esperaba un rol sin superusuario en la misma base *_test", user, super, db, fxDB)
	}
	for _, q := range []string{`select count(*) from audit_log`, `create table public.zz_no_deberia (i int)`} {
		_, err := st.pool.Exec(ctx, q)
		var pgErr *pgconn.PgError
		if !errors.As(err, &pgErr) || pgErr.Code != "42501" {
			t.Fatalf("%q como %s: err = %v; se esperaba 42501 (permiso denegado)", q, user, err)
		}
	}
}
