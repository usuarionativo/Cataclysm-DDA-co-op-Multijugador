package api

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"strconv"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/redis/go-redis/v9"

	"github.com/cdda-coop/infra/gateway/internal/ratelimit"
)

// Pruebas del límite de peticiones (Task 7) a través del handler HTTP real con
// el limitador de Redis real (REDIS_URL de compose). Cada prueba usa un prefijo
// de clave único "rl:test:<hex>:" y borra solo esas claves al acabar (Ruling 4).

const bodyRateLimited = `{"error":"rate_limited"}`

// realLimiter crea un ratelimit.Redis contra el Redis de compose con prefijo
// único y limpieza (SCAN + DEL del prefijo; nunca FLUSHALL).
func realLimiter(t *testing.T, now func() time.Time) (*ratelimit.Redis, *redis.Client) {
	t.Helper()
	url := os.Getenv("REDIS_URL")
	if url == "" {
		t.Skip("REDIS_URL no definida: se omite la prueba contra Redis")
	}
	opts, err := redis.ParseURL(url)
	if err != nil {
		t.Fatal("REDIS_URL inválida") // sin imprimir la URL (lleva la contraseña)
	}
	c := redis.NewClient(opts)
	t.Cleanup(func() { _ = c.Close() })
	b := make([]byte, 6)
	if _, err := rand.Read(b); err != nil {
		t.Fatal(err)
	}
	l := ratelimit.New(c, now)
	l.Prefix = "rl:test:" + hex.EncodeToString(b) + ":"
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		var keys []string
		iter := c.Scan(ctx, 0, l.Prefix+"*", 100).Iterator()
		for iter.Next(ctx) {
			keys = append(keys, iter.Val())
		}
		if err := iter.Err(); err != nil {
			t.Errorf("limpieza Redis: %v", err)
			return
		}
		if len(keys) > 0 {
			if err := c.Del(ctx, keys...).Err(); err != nil {
				t.Errorf("limpieza Redis: %v", err)
			}
		}
	})
	return l, c
}

// deadLimiter apunta a un puerto cerrado (Redis caído).
func deadLimiter(t *testing.T) *ratelimit.Redis {
	t.Helper()
	c := redis.NewClient(&redis.Options{Addr: "127.0.0.1:1", MaxRetries: -1, DialTimeout: 300 * time.Millisecond})
	t.Cleanup(func() { _ = c.Close() })
	return ratelimit.New(c, fixedNow)
}

// newLimitedServer: servidor con el doble fakeStore (o el que se pase), el
// verificador barato y el limitador dado.
func newLimitedServer(t *testing.T, st Store, rl RateLimiter) *Server {
	t.Helper()
	s := NewServer(testConfig(), st, rl, fixedNow).(*Server)
	s.verifyPassword = fakeVerify
	s.hashPassword = func(pw string) (string, error) { return fakePHCFor(pw), nil }
	return s
}

// reqFrom construye una petición desde remote (RemoteAddr). body vacío y
// método GET = sin cuerpo. Los POST llevan Content-Type JSON.
func reqFrom(method, path, body, remote string) *http.Request {
	req := httptest.NewRequest(method, path, strings.NewReader(body))
	if method == http.MethodPost {
		req.Header.Set("Content-Type", "application/json")
	}
	req.RemoteAddr = remote
	return req
}

func loginFrom(t *testing.T, h http.Handler, remote, user, pw string) *httptest.ResponseRecorder {
	t.Helper()
	return serve(h, reqFrom(http.MethodPost, "/v1/login", loginBody(t, user, pw), remote))
}

func assert429(t *testing.T, what string, rec *httptest.ResponseRecorder) {
	t.Helper()
	if rec.Code != http.StatusTooManyRequests || rec.Body.String() != bodyRateLimited {
		t.Fatalf("%s: %d %q; se esperaba 429 %s", what, rec.Code, rec.Body.String(), bodyRateLimited)
	}
	if ct := rec.Header().Get("Content-Type"); ct != "application/json" {
		t.Fatalf("%s: Content-Type = %q", what, ct)
	}
	ra, err := strconv.Atoi(rec.Header().Get("Retry-After"))
	if err != nil || ra < 1 || ra > 60 {
		t.Fatalf("%s: Retry-After = %q; se esperaba un entero entre 1 y 60", what, rec.Header().Get("Retry-After"))
	}
}

func assertNot429(t *testing.T, what string, rec *httptest.ResponseRecorder) {
	t.Helper()
	if rec.Code == http.StatusTooManyRequests {
		t.Fatalf("%s: 429 inesperado (%q)", what, rec.Body.String())
	}
}

// keyRouter manda las claves "login:" a un limitador y el resto a otro.
type keyRouter struct{ global, login RateLimiter }

func (k keyRouter) Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, time.Duration, error) {
	if strings.HasPrefix(key, "login:") {
		return k.login.Allow(ctx, key, limit, window)
	}
	return k.global.Allow(ctx, key, limit, window)
}

// recordingLimiter anota las llamadas y delega.
type recordingLimiter struct {
	inner RateLimiter
	calls []string
}

func (r *recordingLimiter) Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, time.Duration, error) {
	r.calls = append(r.calls, key+"|"+strconv.Itoa(limit)+"|"+window.String())
	return r.inner.Allow(ctx, key, limit, window)
}

// --- pruebas -------------------------------------------------------------------

// Claves y límites exactos: global "ip:<ip>" 60/60 s en TODA petición; login
// "login:<ip>:<usuario normalizado>" 5/60 s (o "invalid").
func TestRateLimitKeysAndLimits(t *testing.T) {
	rec := &recordingLimiter{inner: allowAll{}}
	s := newLimitedServer(t, &fakeStore{}, rec)
	serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.1:1234"))
	loginFrom(t, s, "192.0.2.1:1234", "Alice_1", "x")
	loginFrom(t, s, "192.0.2.1:1234", "No Válido!", "x")
	want := []string{
		"ip:192.0.2.1|60|1m0s",
		"ip:192.0.2.1|60|1m0s", "login:192.0.2.1:alice_1|5|1m0s",
		"ip:192.0.2.1|60|1m0s", "login:192.0.2.1:invalid|5|1m0s",
	}
	if strings.Join(rec.calls, ",") != strings.Join(want, ",") {
		t.Fatalf("llamadas al limitador = %v\nse esperaba %v", rec.calls, want)
	}
}

// El 6.º intento de login en 60 s (misma IP y usuario) → 429, también con la
// contraseña correcta; la clave en Redis es rl:…login:<ip>:<usuario>:<ventana>.
func TestBlockedAtLimit(t *testing.T) {
	l, c := realLimiter(t, fixedNow)
	f := &fakeStore{}
	f.addAccount("blk_user", fakePHCFor("clave correcta"), false)
	s := newLimitedServer(t, f, l)
	const ip = "192.0.2.1:4000"
	for i := 1; i <= 5; i++ {
		assertCode(t, loginFrom(t, s, ip, "blk_user", "mala"), http.StatusUnauthorized, bodyInvalidCreds)
	}
	rec := loginFrom(t, s, ip, "blk_user", "mala")
	assert429(t, "6.º intento", rec)
	if ra := rec.Header().Get("Retry-After"); ra != "60" {
		t.Fatalf("Retry-After = %q; con el reloj al inicio de la ventana se esperaba 60", ra)
	}
	assert429(t, "7.º intento con la contraseña correcta", loginFrom(t, s, ip, "BLK_user", "clave correcta"))
	if f.liveSessions(f.accounts[0].ID) != 0 {
		t.Fatal("un intento bloqueado abrió sesión")
	}
	n, err := c.Get(context.Background(), l.KeyFor("login:192.0.2.1:blk_user", time.Minute)).Int()
	if err != nil || n != 7 {
		t.Fatalf("contador de login en Redis = %d (%v); se esperaba 7", n, err)
	}
}

// Otro usuario desde la misma IP no queda bloqueado por el límite de login del
// primero, pero sus peticiones sí cuentan para el global de la IP.
func TestLoginLimitPerUser(t *testing.T) {
	l, _ := realLimiter(t, fixedNow)
	f := &fakeStore{}
	s := newLimitedServer(t, f, l)
	const ip = "192.0.2.2:4000"
	sent := 0
	for i := 0; i < 6; i++ {
		loginFrom(t, s, ip, "user_a", "mala")
		sent++
	}
	assert429(t, "user_a tras 6", loginFrom(t, s, ip, "user_a", "mala"))
	sent++
	assertCode(t, loginFrom(t, s, ip, "user_b", "mala"), http.StatusUnauthorized, bodyInvalidCreds)
	sent++
	// Otra IP con user_a tampoco está bloqueada (la clave lleva la IP).
	assertCode(t, loginFrom(t, s, "192.0.2.3:4000", "user_a", "mala"), http.StatusUnauthorized, bodyInvalidCreds)

	// Completar el global de la IP (60) con /healthz: user_b pasa a 429 por el global.
	for sent < 60 {
		assertNot429(t, "relleno", serve(s, reqFrom(http.MethodGet, "/healthz", "", ip)))
		sent++
	}
	assert429(t, "user_b tras 60 peticiones de la IP", loginFrom(t, s, ip, "user_b", "mala"))
	assert429(t, "/healthz tras 60 peticiones de la IP", serve(s, reqFrom(http.MethodGet, "/healthz", "", ip)))
}

// Un intento bloqueado no cuesta una verificación argon2 ni una búsqueda en la
// base (ni una fila de auditoría): el límite va antes de AccountByUsername y
// de s.verify. Vale igual para un usuario inexistente y uno inválido.
func TestLimitedLoginDoesNotRunArgon2(t *testing.T) {
	l, _ := realLimiter(t, fixedNow)
	f := &fakeStore{}
	f.addAccount("argon_user", fakePHCFor("clave correcta"), false)
	ls := &lookupSpy{Store: f}
	s := newLimitedServer(t, ls, l)
	spy := spyVerifier(s)
	for _, user := range []string{"argon_user", "no_existe_x", "Inválido!"} {
		for i := 0; i < 5; i++ {
			loginFrom(t, s, "192.0.2.4:1", user, "mala")
		}
		if n := len(spy.get()); n != 5 {
			t.Fatalf("%s: %d verificaciones en 5 intentos permitidos; se esperaban 5", user, n)
		}
		spy.reset()
		ls.reset()
		f.mu.Lock()
		audits := len(f.audits)
		f.mu.Unlock()

		assert429(t, user+": 6.º intento", loginFrom(t, s, "192.0.2.4:1", user, "clave correcta"))
		if n := len(spy.get()); n != 0 {
			t.Fatalf("%s: un intento bloqueado ejecutó %d verificaciones argon2", user, n)
		}
		if n := len(ls.get()); n != 0 {
			t.Fatalf("%s: un intento bloqueado buscó la cuenta en la base %d veces", user, n)
		}
		f.mu.Lock()
		if len(f.audits) != audits {
			t.Fatalf("%s: un intento bloqueado escribió auditoría", user)
		}
		f.mu.Unlock()
	}
}

// Redis caído → 503 {"error":"unavailable"} (cerrado: nunca se omite el
// límite), sin pánico y sin trabajo detrás.
func TestRedisDownReturns503(t *testing.T) {
	t.Run("global", func(t *testing.T) {
		f := &fakeStore{}
		s := newLimitedServer(t, f, deadLimiter(t))
		spy := spyVerifier(s)
		var hashes atomic.Int64
		s.hashPassword = func(string) (string, error) { hashes.Add(1); return "phc:x", nil }
		for _, req := range []*http.Request{
			reqFrom(http.MethodGet, "/healthz", "", "192.0.2.5:1"),
			reqFrom(http.MethodPost, "/v1/login", loginBody(t, "alguien", "clave larga"), "192.0.2.5:1"),
			reqFrom(http.MethodPost, "/v1/register", registerBody(t, "alguien", "clave larga"), "192.0.2.5:1"),
			reqFrom(http.MethodPost, "/v1/refresh", refreshBody(t, strings.Repeat("A", 43)), "192.0.2.5:1"),
			reqFrom(http.MethodGet, "/no-existe", "", "192.0.2.5:1"),
		} {
			assertCode(t, serve(s, req), http.StatusServiceUnavailable, bodyUnavailable)
		}
		f.mu.Lock()
		pings, lookups, creates := f.pings, len(f.lookups), len(f.creates)
		f.mu.Unlock()
		if pings != 0 || lookups != 0 || creates != 0 || len(spy.get()) != 0 || hashes.Load() != 0 {
			t.Fatalf("con Redis caído hubo trabajo: pings=%d búsquedas=%d altas=%d verificaciones=%d hashes=%d",
				pings, lookups, creates, len(spy.get()), hashes.Load())
		}
	})
	t.Run("login", func(t *testing.T) {
		// El global funciona; solo falla el límite de login.
		f := &fakeStore{}
		ls := &lookupSpy{Store: f}
		s := newLimitedServer(t, ls, keyRouter{global: allowAll{}, login: deadLimiter(t)})
		spy := spyVerifier(s)
		s.hashPassword = func(string) (string, error) { return "phc:x", nil }
		for _, user := range []string{"alguien", "Inválido!"} {
			assertCode(t, loginFrom(t, s, "192.0.2.6:1", user, "clave larga"), http.StatusServiceUnavailable, bodyUnavailable)
		}
		if len(spy.get()) != 0 || len(ls.get()) != 0 {
			t.Fatalf("login con Redis caído: %d verificaciones, %d búsquedas; se esperaba 0", len(spy.get()), len(ls.get()))
		}
		// Las demás rutas siguen igual (no dependen del límite de login).
		assertCode(t, serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.6:1")), http.StatusOK, `{"status":"ok"}`)
		if rec := serve(s, reqFrom(http.MethodPost, "/v1/register", registerBody(t, "nuevo_x", "clave larga"), "192.0.2.6:1")); rec.Code != http.StatusCreated {
			t.Fatalf("register con el límite de login caído: %d %q", rec.Code, rec.Body.String())
		}
	})
}

// failingLimiter: el limitador siempre falla (Redis caído), sin red.
type failingLimiter struct{}

func (failingLimiter) Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, time.Duration, error) {
	return false, 0, errors.New("redis: conexión rechazada (detalle interno)")
}

// El 503 del limitador caído lleva Retry-After: 1, igual que el de la cola de argon2
// (una sola política de reintento para el cliente), en los DOS puntos donde se
// consulta: el límite global (toda ruta) y el de login. El cuerpo es el de siempre,
// byte a byte.
func TestLimiterUnavailableHasRetryAfter(t *testing.T) {
	check := func(t *testing.T, what string, rec *httptest.ResponseRecorder) {
		t.Helper()
		if rec.Code != http.StatusServiceUnavailable || rec.Body.String() != bodyUnavailable {
			t.Fatalf("%s: %d %q; se esperaba 503 %s", what, rec.Code, rec.Body.String(), bodyUnavailable)
		}
		if ct := rec.Header().Get("Content-Type"); ct != "application/json" {
			t.Fatalf("%s: Content-Type = %q", what, ct)
		}
		if ra := rec.Header().Values("Retry-After"); len(ra) != 1 || ra[0] != "1" {
			t.Fatalf("%s: Retry-After = %q; se esperaba exactamente \"1\"", what, ra)
		}
	}
	t.Run("global", func(t *testing.T) {
		s := newLimitedServer(t, &fakeStore{}, failingLimiter{})
		check(t, "GET /healthz", serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.60:1")))
		check(t, "POST /v1/login", loginFrom(t, s, "192.0.2.60:1", "alguien", "clave larga"))
		check(t, "GET /no-existe", serve(s, reqFrom(http.MethodGet, "/no-existe", "", "192.0.2.60:1")))
	})
	t.Run("login", func(t *testing.T) {
		s := newLimitedServer(t, &fakeStore{}, keyRouter{global: allowAll{}, login: failingLimiter{}})
		for _, user := range []string{"alguien", "Inválido!"} {
			check(t, "login "+user, loginFrom(t, s, "192.0.2.61:1", user, "clave larga"))
		}
		// Con el global sano, /healthz no lleva Retry-After.
		rec := serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.61:1"))
		if rec.Code != http.StatusOK || rec.Header().Get("Retry-After") != "" {
			t.Fatalf("/healthz con el global sano: %d, Retry-After %q", rec.Code, rec.Header().Get("Retry-After"))
		}
	})
}

// Retry-After = segundos (redondeo hacia arriba) hasta el fin de la ventana
// fija, entre 1 y 60.
func TestRetryAfterHeader(t *testing.T) {
	for _, tc := range []struct {
		offset time.Duration
		want   string
	}{
		{0, "60"},
		{45*time.Second + 300*time.Millisecond, "15"},
		{59*time.Second + 900*time.Millisecond, "1"},
	} {
		now := func() time.Time { return fixedNow().Add(tc.offset) }
		l, _ := realLimiter(t, now)
		s := newLimitedServer(t, &fakeStore{}, l)
		for i := 0; i < 5; i++ {
			loginFrom(t, s, "192.0.2.7:1", "retry_user", "mala")
		}
		rec := loginFrom(t, s, "192.0.2.7:1", "retry_user", "mala")
		assert429(t, "login", rec)
		if got := rec.Header().Get("Retry-After"); got != tc.want {
			t.Fatalf("desfase %v: Retry-After = %q, se esperaba %q", tc.offset, got, tc.want)
		}
		// El global también lo lleva.
		for i := 0; i < 60; i++ {
			serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.8:1"))
		}
		rec = serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.8:1"))
		assert429(t, "global", rec)
		if got := rec.Header().Get("Retry-After"); got != tc.want {
			t.Fatalf("global, desfase %v: Retry-After = %q, se esperaba %q", tc.offset, got, tc.want)
		}
	}
}

func TestRetryAfterSeconds(t *testing.T) {
	for _, tc := range []struct {
		d    time.Duration
		want int
	}{
		{-time.Second, 1}, {0, 1}, {time.Nanosecond, 1}, {time.Second, 1},
		{time.Second + time.Millisecond, 2}, {59 * time.Second, 59}, {60 * time.Second, 60}, {10 * time.Minute, 60},
	} {
		if got := retryAfterSeconds(tc.d, time.Minute); got != tc.want {
			t.Fatalf("retryAfterSeconds(%v) = %d, se esperaba %d", tc.d, got, tc.want)
		}
	}
}

// El límite global va antes de todo (antes de leer el cuerpo, del 413, del 415,
// del 404 y de RequireAuth) y cubre TODAS las rutas.
func TestGlobalLimitCoversAllRoutes(t *testing.T) {
	l, _ := realLimiter(t, fixedNow)
	f := &fakeStore{}
	s := newLimitedServer(t, f, l)
	const ip = "198.51.100.7:5000"
	type route struct {
		method, path, body, ct string
	}
	routes := []route{
		{http.MethodGet, "/healthz", "", ""},
		{http.MethodHead, "/healthz", "", ""},
		{http.MethodPost, "/healthz", "", ""},
		{http.MethodPost, "/v1/register", registerBody(t, "glob_user", "clave larga"), "application/json"},
		{http.MethodPost, "/v1/login", loginBody(t, "glob_user", "clave larga"), "application/json"},
		{http.MethodPost, "/v1/refresh", refreshBody(t, strings.Repeat("A", 43)), "application/json"},
		{http.MethodPost, "/v1/logout", refreshBody(t, strings.Repeat("A", 43)), "application/json"},
		{http.MethodPost, "/v1/login", loginBody(t, "glob_user", "x"), "text/plain"},
		{http.MethodPost, "/v1/register", strings.Repeat("x", 5000), "application/json"},
		{http.MethodGet, "/no-existe", "", ""},
		{http.MethodGet, "/v1/worlds", "", ""},
	}
	build := func(rt route) (*http.Request, *readSpy) {
		rs := &readSpy{r: strings.NewReader(rt.body)}
		req := httptest.NewRequest(rt.method, rt.path, rs)
		req.ContentLength = int64(len(rt.body))
		if rt.ct != "" {
			req.Header.Set("Content-Type", rt.ct)
		}
		req.RemoteAddr = ip
		return req, rs
	}
	for i := 0; i < 60; i++ {
		rt := routes[i%len(routes)]
		if rt.path == "/v1/login" && rt.ct == "application/json" {
			// Usuario distinto cada vez: el relleno no debe tocar el límite de login.
			rt.body = loginBody(t, "glob_"+strconv.Itoa(i), "clave larga")
		}
		req, _ := build(rt)
		assertNot429(t, "petición "+strconv.Itoa(i+1)+" de 60", serve(s, req))
	}
	f.mu.Lock()
	pings, lookups, creates := f.pings, len(f.lookups), len(f.creates)
	f.mu.Unlock()
	for _, rt := range routes {
		req, rs := build(rt)
		assert429(t, rt.method+" "+rt.path+" ("+rt.ct+")", serve(s, req))
		if rs.reads.Load() != 0 {
			t.Fatalf("%s %s: se leyó el cuerpo antes del 429", rt.method, rt.path)
		}
	}
	f.mu.Lock()
	if f.pings != pings || len(f.lookups) != lookups || len(f.creates) != creates {
		t.Fatal("una petición bloqueada por el global llegó al handler")
	}
	f.mu.Unlock()
	// Otra IP no se ve afectada.
	assertCode(t, serve(s, reqFrom(http.MethodGet, "/healthz", "", "198.51.100.8:5000")), http.StatusOK, `{"status":"ok"}`)
}

// Mismo 429 (código, cuerpo y cabeceras) para un usuario que existe, uno que
// no existe y uno inválido: el límite no es un oráculo de cuentas.
func TestSameBody429ForExistingAndUnknownUser(t *testing.T) {
	l, _ := realLimiter(t, fixedNow)
	f := &fakeStore{}
	f.addAccount("same_user", fakePHCFor("clave correcta"), false)
	s := newLimitedServer(t, f, l)
	sixth := func(user string) *httptest.ResponseRecorder {
		for i := 0; i < 5; i++ {
			loginFrom(t, s, "192.0.2.9:1", user, "mala")
		}
		return loginFrom(t, s, "192.0.2.9:1", user, "mala")
	}
	ref := sixth("same_user")
	assert429(t, "usuario existente", ref)
	sameResponse(t, "usuario inexistente", sixth("nadie_aqui"), ref)
	sameResponse(t, "usuario inválido", sixth("Nombre Inválido!"), ref)
}

// rateLimitIP: host de RemoteAddr; IPv4 tal cual; IPv4 mapeada en IPv6 → IPv4;
// IPv6 → su /64 (sin zona); cualquier otra cosa → "unknown" (nunca el texto
// recibido).
func TestRemoteAddrParsing(t *testing.T) {
	for _, tc := range []struct{ in, want string }{
		{"192.0.2.1:1234", "192.0.2.1"},
		{"192.0.2.1", "192.0.2.1"},
		{"[2001:db8:1:2:3:4:5:6]:443", "2001:db8:1:2::/64"},
		{"[2001:DB8:1:2::1]:1", "2001:db8:1:2::/64"},
		{"2001:db8:1:2::1", "2001:db8:1:2::/64"},
		{"[::ffff:192.0.2.1]:80", "192.0.2.1"},
		{"[fe80::1%eth0]:80", "fe80::/64"},
		{"[::1]:80", "::/64"},
		{"127.0.0.1:8080", "127.0.0.1"},
		{"", "unknown"},
		{"basura", "unknown"},
		{"[::1]", "unknown"},
		{"1.2.3.4:80\r\nFLUSHALL", "1.2.3.4"}, // el puerto se descarta: solo queda la IP válida
		{"1.2.3.4\r\nFLUSHALL:80", "unknown"},
		{"999.1.1.1:80", "unknown"},
		{"@:80", "unknown"},
		{"192.0.2.1:80:90", "unknown"},
	} {
		if got := rateLimitIP(tc.in); got != tc.want {
			t.Fatalf("rateLimitIP(%q) = %q, se esperaba %q", tc.in, got, tc.want)
		}
	}
}

// IPv6: el límite se aplica al /64 (un cliente suele tener un /64 entero y
// cambiar de dirección dentro de él no debe darle más intentos).
func TestIPv6Key(t *testing.T) {
	l, _ := realLimiter(t, fixedNow)
	s := newLimitedServer(t, &fakeStore{}, l)
	for i := 0; i < 60; i++ {
		serve(s, reqFrom(http.MethodGet, "/healthz", "", "[2001:db8:1:2::10]:1000"))
	}
	assert429(t, "otra dirección del mismo /64", serve(s, reqFrom(http.MethodGet, "/healthz", "", "[2001:db8:1:2:ffff::1]:2000")))
	assertNot429(t, "otro /64", serve(s, reqFrom(http.MethodGet, "/healthz", "", "[2001:db8:1:3::10]:1000")))

	// IPv4 mapeada en IPv6 comparte cubo con la IPv4.
	for i := 0; i < 60; i++ {
		serve(s, reqFrom(http.MethodGet, "/healthz", "", "192.0.2.10:1"))
	}
	assert429(t, "IPv4 mapeada", serve(s, reqFrom(http.MethodGet, "/healthz", "", "[::ffff:192.0.2.10]:2")))
}

// X-Forwarded-For / X-Real-IP / Forwarded se ignoran: ni sirven para escapar
// del límite ni para cargarlo a otra IP.
func TestXForwardedForIgnored(t *testing.T) {
	l, _ := realLimiter(t, fixedNow)
	s := newLimitedServer(t, &fakeStore{}, l)
	withHeaders := func(remote, fake string) *http.Request {
		req := reqFrom(http.MethodGet, "/healthz", "", remote)
		req.Header.Set("X-Forwarded-For", fake)
		req.Header.Set("X-Real-IP", fake)
		req.Header.Set("Forwarded", "for="+fake)
		return req
	}
	for i := 0; i < 60; i++ {
		assertNot429(t, "relleno", serve(s, withHeaders("192.0.2.50:1", "203.0.113."+strconv.Itoa(i))))
	}
	assert429(t, "cabeceras falsas no escapan del límite", serve(s, withHeaders("192.0.2.50:1", "203.0.113.200")))
	assertNot429(t, "cabeceras falsas no cargan el límite a otra IP", serve(s, withHeaders("192.0.2.51:1", "192.0.2.50")))
}
