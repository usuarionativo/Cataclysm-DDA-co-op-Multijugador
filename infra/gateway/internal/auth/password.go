// Package auth contiene las reglas de cuenta (usuario y contraseña) y el hash
// de contraseñas con argon2id en formato PHC.
package auth

import (
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"errors"
	"fmt"
	"regexp"
	"strconv"
	"strings"
	"unicode/utf8"

	"golang.org/x/crypto/argon2"
)

// Parámetros globales de argon2id (plan, Global Constraints).
const (
	argonTime    uint32 = 1
	argonMemory  uint32 = 64 * 1024 // KiB = 64 MiB
	argonThreads uint8  = 4
	argonKeyLen  uint32 = 32
	saltLen             = 16
)

// Límites al LEER un hash PHC: un hash manipulado en la base no puede hacer
// que una verificación reserve memoria o CPU desmesuradas ni que argon2 entre
// en pánico (t=0 o p=0).
const (
	maxMemoryKiB = 128 * 1024 // 128 MiB (producción usa 64 MiB)
	maxTime      = 3          // producción usa 1
	maxThreads   = 16
	minSaltLen   = 8
	maxSaltLen   = 64
	minKeyLen    = 16
	maxKeyLen    = 64
)

// Longitud de la contraseña en CARACTERES (runas Unicode), no en bytes.
const (
	MinPasswordRunes = 8
	MaxPasswordRunes = 128
)

// ErrMalformedHash indica un hash PHC mal formado o con un algoritmo,
// versión o parámetros no soportados. No incluye el hash.
var ErrMalformedHash = errors.New("auth: hash de contraseña mal formado o no soportado")

var b64 = base64.RawStdEncoding.Strict()

// HashPassword devuelve el hash argon2id de pw en formato PHC:
// $argon2id$v=19$m=65536,t=1,p=4$<sal>$<hash> (base64 estándar sin relleno),
// con 16 bytes de sal de crypto/rand.
func HashPassword(pw string) (string, error) {
	salt := make([]byte, saltLen)
	if _, err := rand.Read(salt); err != nil {
		return "", fmt.Errorf("auth: generar sal: %w", err)
	}
	return hashWithParams(pw, salt, argonTime, argonMemory, argonThreads, argonKeyLen), nil
}

func hashWithParams(pw string, salt []byte, t, m uint32, p uint8, keyLen uint32) string {
	key := argon2.IDKey([]byte(pw), salt, t, m, p, keyLen)
	return fmt.Sprintf("$argon2id$v=%d$m=%d,t=%d,p=%d$%s$%s",
		argon2.Version, m, t, p, b64.EncodeToString(salt), b64.EncodeToString(key))
}

// VerifyPassword comprueba pw contra un hash PHC argon2id usando los
// parámetros escritos EN el hash. Devuelve (false, nil) si la contraseña no
// coincide y (false, ErrMalformedHash) si el hash no es válido o no está
// soportado. La comparación final es en tiempo constante.
func VerifyPassword(pw, phc string) (bool, error) {
	ph, err := parsePHC(phc)
	if err != nil {
		return false, err
	}
	key := argon2.IDKey([]byte(pw), ph.salt, ph.t, ph.m, ph.p, uint32(len(ph.key)))
	return subtle.ConstantTimeCompare(key, ph.key) == 1, nil
}

type phcHash struct {
	m, t      uint32
	p         uint8
	salt, key []byte
}

// parsePHC acepta exactamente "$argon2id$v=19$m=<n>,t=<n>,p=<n>$<sal>$<hash>".
func parsePHC(s string) (phcHash, error) {
	var ph phcHash
	parts := strings.Split(s, "$")
	if len(parts) != 6 || parts[0] != "" || parts[1] != "argon2id" || parts[2] != "v=19" {
		return ph, ErrMalformedHash
	}
	params := strings.Split(parts[3], ",")
	if len(params) != 3 {
		return ph, ErrMalformedHash
	}
	m, ok1 := parseParam(params[0], "m=", maxMemoryKiB)
	t, ok2 := parseParam(params[1], "t=", maxTime)
	p, ok3 := parseParam(params[2], "p=", maxThreads)
	if !ok1 || !ok2 || !ok3 || t < 1 || p < 1 || m < 8*p {
		return ph, ErrMalformedHash
	}
	// Longitudes codificadas antes de decodificar: no reservar por campos enormes.
	if len(parts[4]) > b64.EncodedLen(maxSaltLen) {
		return ph, ErrMalformedHash
	}
	salt, err := b64.DecodeString(parts[4])
	if err != nil || len(salt) < minSaltLen || len(salt) > maxSaltLen {
		return ph, ErrMalformedHash
	}
	if len(parts[5]) > b64.EncodedLen(maxKeyLen) {
		return ph, ErrMalformedHash
	}
	key, err := b64.DecodeString(parts[5])
	if err != nil || len(key) < minKeyLen || len(key) > maxKeyLen {
		return ph, ErrMalformedHash
	}
	return phcHash{m: m, t: t, p: uint8(p), salt: salt, key: key}, nil
}

// parseParam lee "<prefijo><entero decimal sin signo>" con valor <= max.
func parseParam(s, prefix string, max uint64) (uint32, bool) {
	if !strings.HasPrefix(s, prefix) {
		return 0, false
	}
	v, err := strconv.ParseUint(s[len(prefix):], 10, 32)
	if err != nil || v > max {
		return 0, false
	}
	return uint32(v), true
}

var usernameRe = regexp.MustCompile(`^[a-z0-9_]{3,32}$`)

// NormalizeUsername pasa a minúsculas SOLO las letras ASCII A-Z y comprueba
// ^[a-z0-9_]{3,32}$. Cualquier carácter no ASCII (ñ, ſ, el signo Kelvin K,
// letras de ancho completo, espacios de ancho cero...) hace que se rechace: no
// se usa strings.ToLower ni plegado Unicode, que convertirían algunos de esos
// caracteres en letras ASCII y permitirían cuentas "parecidas". Los espacios
// no se recortan: " ana" es inválido.
func NormalizeUsername(s string) (string, bool) {
	if len(s) > 32 {
		return "", false
	}
	b := []byte(s)
	for i, c := range b {
		if c >= 'A' && c <= 'Z' {
			b[i] = c + ('a' - 'A')
		}
	}
	out := string(b)
	if !usernameRe.MatchString(out) {
		return "", false
	}
	return out, true
}

// ValidPassword: UTF-8 válido y entre 8 y 128 caracteres (runas), espacios
// incluidos. No se normaliza (ni NFC ni recorte): se hashea tal cual llega.
// 128 runas son como mucho 512 bytes.
func ValidPassword(pw string) bool {
	if !utf8.ValidString(pw) {
		return false
	}
	n := utf8.RuneCountInString(pw)
	return n >= MinPasswordRunes && n <= MaxPasswordRunes
}
