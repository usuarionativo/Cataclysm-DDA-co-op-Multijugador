// Package ticket firma y verifica el ticket de entrada al motor (I2).
//
// Formato (cdda-join-ticket-v1):
//
//	ticket      = payload_b64 "." sig_b64
//	payload_b64 = base64url SIN relleno (RFC 4648 §5) de los bytes del payload
//	sig_b64     = base64url SIN relleno de HMAC-SHA256(secret, payload_b64)
//
// La firma se calcula sobre el TEXTO ASCII payload_b64 tal cual viaja (no
// sobre el JSON decodificado): quien verifica NUNCA re-serializa nada.
//
// El payload es JSON compacto con orden FIJO de campos, y debe ajustarse
// exactamente a esta gramática (cualquier otra cosa es ErrMalformed):
//
//	{"acc":"<uuid>","wld":"<uuid>","chr":null,"exp":<n>}
//	{"acc":"<uuid>","wld":"<uuid>","chr":"<uuid>","exp":<n>}
//
// con <uuid> canónico (36 caracteres, hex en minúsculas, 8-4-4-4-12) y <n>
// entero decimal sin signo, sin ceros a la izquierda, que quepa en int64
// (segundos Unix). Sin espacios, sin campos extra, sin escapes.
//
// Orden de verificación (Verify):
//  1. Estructura: 1..MaxTicketLen bytes, exactamente un '.', ambas partes no
//     vacías y solo con [A-Za-z0-9_-] (sin '=', espacios ni saltos) → si no,
//     ErrMalformed.
//  2. Firma: sig_b64 debe decodificar (estricto) a 32 bytes iguales, en tiempo
//     constante, a HMAC-SHA256(secret, payload_b64) → si no, ErrBadSignature.
//     Nada del payload se interpreta antes de este paso.
//  3. Payload: base64url estricto (bits sobrantes a cero) y gramática exacta
//     → si no, ErrMalformed.
//  4. Caducidad: now_unix >= exp → ErrExpired (now == exp ya está caducado).
//  5. Mundo: wld != wantWorld → ErrWrongWorld.
//
// El ticket NO es de un solo uso: vale hasta exp (Lifetime = 60 s).
package ticket

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"errors"
	"regexp"
	"strconv"
	"strings"
	"time"
)

const (
	// Lifetime es la vida de un ticket desde que se emite.
	Lifetime = 60 * time.Second
	// MaxTicketLen es la longitud máxima (bytes) que Verify acepta procesar.
	// Un ticket legítimo mide 203 (chr null) o 248 bytes (exp de 10 dígitos).
	MaxTicketLen = 1024
	sigLen       = sha256.Size
)

// Errores de Verify, distinguibles con errors.Is. Nunca incluyen el ticket ni
// el secreto.
var (
	ErrMalformed    = errors.New("ticket: malformed")
	ErrBadSignature = errors.New("ticket: bad signature")
	ErrExpired      = errors.New("ticket: expired")
	ErrWrongWorld   = errors.New("ticket: wrong world")
)

// Payload es el contenido firmado. Acc y Wld son UUID canónicos; Chr es nil si
// la cuenta aún no tiene personaje vivo en ese mundo; Exp en segundos Unix.
type Payload struct {
	Acc string
	Wld string
	Chr *string
	Exp int64
}

var enc = base64.RawURLEncoding.Strict()

// NewPayload construye el payload con Exp = now (segundos Unix, truncado) + 60.
func NewPayload(acc, wld string, chr *string, now time.Time) Payload {
	return Payload{Acc: acc, Wld: wld, Chr: chr, Exp: now.Unix() + int64(Lifetime/time.Second)}
}

// Marshal devuelve los bytes canónicos del payload (orden fijo, compacto).
// No valida: con Acc/Wld/Chr que no sean UUID canónicos, el ticket resultante
// lo rechazará Verify como ErrMalformed.
func (p Payload) Marshal() []byte {
	chr := "null"
	if p.Chr != nil {
		chr = `"` + *p.Chr + `"`
	}
	return []byte(`{"acc":"` + p.Acc + `","wld":"` + p.Wld + `","chr":` + chr + `,"exp":` + strconv.FormatInt(p.Exp, 10) + `}`)
}

// Sign devuelve el ticket de p firmado con secret. secret no puede estar vacío
// (la configuración exige >= 32 caracteres): un secreto vacío es un error de
// programación y provoca un pánico.
func Sign(secret []byte, p Payload) string {
	if len(secret) == 0 {
		panic("ticket: secreto vacío")
	}
	p64 := enc.EncodeToString(p.Marshal())
	return p64 + "." + enc.EncodeToString(mac(secret, p64))
}

func mac(secret []byte, p64 string) []byte {
	m := hmac.New(sha256.New, secret)
	m.Write([]byte(p64))
	return m.Sum(nil)
}

const uuidRe = `[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}`

var payloadRe = regexp.MustCompile(`^\{"acc":"(` + uuidRe + `)","wld":"(` + uuidRe + `)","chr":(null|"` + uuidRe + `"),"exp":(0|[1-9][0-9]{0,18})\}$`)

// isB64URL: no vacío y solo [A-Za-z0-9_-]. Hace falta además del decodificador
// estricto porque encoding/base64 ignora '\r' y '\n'.
func isB64URL(s string) bool {
	if s == "" {
		return false
	}
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !(c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '-' || c == '_') {
			return false
		}
	}
	return true
}

// Verify comprueba tok con el reloj now para el mundo wantWorld y devuelve su
// payload. El orden de las comprobaciones está en la documentación del paquete.
func Verify(secret []byte, tok string, now time.Time, wantWorld string) (Payload, error) {
	if len(tok) == 0 || len(tok) > MaxTicketLen || strings.Count(tok, ".") != 1 {
		return Payload{}, ErrMalformed
	}
	p64, s64, _ := strings.Cut(tok, ".")
	if !isB64URL(p64) || !isB64URL(s64) {
		return Payload{}, ErrMalformed
	}

	// Firma ANTES de mirar el payload.
	if len(secret) == 0 {
		return Payload{}, ErrBadSignature
	}
	sig, err := enc.DecodeString(s64)
	if err != nil || len(sig) != sigLen || !hmac.Equal(sig, mac(secret, p64)) {
		return Payload{}, ErrBadSignature
	}

	raw, err := enc.DecodeString(p64)
	if err != nil {
		return Payload{}, ErrMalformed
	}
	m := payloadRe.FindSubmatch(raw)
	if m == nil {
		return Payload{}, ErrMalformed
	}
	exp, err := strconv.ParseInt(string(m[4]), 10, 64)
	if err != nil {
		return Payload{}, ErrMalformed
	}
	p := Payload{Acc: string(m[1]), Wld: string(m[2]), Exp: exp}
	if c := string(m[3]); c != "null" {
		c = strings.Trim(c, `"`)
		p.Chr = &c
	}

	if now.Unix() >= p.Exp {
		return Payload{}, ErrExpired
	}
	if p.Wld != wantWorld {
		return Payload{}, ErrWrongWorld
	}
	return p, nil
}

// Reason es el nombre corto estable de un resultado de Verify: "ok",
// "malformed", "bad_signature", "expired", "wrong_world" ("error" para
// cualquier otro). Es el vocabulario de testdata/ticket_vectors.json y de la
// salida de "gateway verify-ticket".
func Reason(err error) string {
	switch {
	case err == nil:
		return "ok"
	case errors.Is(err, ErrMalformed):
		return "malformed"
	case errors.Is(err, ErrBadSignature):
		return "bad_signature"
	case errors.Is(err, ErrExpired):
		return "expired"
	case errors.Is(err, ErrWrongWorld):
		return "wrong_world"
	default:
		return "error"
	}
}
