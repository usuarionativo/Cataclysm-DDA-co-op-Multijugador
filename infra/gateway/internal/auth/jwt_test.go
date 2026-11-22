package auth

import (
	"crypto/hmac"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/base64"
	"encoding/json"
	"errors"
	"strings"
	"testing"
	"time"
)

var (
	testSecret = []byte(strings.Repeat("s", 32))
	testNow    = time.Date(2026, 11, 22, 12, 0, 0, 0, time.UTC)
)

const testAccount = "11111111-2222-4333-8444-555555555555"

var b64url = base64.RawURLEncoding

// craftToken firma a mano header.payload con la función MAC dada (nil = sin
// firma, para alg "none"). Permite construir tokens que la librería no emitiría.
func craftToken(t *testing.T, header, claims map[string]any, mac func(msg []byte) []byte) string {
	t.Helper()
	h, err := json.Marshal(header)
	if err != nil {
		t.Fatal(err)
	}
	c, err := json.Marshal(claims)
	if err != nil {
		t.Fatal(err)
	}
	signing := b64url.EncodeToString(h) + "." + b64url.EncodeToString(c)
	sig := ""
	if mac != nil {
		sig = b64url.EncodeToString(mac([]byte(signing)))
	}
	return signing + "." + sig
}

func hs256(secret []byte) func([]byte) []byte {
	return func(msg []byte) []byte {
		m := hmac.New(sha256.New, secret)
		m.Write(msg)
		return m.Sum(nil)
	}
}

func validClaims() map[string]any {
	return map[string]any{
		"sub": testAccount,
		"iat": testNow.Unix(),
		"exp": testNow.Add(AccessTokenTTL).Unix(),
	}
}

func TestAccessTokenRoundTrip(t *testing.T) {
	tok, err := IssueAccessToken(testSecret, testAccount, testNow)
	if err != nil {
		t.Fatalf("IssueAccessToken: %v", err)
	}
	if strings.Count(tok, ".") != 2 {
		t.Fatalf("token %q no tiene 3 partes", tok)
	}
	// Header HS256/JWT y claims exactamente sub, iat, exp (15 min).
	parts := strings.Split(tok, ".")
	var hdr map[string]any
	hb, _ := b64url.DecodeString(parts[0])
	if err := json.Unmarshal(hb, &hdr); err != nil || hdr["alg"] != "HS256" {
		t.Fatalf("header = %s (%v), se esperaba alg HS256", hb, err)
	}
	var cl map[string]any
	cb, _ := b64url.DecodeString(parts[1])
	if err := json.Unmarshal(cb, &cl); err != nil {
		t.Fatal(err)
	}
	if len(cl) != 3 || cl["sub"] != testAccount ||
		int64(cl["iat"].(float64)) != testNow.Unix() ||
		int64(cl["exp"].(float64)) != testNow.Add(15*time.Minute).Unix() {
		t.Fatalf("claims = %s, se esperaba solo sub/iat/exp con 15 min", cb)
	}

	// Válido durante toda su vida (incluido el último segundo).
	for _, at := range []time.Time{testNow, testNow.Add(14*time.Minute + 59*time.Second)} {
		got, err := ParseAccessToken(testSecret, tok, at)
		if err != nil || got != testAccount {
			t.Fatalf("ParseAccessToken en %v = %q, %v", at, got, err)
		}
	}
	// Exactamente en exp ya no vale (leeway 0).
	if _, err := ParseAccessToken(testSecret, tok, testNow.Add(15*time.Minute)); err == nil {
		t.Fatal("token aceptado justo en exp: se esperaba expirado (leeway 0)")
	}
	// Otro secreto no lo valida.
	if _, err := ParseAccessToken([]byte(strings.Repeat("x", 32)), tok, testNow); err == nil {
		t.Fatal("token aceptado con otro secreto")
	}
}

func TestIssueAccessTokenRejectsBadInput(t *testing.T) {
	if _, err := IssueAccessToken(nil, testAccount, testNow); err == nil {
		t.Fatal("secreto vacío aceptado")
	}
	if _, err := IssueAccessToken(testSecret, "", testNow); err == nil {
		t.Fatal("account_id vacío aceptado")
	}
}

func TestAccessTokenExpired(t *testing.T) {
	tok, err := IssueAccessToken(testSecret, testAccount, testNow)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := ParseAccessToken(testSecret, tok, testNow.Add(16*time.Minute)); err == nil {
		t.Fatal("token aceptado 16 min después de emitirse")
	}
}

// Un token emitido "en el futuro" (iat > now) se rechaza: reloj desfasado.
func TestAccessTokenIssuedInFuture(t *testing.T) {
	tok, err := IssueAccessToken(testSecret, testAccount, testNow.Add(time.Minute))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := ParseAccessToken(testSecret, tok, testNow); err == nil {
		t.Fatal("token con iat en el futuro aceptado")
	}
}

func TestAccessTokenTamperedSignature(t *testing.T) {
	tok, err := IssueAccessToken(testSecret, testAccount, testNow)
	if err != nil {
		t.Fatal(err)
	}
	parts := strings.Split(tok, ".")

	// 1) Un carácter de la firma cambiado.
	sig := []byte(parts[2])
	if sig[0] == 'A' {
		sig[0] = 'B'
	} else {
		sig[0] = 'A'
	}
	bad := parts[0] + "." + parts[1] + "." + string(sig)
	if _, err := ParseAccessToken(testSecret, bad, testNow); err == nil {
		t.Fatal("firma alterada aceptada")
	}

	// 2) Payload cambiado (otro sub) con la firma original.
	other := validClaims()
	other["sub"] = "99999999-2222-4333-8444-555555555555"
	ob, _ := json.Marshal(other)
	swapped := parts[0] + "." + b64url.EncodeToString(ob) + "." + parts[2]
	if _, err := ParseAccessToken(testSecret, swapped, testNow); err == nil {
		t.Fatal("payload alterado aceptado con la firma original")
	}

	// 3) Firma vacía y basura variada.
	for _, junk := range []string{
		parts[0] + "." + parts[1] + ".",
		"", "a", "a.b", "a.b.c", "...", tok + ".extra", strings.Repeat("A", 2000),
	} {
		if _, err := ParseAccessToken(testSecret, junk, testNow); err == nil {
			t.Fatalf("token basura %q aceptado", junk)
		}
	}
}

// alg "none" (sin firma, y también con una firma cualquiera) se rechaza.
func TestAccessTokenAlgNone(t *testing.T) {
	for _, alg := range []string{"none", "None", "NONE"} {
		tok := craftToken(t, map[string]any{"alg": alg, "typ": "JWT"}, validClaims(), nil)
		if _, err := ParseAccessToken(testSecret, tok, testNow); err == nil {
			t.Fatalf("token con alg %q sin firma aceptado", alg)
		}
		tok = craftToken(t, map[string]any{"alg": alg, "typ": "JWT"}, validClaims(), hs256(testSecret))
		if _, err := ParseAccessToken(testSecret, tok, testNow); err == nil {
			t.Fatalf("token con alg %q y firma HS256 aceptado", alg)
		}
	}
}

// Otro algoritmo HMAC con el secreto correcto (HS384/HS512) se rechaza: solo
// vale HS256. Antes se comprueba que el mismo token con alg HS256 SÍ vale, para
// que la prueba no pase por un motivo ajeno al algoritmo.
func TestAccessTokenWrongAlg(t *testing.T) {
	good := craftToken(t, map[string]any{"alg": "HS256", "typ": "JWT"}, validClaims(), hs256(testSecret))
	if got, err := ParseAccessToken(testSecret, good, testNow); err != nil || got != testAccount {
		t.Fatalf("control HS256 hecho a mano rechazado: %q, %v", got, err)
	}
	hs512 := func(msg []byte) []byte {
		m := hmac.New(sha512.New, testSecret)
		m.Write(msg)
		return m.Sum(nil)
	}
	hs384 := func(msg []byte) []byte {
		m := hmac.New(sha512.New384, testSecret)
		m.Write(msg)
		return m.Sum(nil)
	}
	for alg, mac := range map[string]func([]byte) []byte{"HS512": hs512, "HS384": hs384} {
		tok := craftToken(t, map[string]any{"alg": alg, "typ": "JWT"}, validClaims(), mac)
		if _, err := ParseAccessToken(testSecret, tok, testNow); err == nil {
			t.Fatalf("token %s con el secreto correcto aceptado; solo vale HS256", alg)
		}
	}
	// RS256 con la firma HMAC del secreto (confusión de algoritmo clásica).
	tok := craftToken(t, map[string]any{"alg": "RS256", "typ": "JWT"}, validClaims(), hs256(testSecret))
	if _, err := ParseAccessToken(testSecret, tok, testNow); err == nil {
		t.Fatal("token RS256 aceptado")
	}
}

func TestAccessTokenMissingSub(t *testing.T) {
	for name, mutate := range map[string]func(map[string]any){
		"sin sub":       func(c map[string]any) { delete(c, "sub") },
		"sub vacío":     func(c map[string]any) { c["sub"] = "" },
		"sub número":    func(c map[string]any) { c["sub"] = 12345 },
		"sin exp":       func(c map[string]any) { delete(c, "exp") },
		"sin iat":       func(c map[string]any) { delete(c, "iat") },
		"exp pasado":    func(c map[string]any) { c["exp"] = testNow.Add(-time.Second).Unix() },
		"exp de cadena": func(c map[string]any) { c["exp"] = "mañana" },
	} {
		c := validClaims()
		mutate(c)
		tok := craftToken(t, map[string]any{"alg": "HS256", "typ": "JWT"}, c, hs256(testSecret))
		if got, err := ParseAccessToken(testSecret, tok, testNow); err == nil {
			t.Fatalf("%s: token aceptado (sub=%q)", name, got)
		}
	}
}

func TestRefreshTokenFormat(t *testing.T) {
	seen := map[string]bool{}
	for i := 0; i < 50; i++ {
		tok, hash, err := NewRefreshToken()
		if err != nil {
			t.Fatal(err)
		}
		raw, err := b64url.DecodeString(tok)
		if err != nil || len(raw) != 32 || len(tok) != 43 {
			t.Fatalf("refresh %q: %d bytes, err %v; se esperaban 32 bytes base64url sin relleno", tok, len(raw), err)
		}
		if hash != sha256.Sum256([]byte(tok)) || hash != HashRefreshToken(tok) {
			t.Fatal("el hash del refresh no es SHA-256 del token")
		}
		if seen[tok] {
			t.Fatal("refresh repetido")
		}
		seen[tok] = true
	}
}

func TestValidRefreshTokenFormat(t *testing.T) {
	tok, _, err := NewRefreshToken()
	if err != nil {
		t.Fatal(err)
	}
	if !ValidRefreshTokenFormat(tok) {
		t.Fatalf("refresh recién emitido %q rechazado", tok)
	}
	for _, bad := range []string{
		"", "abc", tok + "A", tok[:42], strings.Repeat("A", 44),
		strings.Replace(tok, tok[:1], "+", 1), // carácter fuera de base64url
		tok[:42] + "=", strings.Repeat("é", 22),
	} {
		if ValidRefreshTokenFormat(bad) {
			t.Fatalf("formato inválido %q aceptado", bad)
		}
	}
}

// Ruling 10: sub debe ser un UUID canónico (minúsculas, 8-4-4-4-12). Un token
// firmado con el secreto correcto pero con otro sub se rechaza como cualquier
// token inválido (RequireAuth → 401), antes de llegar a una consulta SQL.
func TestParseAccessTokenRejectsNonUUIDSub(t *testing.T) {
	// Control positivo: el mismo armado con un UUID canónico se acepta.
	tok := craftToken(t, map[string]any{"alg": "HS256", "typ": "JWT"}, validClaims(), hs256(testSecret))
	if got, err := ParseAccessToken(testSecret, tok, testNow); err != nil || got != testAccount {
		t.Fatalf("control positivo: %q, %v", got, err)
	}
	for _, sub := range []string{
		"admin",
		"1",
		"11111111-2222-4333-8444-55555555555",   // corto
		"11111111-2222-4333-8444-5555555555555", // largo
		"11111111222243338444555555555555",      // sin guiones
		"11111111-2222-4333-8444-55555555555G",  // no hex
		"11111111-2222-4333-8444-55555555555A",  // mayúscula: no canónico
		"AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE",  // todo en mayúsculas
		"{11111111-2222-4333-8444-555555555555}",
		" 11111111-2222-4333-8444-555555555555",
		"11111111-2222-4333-8444-555555555555\n",
		"11111111-2222-4333-8444-555555555555' or '1'='1",
	} {
		c := validClaims()
		c["sub"] = sub
		tok := craftToken(t, map[string]any{"alg": "HS256", "typ": "JWT"}, c, hs256(testSecret))
		if got, err := ParseAccessToken(testSecret, tok, testNow); err == nil || !errors.Is(err, ErrInvalidToken) {
			t.Fatalf("sub %q: aceptado (%q, %v)", sub, got, err)
		}
	}
	// IssueAccessToken tampoco firma un sub que no sea UUID canónico.
	if _, err := IssueAccessToken(testSecret, "admin", testNow); err == nil {
		t.Fatal("IssueAccessToken firmó un sub no UUID")
	}
}
