package main

import (
	"bytes"
	"context"
	"errors"
	"log/slog"
	"strings"
	"sync"
	"testing"
	"time"
)

// fakePurger registra cada llamada (la hora recibida) y devuelve el resultado que
// marque la prueba. block hace que la llamada espere a que se cancele su contexto.
type fakePurger struct {
	mu    sync.Mutex
	errs  []error // resultado de cada llamada, en orden (nil = éxito); después, éxito
	block bool
	calls chan time.Time
	ctxs  chan context.Context
}

func newFakePurger() *fakePurger {
	return &fakePurger{calls: make(chan time.Time, 64), ctxs: make(chan context.Context, 64)}
}

func (f *fakePurger) PurgeExpiredSessions(ctx context.Context, now time.Time) (int64, error) {
	f.mu.Lock()
	var err error
	if len(f.errs) > 0 {
		err, f.errs = f.errs[0], f.errs[1:]
	}
	block := f.block
	f.mu.Unlock()
	f.ctxs <- ctx
	if block {
		<-ctx.Done()
		f.calls <- now
		return 0, ctx.Err()
	}
	f.calls <- now
	if err != nil {
		return 0, err
	}
	return 7, nil
}

// logBuf captura el logger por defecto durante la prueba.
type logBuf struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *logBuf) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *logBuf) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

func captureLog(t *testing.T) *logBuf {
	t.Helper()
	b := &logBuf{}
	prev := slog.Default()
	slog.SetDefault(slog.New(slog.NewTextHandler(b, nil)))
	t.Cleanup(func() { slog.SetDefault(prev) })
	return b
}

var loopNow = time.Date(2026, 11, 22, 3, 0, 0, 0, time.UTC)

// startLoop arranca purgeLoop con canales de tick falsos y devuelve con qué
// cancelarlo y el canal que se cierra cuando termina.
func startLoop(t *testing.T, p sessionPurger) (first, ticks chan time.Time, cancel context.CancelFunc, done chan struct{}) {
	t.Helper()
	first, ticks = make(chan time.Time), make(chan time.Time)
	ctx, cancel := context.WithCancel(context.Background())
	done = make(chan struct{})
	go func() {
		defer close(done)
		purgeLoop(ctx, p, func() time.Time { return loopNow }, first, ticks)
	}()
	t.Cleanup(cancel)
	return first, ticks, cancel, done
}

// waitCall espera una llamada al purgador con plazo acotado (nunca cuelga make test).
func waitCall(t *testing.T, p *fakePurger, what string) time.Time {
	t.Helper()
	select {
	case now := <-p.calls:
		return now
	case <-time.After(2 * time.Second):
		t.Fatalf("%s: el bucle no llamó a PurgeExpiredSessions en 2 s", what)
		return time.Time{}
	}
}

// send entrega un tick con plazo acotado (si el bucle ya no escucha, falla).
func send(t *testing.T, ch chan time.Time, what string) {
	t.Helper()
	select {
	case ch <- loopNow:
	case <-time.After(2 * time.Second):
		t.Fatalf("%s: el bucle no recibió el tick en 2 s", what)
	}
}

func waitDone(t *testing.T, done chan struct{}, what string) {
	t.Helper()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatalf("%s: el bucle no terminó 2 s después de cancelar el contexto", what)
	}
}

// El bucle purga en el primer disparo y en cada tick, con la hora inyectada, registra
// solo el recuento y termina al cancelar el contexto.
func TestPurgeLoopCallsPurgeAndStopsOnCancel(t *testing.T) {
	logs := captureLog(t)
	p := newFakePurger()
	first, ticks, cancel, done := startLoop(t, p)

	send(t, first, "primer disparo")
	if now := waitCall(t, p, "primer disparo"); !now.Equal(loopNow) {
		t.Fatalf("hora pasada a la purga = %v; se esperaba la inyectada %v", now, loopNow)
	}
	send(t, ticks, "tick 1")
	waitCall(t, p, "tick 1")
	send(t, ticks, "tick 2")
	waitCall(t, p, "tick 2")

	cancel()
	waitDone(t, done, "cancelación")
	if n := strings.Count(logs.String(), "borradas=7"); n != 3 {
		t.Fatalf("líneas de recuento = %d; se esperaban 3. Registro:\n%s", n, logs.String())
	}
}

// Los errores no detienen el bucle; solo se registra el primero de una racha (y uno
// cada purgeErrLogEvery), para no inundar el registro con la base caída; al volver la
// base se registra la recuperación. El registro nunca lleva más que recuentos.
func TestPurgeLoopSurvivesErrors(t *testing.T) {
	logs := captureLog(t)
	p := newFakePurger()
	boom := errors.New("conexión rechazada")
	for i := 0; i < 5; i++ {
		p.errs = append(p.errs, boom)
	}
	first, ticks, cancel, done := startLoop(t, p)
	send(t, first, "primer disparo")
	waitCall(t, p, "fallo 1")
	for i := 2; i <= 5; i++ {
		send(t, ticks, "tick con fallo")
		waitCall(t, p, "fallo")
	}
	select {
	case <-done:
		t.Fatal("el bucle terminó tras un error de la purga")
	default:
	}
	if n := strings.Count(logs.String(), "conexión rechazada"); n != 1 {
		t.Fatalf("5 fallos seguidos registraron %d líneas de error; se esperaba 1. Registro:\n%s", n, logs.String())
	}
	send(t, ticks, "tick con éxito")
	waitCall(t, p, "éxito")
	cancel()
	waitDone(t, done, "cancelación tras errores")
	out := logs.String()
	if !strings.Contains(out, "fallos_seguidos=5") || strings.Count(out, "borradas=7") != 1 {
		t.Fatalf("falta la recuperación o el recuento tras los fallos. Registro:\n%s", out)
	}
}

// Una purga en curso se cancela con el contexto del bucle (apagado ordenado), sin
// registrar el error de cancelación como fallo, y el bucle termina.
func TestPurgeLoopCancelsRunningPurge(t *testing.T) {
	logs := captureLog(t)
	p := newFakePurger()
	p.block = true
	first, _, cancel, done := startLoop(t, p)
	send(t, first, "primer disparo")
	select {
	case <-p.ctxs:
	case <-time.After(2 * time.Second):
		t.Fatal("la purga no empezó")
	}
	cancel()
	waitCall(t, p, "purga cancelada")
	waitDone(t, done, "cancelación durante la purga")
	if strings.Contains(logs.String(), "level=WARN") || strings.Contains(logs.String(), "level=ERROR") {
		t.Fatalf("el apagado registró un fallo:\n%s", logs.String())
	}
}
