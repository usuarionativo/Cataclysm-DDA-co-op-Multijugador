package main

import (
	"context"
	"log/slog"
	"time"
)

// Purga periódica de sesiones caducadas (I3, Task 3).
const (
	// purgeInterval: una pasada cada hora.
	purgeInterval = time.Hour
	// purgeFirstDelay: la primera pasada, poco después de arrancar (sin competir
	// con el arranque ni con el primer healthcheck).
	purgeFirstDelay = 10 * time.Second
	// purgeTimeout: plazo de cada DELETE.
	purgeTimeout = 30 * time.Second
	// purgeErrLogEvery: con la base caída se registra el primer fallo de la racha
	// y después uno de cada purgeErrLogEvery (uno al día con la pasada horaria).
	purgeErrLogEvery = 24
)

// sessionPurger es lo que el bucle necesita del almacén (*store.Store; las
// pruebas usan un doble).
type sessionPurger interface {
	PurgeExpiredSessions(ctx context.Context, now time.Time) (int64, error)
}

// purgeLoop llama a PurgeExpiredSessions(now()) al recibir de first (una vez) y en
// cada tick de ticks, hasta que se cancela ctx (también corta una pasada en
// curso). Un error nunca detiene el bucle. Solo registra recuentos y errores, nunca
// ids ni tokens. En producción first = time.After(purgeFirstDelay) y ticks = un
// time.Ticker de purgeInterval; las pruebas pasan canales propios y un reloj fijo.
func purgeLoop(ctx context.Context, p sessionPurger, now func() time.Time, first, ticks <-chan time.Time) {
	failures := 0
	for {
		select {
		case <-ctx.Done():
			return
		case <-first:
			first = nil // un canal nil nunca está listo: solo una vez
		case <-ticks:
		}
		failures = purgeOnce(ctx, p, now, failures)
	}
}

// purgeOnce hace una pasada y devuelve la racha de fallos seguidos actualizada.
func purgeOnce(ctx context.Context, p sessionPurger, now func() time.Time, failures int) int {
	pctx, cancel := context.WithTimeout(ctx, purgeTimeout)
	n, err := p.PurgeExpiredSessions(pctx, now())
	cancel()
	if err != nil {
		if ctx.Err() != nil {
			return failures // apagado ordenado: no es un fallo
		}
		failures++
		if failures == 1 || failures%purgeErrLogEvery == 0 {
			slog.Warn("purga de sesiones: falló; se reintentará en la próxima pasada",
				"fallos_seguidos", failures, "err", err)
		}
		return failures
	}
	if failures > 0 {
		slog.Info("purga de sesiones: la base vuelve a responder", "fallos_seguidos", failures)
	}
	slog.Info("purga de sesiones caducadas", "borradas", n)
	return 0
}
