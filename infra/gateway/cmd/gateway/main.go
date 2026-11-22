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

	"github.com/cdda-coop/infra/gateway/internal/api"
	"github.com/cdda-coop/infra/gateway/internal/config"
	"github.com/cdda-coop/infra/gateway/internal/store"
)

func main() {
	os.Exit(run())
}

// allowAllLimiter deja pasar todas las peticiones.
// TEMPORAL (Task 4): solo para que el servicio arranque. La Task 7 lo sustituye
// por ratelimit.New (Redis, ventana fija) y este tipo debe desaparecer.
type allowAllLimiter struct{}

func (allowAllLimiter) Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, error) {
	return true, nil
}

func run() int {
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

	srv := &http.Server{
		Addr:              cfg.ListenAddr,
		Handler:           api.NewServer(cfg, st, allowAllLimiter{}, time.Now),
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
