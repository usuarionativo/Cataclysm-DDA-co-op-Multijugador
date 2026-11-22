// Package ratelimit implementa el límite de peticiones del gateway sobre Redis
// con ventana fija.
//
// Esquema: cada clave lógica (p. ej. "ip:192.0.2.1") se cuenta en la clave de
// Redis Prefix + clave + ":" + floor(now/ventana), es decir, un contador por
// ventana de reloj. La ventana la decide el reloj inyectado (now), no el TTL de
// Redis; el TTL (2 ventanas) solo sirve para que Redis borre los contadores
// viejos. El INCR y el PEXPIRE van en UN script Lua (atómico): una caída
// entre los dos no puede dejar una clave sin TTL; además, si el script
// encuentra una clave huérfana sin TTL, se lo pone. Una clave sin TTL no
// bloquearía a nadie (el número de ventana forma parte de la clave: en la
// ventana siguiente se usa otra clave), solo dejaría memoria sin liberar.
//
// Compromiso conocido de la ventana fija: un cliente puede hacer `limit`
// intentos al final de una ventana y otros `limit` al principio de la
// siguiente (hasta 2× el límite en un intervalo corto alrededor del borde).
package ratelimit

import (
	"context"
	"errors"
	"fmt"
	"strconv"
	"time"

	"github.com/redis/go-redis/v9"
)

// DefaultPrefix es el prefijo de todas las claves en producción.
const DefaultPrefix = "rl:"

// DefaultTimeout limita cada llamada a Redis (derivado del contexto de la petición).
const DefaultTimeout = 750 * time.Millisecond

// incrScript: INCR y, si la clave no tiene TTL (nueva, o huérfana), PEXPIRE.
// Devuelve el contador tras incrementar. Atómico en Redis.
var incrScript = redis.NewScript(`
local n = redis.call('INCR', KEYS[1])
if redis.call('PTTL', KEYS[1]) < 0 then
  redis.call('PEXPIRE', KEYS[1], ARGV[1])
end
return n
`)

// Redis es un limitador de ventana fija. Seguro para uso concurrente.
type Redis struct {
	// Prefix se antepone a cada clave (DefaultPrefix; las pruebas usan uno único).
	Prefix string
	// Timeout de cada llamada a Redis (DefaultTimeout).
	Timeout time.Duration

	client *redis.Client
	now    func() time.Time
}

// New crea el limitador. now es el reloj que decide la ventana (time.Now en
// producción; las pruebas lo controlan).
func New(client *redis.Client, now func() time.Time) *Redis {
	return &Redis{Prefix: DefaultPrefix, Timeout: DefaultTimeout, client: client, now: now}
}

// bucket es el número de ventana de t.
func bucket(t time.Time, window time.Duration) int64 {
	return t.UnixNano() / int64(window)
}

// KeyFor devuelve la clave de Redis que cuenta key en la ventana actual.
func (r *Redis) KeyFor(key string, window time.Duration) string {
	return r.Prefix + key + ":" + strconv.FormatInt(bucket(r.now(), window), 10)
}

// Allow cuenta un intento con esa clave en la ventana actual y devuelve si
// cabe en limit, y cuánto falta para que acabe la ventana. Cualquier error de
// Redis (caído, timeout) se devuelve con allowed=false: el llamador debe
// rechazar la petición (503), nunca dejarla pasar.
func (r *Redis) Allow(ctx context.Context, key string, limit int, window time.Duration) (bool, time.Duration, error) {
	if limit < 1 || window < time.Second {
		return false, 0, fmt.Errorf("ratelimit: límite %d o ventana %v inválidos", limit, window)
	}
	now := r.now()
	b := bucket(now, window)
	retry := time.Unix(0, (b+1)*int64(window)).Sub(now)
	redisKey := r.Prefix + key + ":" + strconv.FormatInt(b, 10)

	ctx, cancel := context.WithTimeout(ctx, r.Timeout)
	defer cancel()
	n, err := incrScript.Run(ctx, r.client, []string{redisKey}, (2 * window).Milliseconds()).Int64()
	if err != nil {
		return false, retry, fmt.Errorf("ratelimit: redis: %w", err)
	}
	if n < 1 {
		return false, retry, errors.New("ratelimit: respuesta inesperada de redis")
	}
	return n <= int64(limit), retry, nil
}
