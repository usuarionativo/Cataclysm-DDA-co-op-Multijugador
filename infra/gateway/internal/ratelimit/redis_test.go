package ratelimit

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"io"
	"net"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/redis/go-redis/v9"
)

// Las pruebas usan el Redis de compose (REDIS_URL). Cada una trabaja bajo un
// prefijo único "rl:test:<hex>:" y borra en t.Cleanup solo las claves con ese
// prefijo (SCAN + DEL; nunca FLUSHALL/FLUSHDB). go test -p 1 (Ruling 4).

const window = 60 * time.Second

// clock es un reloj de pruebas que se puede mover.
type clock struct {
	mu sync.Mutex
	t  time.Time
}

func newClock(t time.Time) *clock { return &clock{t: t} }

func (c *clock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.t
}

func (c *clock) Add(d time.Duration) {
	c.mu.Lock()
	c.t = c.t.Add(d)
	c.mu.Unlock()
}

// windowStart es un instante exactamente al inicio de una ventana de 60 s.
var windowStart = time.Date(2026, 11, 22, 12, 0, 0, 0, time.UTC)

func redisOptions(t *testing.T) *redis.Options {
	t.Helper()
	url := os.Getenv("REDIS_URL")
	if url == "" {
		t.Skip("REDIS_URL no definida: se omite la prueba contra Redis")
	}
	opts, err := redis.ParseURL(url)
	if err != nil {
		t.Fatal("REDIS_URL inválida") // sin imprimir la URL (lleva la contraseña)
	}
	return opts
}

func newClient(t *testing.T, opts *redis.Options) *redis.Client {
	t.Helper()
	c := redis.NewClient(opts)
	t.Cleanup(func() { _ = c.Close() })
	return c
}

func testPrefix(t *testing.T) string {
	t.Helper()
	b := make([]byte, 6)
	if _, err := rand.Read(b); err != nil {
		t.Fatal(err)
	}
	return "rl:test:" + hex.EncodeToString(b) + ":"
}

// cleanupPrefix borra al acabar todas las claves con ese prefijo (y comprueba
// que no queda ninguna).
func cleanupPrefix(t *testing.T, c *redis.Client, prefix string) {
	t.Helper()
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		keys, err := scanKeys(ctx, c, prefix)
		if err != nil {
			t.Errorf("limpieza: SCAN: %v", err)
			return
		}
		if len(keys) > 0 {
			if err := c.Del(ctx, keys...).Err(); err != nil {
				t.Errorf("limpieza: DEL: %v", err)
			}
		}
		if left, _ := scanKeys(ctx, c, prefix); len(left) != 0 {
			t.Errorf("limpieza: quedan claves %v", left)
		}
	})
}

func scanKeys(ctx context.Context, c *redis.Client, prefix string) ([]string, error) {
	var out []string
	iter := c.Scan(ctx, 0, prefix+"*", 100).Iterator()
	for iter.Next(ctx) {
		out = append(out, iter.Val())
	}
	return out, iter.Err()
}

// newTestLimiter: limitador contra el Redis real con prefijo único y limpieza.
func newTestLimiter(t *testing.T, now func() time.Time) (*Redis, *redis.Client) {
	t.Helper()
	c := newClient(t, redisOptions(t))
	l := New(c, now)
	l.Prefix = testPrefix(t)
	cleanupPrefix(t, c, l.Prefix)
	return l, c
}

func mustAllow(t *testing.T, l *Redis, key string, limit int) (bool, time.Duration) {
	t.Helper()
	ok, retry, err := l.Allow(context.Background(), key, limit, window)
	if err != nil {
		t.Fatalf("Allow(%q): %v", key, err)
	}
	return ok, retry
}

// --- pruebas -------------------------------------------------------------------

func TestNewDefaults(t *testing.T) {
	l := New(nil, time.Now)
	if l.Prefix != "rl:" || l.Timeout != DefaultTimeout || DefaultTimeout <= 0 || DefaultTimeout > time.Second {
		t.Fatalf("Prefix=%q Timeout=%v; se esperaba \"rl:\" y un timeout corto (0, 1s]", l.Prefix, l.Timeout)
	}
}

// La clave es prefijo + clave + ":" + número de ventana (floor(now/window)).
func TestKeyFor(t *testing.T) {
	c := newClock(windowStart.Add(59 * time.Second))
	l := New(nil, c.Now)
	bucket := windowStart.Unix() / 60
	want := "rl:ip:192.0.2.1:" + strconv.FormatInt(bucket, 10)
	if got := l.KeyFor("ip:192.0.2.1", window); got != want {
		t.Fatalf("KeyFor = %q, se esperaba %q", got, want)
	}
	c.Add(time.Second) // empieza la ventana siguiente
	want = "rl:ip:192.0.2.1:" + strconv.FormatInt(bucket+1, 10)
	if got := l.KeyFor("ip:192.0.2.1", window); got != want {
		t.Fatalf("KeyFor en la ventana siguiente = %q, se esperaba %q", got, want)
	}
}

func TestAllowUnderLimit(t *testing.T) {
	l, _ := newTestLimiter(t, newClock(windowStart.Add(10*time.Second)).Now)
	for i := 1; i <= 5; i++ {
		ok, retry := mustAllow(t, l, "login:192.0.2.1:alice", 5)
		if !ok {
			t.Fatalf("intento %d de 5: bloqueado", i)
		}
		if retry != 50*time.Second {
			t.Fatalf("intento %d: retryAfter = %v, se esperaba 50s (fin de la ventana)", i, retry)
		}
	}
}

func TestDeniedOverLimit(t *testing.T) {
	l, _ := newTestLimiter(t, newClock(windowStart).Now)
	for i := 1; i <= 5; i++ {
		if ok, _ := mustAllow(t, l, "k", 5); !ok {
			t.Fatalf("intento %d: bloqueado antes del límite", i)
		}
	}
	for i := 6; i <= 8; i++ {
		ok, retry := mustAllow(t, l, "k", 5)
		if ok {
			t.Fatalf("intento %d: permitido por encima del límite 5", i)
		}
		if retry != window {
			t.Fatalf("retryAfter = %v, se esperaba %v", retry, window)
		}
	}
	// Otra clave no se ve afectada.
	if ok, _ := mustAllow(t, l, "otra", 5); !ok {
		t.Fatal("otra clave bloqueada")
	}
}

// Con el reloj inyectado +61 s se entra en otra ventana y se vuelve a permitir
// (y el contador empieza de cero).
func TestWindowResets(t *testing.T) {
	c := newClock(windowStart.Add(30 * time.Second))
	l, _ := newTestLimiter(t, c.Now)
	for i := 0; i < 3; i++ {
		if ok, _ := mustAllow(t, l, "k", 3); !ok {
			t.Fatalf("intento %d bloqueado", i+1)
		}
	}
	if ok, _ := mustAllow(t, l, "k", 3); ok {
		t.Fatal("el 4.º intento debía bloquearse")
	}
	c.Add(61 * time.Second)
	for i := 0; i < 3; i++ {
		if ok, _ := mustAllow(t, l, "k", 3); !ok {
			t.Fatalf("tras +61 s, intento %d bloqueado: la ventana no se reinició", i+1)
		}
	}
	if ok, _ := mustAllow(t, l, "k", 3); ok {
		t.Fatal("tras +61 s, el 4.º intento debía bloquearse de nuevo")
	}
}

// Tras Allow la clave SIEMPRE tiene TTL (si no, un fallo entre INCR y EXPIRE
// dejaría una clave eterna: no bloquearía, porque la ventana forma parte de la
// clave, pero filtraría memoria en Redis). Incluye el caso de una
// clave que ya existía sin TTL (lo que dejaría una caída entre INCR y EXPIRE
// de una implementación no atómica): Allow debe repararla.
func TestKeyAlwaysHasTTL(t *testing.T) {
	l, c := newTestLimiter(t, newClock(windowStart.Add(20*time.Second)).Now)
	ctx := context.Background()

	checkTTL := func(what, key string) {
		t.Helper()
		ttl, err := c.PTTL(ctx, l.KeyFor(key, window)).Result()
		if err != nil {
			t.Fatal(err)
		}
		if ttl <= 0 || ttl > 2*window {
			t.Fatalf("%s: PTTL = %v; se esperaba un TTL positivo y <= %v", what, ttl, 2*window)
		}
	}
	mustAllow(t, l, "nueva", 5)
	checkTTL("clave nueva", "nueva")
	mustAllow(t, l, "nueva", 5)
	checkTTL("segundo intento", "nueva")

	// Clave huérfana sin TTL (contador 1, como tras INCR sin EXPIRE).
	if err := c.Set(ctx, l.KeyFor("huerfana", window), 1, 0).Err(); err != nil {
		t.Fatal(err)
	}
	ok, _ := mustAllow(t, l, "huerfana", 5)
	if !ok {
		t.Fatal("la clave huérfana (contador 1) debía permitir el 2.º intento")
	}
	checkTTL("clave huérfana sin TTL", "huerfana")
	if n, _ := c.Get(ctx, l.KeyFor("huerfana", window)).Int(); n != 2 {
		t.Fatalf("contador = %d, se esperaba 2", n)
	}
}

// failExpire simula una caída justo después de INCR: toda orden EXPIRE/PEXPIRE
// enviada como orden suelta falla sin llegar a Redis.
type failExpire struct{}

func (failExpire) DialHook(next redis.DialHook) redis.DialHook { return next }

func (failExpire) ProcessHook(next redis.ProcessHook) redis.ProcessHook {
	return func(ctx context.Context, cmd redis.Cmder) error {
		if isExpire(cmd) {
			err := errors.New("caída simulada entre INCR y EXPIRE")
			cmd.SetErr(err)
			return err
		}
		return next(ctx, cmd)
	}
}

func (failExpire) ProcessPipelineHook(next redis.ProcessPipelineHook) redis.ProcessPipelineHook {
	return func(ctx context.Context, cmds []redis.Cmder) error {
		for _, cmd := range cmds {
			if isExpire(cmd) {
				err := errors.New("caída simulada entre INCR y EXPIRE")
				cmd.SetErr(err)
				return err
			}
		}
		return next(ctx, cmds)
	}
}

func isExpire(cmd redis.Cmder) bool {
	n := strings.ToLower(cmd.Name())
	return n == "expire" || n == "pexpire" || n == "expireat" || n == "pexpireat"
}

// Con una caída entre INCR y EXPIRE, la clave nunca puede quedar sin TTL: la
// implementación debe ser atómica (un único script en Redis).
func TestCrashBetweenIncrAndExpire(t *testing.T) {
	opts := redisOptions(t)
	opts.MaxRetries = -1
	c := newClient(t, opts)
	c.AddHook(failExpire{})
	l := New(c, newClock(windowStart).Now)
	l.Prefix = testPrefix(t)
	cleanupPrefix(t, c, l.Prefix)

	ctx := context.Background()
	for i := 0; i < 3; i++ {
		_, _, _ = l.Allow(ctx, "k", 5, window) // el resultado da igual; importa el estado
		key := l.KeyFor("k", window)
		n, err := c.Exists(ctx, key).Result()
		if err != nil {
			t.Fatal(err)
		}
		if n == 0 {
			continue
		}
		ttl, err := c.PTTL(ctx, key).Result()
		if err != nil {
			t.Fatal(err)
		}
		if ttl <= 0 {
			t.Fatalf("intento %d: la clave existe sin TTL (PTTL = %v): nunca caducaría (fuga de memoria)", i+1, ttl)
		}
	}
}

func TestConcurrentAllowNeverExceedsLimit(t *testing.T) {
	l, _ := newTestLimiter(t, newClock(windowStart).Now)
	const n, limit = 50, 10
	var allowed, denied, errs atomic.Int64
	var wg sync.WaitGroup
	start := make(chan struct{})
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			ok, _, err := l.Allow(context.Background(), "carrera", limit, window)
			switch {
			case err != nil:
				errs.Add(1)
			case ok:
				allowed.Add(1)
			default:
				denied.Add(1)
			}
		}()
	}
	close(start)
	wg.Wait()
	if allowed.Load() != limit || denied.Load() != n-limit || errs.Load() != 0 {
		t.Fatalf("permitidos=%d bloqueados=%d errores=%d; se esperaba %d/%d/0", allowed.Load(), denied.Load(), errs.Load(), limit, n-limit)
	}
}

func TestAllowRejectsBadArgs(t *testing.T) {
	l, _ := newTestLimiter(t, newClock(windowStart).Now)
	for _, tc := range []struct {
		limit  int
		window time.Duration
	}{{0, window}, {-1, window}, {5, 0}, {5, -time.Second}, {5, 500 * time.Millisecond}} {
		if ok, _, err := l.Allow(context.Background(), "k", tc.limit, tc.window); err == nil || ok {
			t.Fatalf("Allow(limit=%d, window=%v) = %v, %v; se esperaba error y no permitir", tc.limit, tc.window, ok, err)
		}
	}
}

// Redis inalcanzable: error rápido (sin colgarse ni entrar en pánico).
func TestRedisDownErrors(t *testing.T) {
	c := redis.NewClient(&redis.Options{Addr: "127.0.0.1:1", MaxRetries: 3})
	t.Cleanup(func() { _ = c.Close() })
	l := New(c, newClock(windowStart).Now)
	start := time.Now()
	ok, _, err := l.Allow(context.Background(), "k", 5, window)
	if err == nil || ok {
		t.Fatalf("Allow con Redis caído = %v, %v; se esperaba error y no permitir", ok, err)
	}
	if d := time.Since(start); d > 3*time.Second {
		t.Fatalf("Allow tardó %v con Redis caído", d)
	}
}

// El timeout propio corta una llamada a un Redis que acepta la conexión pero no
// responde nunca.
func TestAllowTimeout(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = ln.Close() })
	var mu sync.Mutex
	var conns []net.Conn
	go func() {
		for {
			cn, err := ln.Accept()
			if err != nil {
				return
			}
			mu.Lock()
			conns = append(conns, cn) // acepta y calla
			mu.Unlock()
		}
	}()
	t.Cleanup(func() {
		mu.Lock()
		defer mu.Unlock()
		for _, cn := range conns {
			_ = cn.Close()
		}
	})
	c := redis.NewClient(&redis.Options{Addr: ln.Addr().String(), MaxRetries: -1, ReadTimeout: 30 * time.Second, WriteTimeout: 30 * time.Second, ContextTimeoutEnabled: true, Protocol: 2, DisableIdentity: true})
	t.Cleanup(func() { _ = c.Close() })
	l := New(c, newClock(windowStart).Now)
	l.Timeout = 200 * time.Millisecond
	start := time.Now()
	ok, _, err := l.Allow(context.Background(), "k", 5, window)
	if err == nil || ok {
		t.Fatalf("Allow contra un Redis mudo = %v, %v; se esperaba error", ok, err)
	}
	if d := time.Since(start); d > 2*time.Second {
		t.Fatalf("Allow tardó %v; el timeout propio (200 ms) no se aplicó", d)
	}
}

// proxy TCP de pruebas delante del Redis real: down() cierra el puerto y todas
// las conexiones (como un Redis parado); up() vuelve a escuchar en el MISMO puerto.
type proxy struct {
	t      *testing.T
	target string
	addr   string
	mu     sync.Mutex
	ln     net.Listener
	conns  []net.Conn
}

func newProxy(t *testing.T, target string) *proxy {
	p := &proxy{t: t, target: target}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	p.addr = ln.Addr().String()
	p.serve(ln)
	t.Cleanup(p.down)
	return p
}

func (p *proxy) serve(ln net.Listener) {
	p.mu.Lock()
	p.ln = ln
	p.mu.Unlock()
	go func() {
		for {
			cn, err := ln.Accept()
			if err != nil {
				return
			}
			up, err := net.Dial("tcp", p.target)
			if err != nil {
				_ = cn.Close()
				continue
			}
			p.mu.Lock()
			p.conns = append(p.conns, cn, up)
			p.mu.Unlock()
			go func() { _, _ = io.Copy(up, cn); _ = up.Close() }()
			go func() { _, _ = io.Copy(cn, up); _ = cn.Close() }()
		}
	}()
}

func (p *proxy) down() {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.ln != nil {
		_ = p.ln.Close()
		p.ln = nil
	}
	for _, cn := range p.conns {
		_ = cn.Close()
	}
	p.conns = nil
}

func (p *proxy) up() {
	ln, err := net.Listen("tcp", p.addr)
	if err != nil {
		p.t.Fatalf("no se pudo volver a escuchar en %s: %v", p.addr, err)
	}
	p.serve(ln)
}

// Redis cae y vuelve: mientras está caído Allow da error (el servidor responde
// 503); cuando vuelve, el MISMO limitador funciona otra vez sin reiniciar nada.
func TestRecoversWhenRedisReturns(t *testing.T) {
	opts := redisOptions(t)
	p := newProxy(t, opts.Addr)
	opts.Addr = p.addr
	opts.DialTimeout = 300 * time.Millisecond
	c := newClient(t, opts)
	l := New(c, newClock(windowStart).Now)
	l.Prefix = testPrefix(t)
	// La limpieza usa un cliente directo (el proxy puede estar caído).
	cleanupPrefix(t, newClient(t, redisOptions(t)), l.Prefix)

	ctx := context.Background()
	if ok, _, err := l.Allow(ctx, "k", 100, window); err != nil || !ok {
		t.Fatalf("antes de la caída: %v, %v", ok, err)
	}
	p.down()
	for i := 0; i < 3; i++ {
		if ok, _, err := l.Allow(ctx, "k", 100, window); err == nil || ok {
			t.Fatalf("con Redis caído (intento %d): %v, %v; se esperaba error", i+1, ok, err)
		}
	}
	p.up()
	ok, _, err := l.Allow(ctx, "k", 100, window)
	if err != nil || !ok {
		t.Fatalf("Redis volvió pero Allow = %v, %v", ok, err)
	}
	// El contador sobrevivió (1 antes + 1 ahora; los fallidos no contaron).
	n, err := newClient(t, redisOptions(t)).Get(ctx, l.KeyFor("k", window)).Int()
	if err != nil || n != 2 {
		t.Fatalf("contador = %d (%v), se esperaba 2", n, err)
	}
}
