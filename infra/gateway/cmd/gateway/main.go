// Comando gateway: servidor HTTP de cuentas y tickets (I2).
package main

import (
	"context"
	"errors"
	"log/slog"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/redis/go-redis/v9"

	"github.com/cdda-coop/infra/gateway/internal/api"
	"github.com/cdda-coop/infra/gateway/internal/config"
	"github.com/cdda-coop/infra/gateway/internal/ratelimit"
	"github.com/cdda-coop/infra/gateway/internal/store"
)

func main() {
	os.Exit(run())
}

// newRedisClient crea el cliente de Redis del limitador desde REDIS_URL (la
// contraseña va en la URL). Tiempos cortos: si Redis no responde, las
// peticiones reciben 503 enseguida en vez de colgarse.
func newRedisClient(url string) (*redis.Client, error) {
	opts, err := redis.ParseURL(url)
	if err != nil {
		// El error de ParseURL podría citar partes de la URL: no se devuelve.
		return nil, errors.New("REDIS_URL no es una URL redis:// válida")
	}
	opts.DialTimeout = 500 * time.Millisecond
	opts.ReadTimeout = 500 * time.Millisecond
	opts.WriteTimeout = 500 * time.Millisecond
	opts.PoolTimeout = time.Second
	opts.ContextTimeoutEnabled = true // respeta el plazo del contexto de cada llamada
	opts.MaxRetries = 1
	// Por defecto go-redis reintenta el dial 5 veces con 100 ms de pausa: con
	// Redis caído cada petición tardaría ~0,5 s en recibir su 503.
	opts.DialerRetries = 1
	opts.DialerRetryTimeout = 50 * time.Millisecond
	return redis.NewClient(opts), nil
}

func run() int {
	// Subcomando sin servidor: va ANTES de config.Load, porque solo necesita
	// TICKET_SECRET (no DATABASE_URL, REDIS_URL, ...) y no toca la base ni Redis.
	if len(os.Args) > 1 && os.Args[1] == "verify-ticket" {
		return runVerifyTicket(os.Args[2:], os.Stdin, os.Stdout, os.Getenv, time.Now())
	}

	logger := slog.New(slog.NewTextHandler(os.Stderr, nil))
	slog.SetDefault(logger)

	cfg, err := config.Load()
	if err != nil {
		// El error nombra la variable, nunca su valor.
		slog.Error("configuración inválida", "err", err)
		return 1
	}

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()

	startCtx, cancel := context.WithTimeout(ctx, 15*time.Second)
	st, err := store.New(startCtx, cfg.DatabaseURL)
	cancel()
	if err != nil {
		slog.Error("no se pudo conectar a PostgreSQL", "err", err)
		return 1
	}
	defer st.Close()

	// Purga horaria de sesiones caducadas (purge.go). Se detiene con la señal de
	// apagado o al salir de run, y se espera a que termine ANTES de cerrar el pool
	// (los defer corren en orden inverso: este va antes que st.Close).
	purgeCtx, stopPurge := context.WithCancel(ctx)
	purgeTicker := time.NewTicker(purgeInterval)
	purgeDone := make(chan struct{})
	go func() {
		defer close(purgeDone)
		purgeLoop(purgeCtx, st, time.Now, time.After(purgeFirstDelay), purgeTicker.C)
	}()
	defer func() {
		stopPurge()
		purgeTicker.Stop()
		<-purgeDone
	}()

	rdb, err := newRedisClient(cfg.RedisURL)
	if err != nil {
		slog.Error("configuración inválida", "err", err)
		return 1
	}
	defer rdb.Close()
	// Redis NO es obligatorio para arrancar: si no responde, el gateway arranca
	// igual y responde 503 a todo (el límite falla cerrado) hasta que vuelva;
	// así no entra en un bucle de reinicios. compose ya espera a que Redis esté
	// sano antes de arrancar el gateway.
	pingCtx, pingCancel := context.WithTimeout(ctx, 2*time.Second)
	if err := rdb.Ping(pingCtx).Err(); err != nil {
		slog.Warn("Redis no responde al arrancar: se responderá 503 hasta que vuelva", "err", err)
	}
	pingCancel()

	srv := &http.Server{
		Addr:              cfg.ListenAddr,
		Handler:           api.NewServer(cfg, st, ratelimit.New(rdb, time.Now), time.Now),
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       10 * time.Second,
		WriteTimeout:      10 * time.Second,
		IdleTimeout:       60 * time.Second,
		MaxHeaderBytes:    8 << 10,
	}

	errc := make(chan error, 1)
	go func() {
		slog.Info("gateway escuchando", "addr", cfg.ListenAddr)
		errc <- srv.ListenAndServe()
	}()

	select {
	case err := <-errc:
		if !errors.Is(err, http.ErrServerClosed) {
			slog.Error("el servidor HTTP terminó", "err", err)
			return 1
		}
	case <-ctx.Done():
		slog.Info("señal recibida: apagado ordenado")
		shCtx, shCancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer shCancel()
		if err := srv.Shutdown(shCtx); err != nil {
			slog.Error("apagado incompleto", "err", err)
			return 1
		}
	}
	slog.Info("gateway detenido")
	return 0
}
