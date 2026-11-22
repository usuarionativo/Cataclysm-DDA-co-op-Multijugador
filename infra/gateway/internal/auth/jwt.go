package auth

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"errors"
	"fmt"
	"time"

	"github.com/golang-jwt/jwt/v5"

	"github.com/cdda-coop/infra/gateway/internal/ids"
)

// Vidas de los tokens (plan, Global Constraints).
const (
	AccessTokenTTL  = 15 * time.Minute
	RefreshTokenTTL = 7 * 24 * time.Hour
)

// refreshTokenBytes: bytes aleatorios de un refresh; en base64url sin relleno
// son refreshTokenLen caracteres.
const (
	refreshTokenBytes = 32
	refreshTokenLen   = 43
)

// ErrInvalidToken: el token de acceso no es válido (firma, algoritmo, claims o
// caducidad). Nunca incluye el token.
var ErrInvalidToken = errors.New("auth: token de acceso inválido")

var refreshEncoding = base64.RawURLEncoding.Strict()

// IssueAccessToken firma un JWT HS256 con claims sub = accountID, iat = now y
// exp = now + 15 min (y nada más).
func IssueAccessToken(secret []byte, accountID string, now time.Time) (string, error) {
	if len(secret) == 0 {
		return "", errors.New("auth: secreto JWT vacío")
	}
	if !ids.IsCanonicalUUID(accountID) {
		return "", errors.New("auth: account_id no es un UUID canónico")
	}
	claims := jwt.RegisteredClaims{
		Subject:   accountID,
		IssuedAt:  jwt.NewNumericDate(now),
		ExpiresAt: jwt.NewNumericDate(now.Add(AccessTokenTTL)),
	}
	tok, err := jwt.NewWithClaims(jwt.SigningMethodHS256, claims).SignedString(secret)
	if err != nil {
		return "", fmt.Errorf("auth: firmar el token: %w", err)
	}
	return tok, nil
}

// ParseAccessToken valida tok con el reloj now y devuelve el account_id (sub).
// Solo acepta HS256 (ni "none" ni otro HMAC ni algoritmos asimétricos), sin
// margen de reloj: exp <= now es caducado e iat > now se rechaza. Exige sub
// (UUID canónico en minúsculas; mayúsculas o cualquier otra forma se rechazan),
// exp e iat. Cualquier fallo devuelve un error que envuelve ErrInvalidToken.
func ParseAccessToken(secret []byte, tok string, now time.Time) (string, error) {
	if len(secret) == 0 {
		return "", fmt.Errorf("%w: secreto vacío", ErrInvalidToken)
	}
	parser := jwt.NewParser(
		jwt.WithValidMethods([]string{jwt.SigningMethodHS256.Alg()}),
		jwt.WithLeeway(0),
		jwt.WithTimeFunc(func() time.Time { return now }),
		jwt.WithExpirationRequired(),
		jwt.WithIssuedAt(),
	)
	var claims jwt.RegisteredClaims
	_, err := parser.ParseWithClaims(tok, &claims, func(t *jwt.Token) (any, error) {
		// Defensa en profundidad además de WithValidMethods.
		if t.Method != jwt.SigningMethodHS256 {
			return nil, errors.New("algoritmo no permitido")
		}
		return secret, nil
	})
	if err != nil {
		return "", fmt.Errorf("%w: %v", ErrInvalidToken, err)
	}
	if claims.Subject == "" {
		return "", fmt.Errorf("%w: falta sub", ErrInvalidToken)
	}
	// Ruling 10: sub es el id de la cuenta como UUID canónico (minúsculas,
	// la forma que emite IssueAccessToken desde id::text). Cualquier otra cosa
	// se rechaza aquí, antes de que llegue a una consulta SQL tipada.
	if !ids.IsCanonicalUUID(claims.Subject) {
		return "", fmt.Errorf("%w: sub no es un UUID canónico", ErrInvalidToken)
	}
	if claims.IssuedAt == nil {
		return "", fmt.Errorf("%w: falta iat", ErrInvalidToken)
	}
	return claims.Subject, nil
}

// NewRefreshToken genera un refresh opaco: 32 bytes de crypto/rand en base64url
// sin relleno (43 caracteres), y su SHA-256, que es lo único que se guarda.
func NewRefreshToken() (token string, hash [32]byte, err error) {
	b := make([]byte, refreshTokenBytes)
	if _, err := rand.Read(b); err != nil {
		return "", [32]byte{}, fmt.Errorf("auth: generar refresh: %w", err)
	}
	token = refreshEncoding.EncodeToString(b)
	return token, HashRefreshToken(token), nil
}

// HashRefreshToken es el SHA-256 del texto del refresh (lo que va a
// sessions.token_hash).
func HashRefreshToken(tok string) [32]byte {
	return sha256.Sum256([]byte(tok))
}

// ValidRefreshTokenFormat indica si tok tiene la forma de un refresh emitido
// por NewRefreshToken (43 caracteres base64url estrictos = 32 bytes). Permite
// rechazar basura sin consultar la base.
func ValidRefreshTokenFormat(tok string) bool {
	if len(tok) != refreshTokenLen {
		return false
	}
	b, err := refreshEncoding.DecodeString(tok)
	return err == nil && len(b) == refreshTokenBytes
}
