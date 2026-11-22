package ticket

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"errors"
	"strings"
	"testing"
	"time"
)

var (
	tSecret = []byte("unit-test-ticket-secret-0123456789abcdef")
	tNow    = time.Unix(1795000000, 0).UTC()
)

const (
	tAcc   = "11111111-2222-4333-8444-555555555555"
	tWld   = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"
	tChr   = "99999999-8888-4777-8666-555555555555"
	tOther = "bbbbbbbb-cccc-4ddd-8eee-ffffffffffff"
)

var b64 = base64.RawURLEncoding

func strp(s string) *string { return &s }

// macB64 calcula base64url(HMAC-SHA256(secret, msg)) de forma independiente.
func macB64(secret []byte, msg string) string {
	m := hmac.New(sha256.New, secret)
	m.Write([]byte(msg))
	return b64.EncodeToString(m.Sum(nil))
}

// rawTicket firma un payload ARBITRARIO (bytes tal cual): permite construir
// tickets con firma válida y contenido que Sign nunca produciría.
func rawTicket(secret []byte, payload string) string {
	p := b64.EncodeToString([]byte(payload))
	return p + "." + macB64(secret, p)
}

func validPayload(chr *string) Payload {
	return Payload{Acc: tAcc, Wld: tWld, Chr: chr, Exp: tNow.Unix() + 60}
}

func wantErr(t *testing.T, what string, err, want error) {
	t.Helper()
	if !errors.Is(err, want) {
		t.Fatalf("%s: error = %v, se esperaba %v", what, err, want)
	}
}

func TestSignVerifyRoundTrip(t *testing.T) {
	for _, chr := range []*string{strp(tChr), nil} {
		p := validPayload(chr)
		tok := Sign(tSecret, p)
		got, err := Verify(tSecret, tok, tNow, tWld)
		if err != nil {
			t.Fatalf("Verify: %v", err)
		}
		if got.Acc != tAcc || got.Wld != tWld || got.Exp != p.Exp {
			t.Fatalf("payload = %+v", got)
		}
		if (chr == nil) != (got.Chr == nil) || (chr != nil && *got.Chr != *chr) {
			t.Fatalf("chr = %v, se esperaba %v", got.Chr, chr)
		}
		if strings.Count(tok, ".") != 1 || strings.ContainsAny(tok, "=+/ \n") {
			t.Fatalf("formato del ticket inesperado: %q", tok)
		}
	}
}

// El contrato con el motor C++: bytes exactos del payload (orden fijo de
// campos, JSON compacto) y firma = HMAC sobre el TEXTO payload_b64. El ticket
// esperado se calculó fuera de Go (openssl, ver informe de la Task 8).
func TestSignDeterministicFieldOrder(t *testing.T) {
	cases := []struct {
		chr         *string
		wantPayload string
		wantTicket  string
	}{
		{
			strp(tChr),
			`{"acc":"11111111-2222-4333-8444-555555555555","wld":"aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee","chr":"99999999-8888-4777-8666-555555555555","exp":1795000060}`,
			wantTicketWithChr,
		},
		{
			nil,
			`{"acc":"11111111-2222-4333-8444-555555555555","wld":"aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee","chr":null,"exp":1795000060}`,
			wantTicketNullChr,
		},
	}
	for _, tc := range cases {
		tok := Sign(tSecret, validPayload(tc.chr))
		p64, sig, _ := strings.Cut(tok, ".")
		raw, err := b64.DecodeString(p64)
		if err != nil {
			t.Fatal(err)
		}
		if string(raw) != tc.wantPayload {
			t.Fatalf("payload = %s\nse esperaba %s", raw, tc.wantPayload)
		}
		if sig != macB64(tSecret, p64) {
			t.Fatalf("la firma no es HMAC-SHA256 sobre el texto payload_b64")
		}
		if tok != tc.wantTicket {
			t.Fatalf("ticket = %s\nse esperaba %s", tok, tc.wantTicket)
		}
	}
}

func TestVerifyTamperedPayload(t *testing.T) {
	tok := Sign(tSecret, validPayload(strp(tChr)))
	p64, sig, _ := strings.Cut(tok, ".")
	// Otro payload perfectamente válido (otra cuenta) con la firma vieja.
	other := validPayload(strp(tChr))
	other.Acc = "11111111-2222-4333-8444-555555555556"
	p2, _, _ := strings.Cut(Sign(tSecret, other), ".")
	_, err := Verify(tSecret, p2+"."+sig, tNow, tWld)
	wantErr(t, "payload cambiado", err, ErrBadSignature)

	// Un solo byte del payload decodificado cambiado (exp 1795000060 → 1795000069).
	raw, _ := b64.DecodeString(p64)
	mod := []byte(string(raw))
	mod[len(mod)-2] = '9'
	_, err = Verify(tSecret, b64.EncodeToString(mod)+"."+sig, tNow, tWld)
	wantErr(t, "un byte del payload", err, ErrBadSignature)
}

func TestVerifyTamperedSignature(t *testing.T) {
	tok := Sign(tSecret, validPayload(nil))
	p64, sig, _ := strings.Cut(tok, ".")
	raw, _ := b64.DecodeString(sig)
	for i := range raw {
		mod := append([]byte(nil), raw...)
		mod[i] ^= 0x01
		_, err := Verify(tSecret, p64+"."+b64.EncodeToString(mod), tNow, tWld)
		wantErr(t, "byte de la firma alterado", err, ErrBadSignature)
	}
	// Firmado con otro secreto.
	_, err := Verify([]byte("another-secret-of-at-least-32-bytes!!"), tok, tNow, tWld)
	wantErr(t, "otro secreto", err, ErrBadSignature)
	// Firma truncada o alargada (base64 válido de otra longitud).
	_, err = Verify(tSecret, p64+"."+b64.EncodeToString(raw[:31]), tNow, tWld)
	wantErr(t, "firma de 31 bytes", err, ErrBadSignature)
	_, err = Verify(tSecret, p64+"."+b64.EncodeToString(append(raw, 0)), tNow, tWld)
	wantErr(t, "firma de 33 bytes", err, ErrBadSignature)
	// Secreto vacío: nunca se acepta nada.
	_, err = Verify(nil, tok, tNow, tWld)
	wantErr(t, "secreto vacío", err, ErrBadSignature)
}

func TestVerifyExpired(t *testing.T) {
	p := validPayload(nil)
	tok := Sign(tSecret, p)
	exp := time.Unix(p.Exp, 0)
	// Límite exacto: now == exp ya está caducado.
	_, err := Verify(tSecret, tok, exp, tWld)
	wantErr(t, "now == exp", err, ErrExpired)
	_, err = Verify(tSecret, tok, exp.Add(time.Second), tWld)
	wantErr(t, "now > exp", err, ErrExpired)
	_, err = Verify(tSecret, tok, exp.Add(time.Hour), tWld)
	wantErr(t, "now >> exp", err, ErrExpired)
	// Un segundo antes (y medio segundo antes: se compara en segundos enteros) aún vale.
	if _, err := Verify(tSecret, tok, exp.Add(-time.Second), tWld); err != nil {
		t.Fatalf("exp - 1 s: %v", err)
	}
	if _, err := Verify(tSecret, tok, exp.Add(-500*time.Millisecond), tWld); err != nil {
		t.Fatalf("exp - 0,5 s: %v", err)
	}
	// Caducado Y de otro mundo: la caducidad se comprueba antes que el mundo.
	_, err = Verify(tSecret, tok, exp, tOther)
	wantErr(t, "caducado y de otro mundo", err, ErrExpired)
}

func TestVerifyWrongWorld(t *testing.T) {
	tok := Sign(tSecret, validPayload(strp(tChr)))
	for _, w := range []string{tOther, strings.ToUpper(tWld), "", "valle-muerto"} {
		_, err := Verify(tSecret, tok, tNow, w)
		wantErr(t, "mundo "+w, err, ErrWrongWorld)
	}
}

func TestVerifyMalformed(t *testing.T) {
	good := Sign(tSecret, validPayload(nil))
	p64, sig, _ := strings.Cut(good, ".")
	cases := map[string]string{
		"vacío":                      "",
		"sin punto":                  p64 + sig,
		"solo payload":               p64,
		"dos puntos":                 p64 + "." + sig + ".x",
		"punto doble":                p64 + ".." + sig,
		"payload vacío":              "." + sig,
		"firma vacía":                p64 + ".",
		"solo un punto":              ".",
		"carácter no base64url":      "*" + p64[1:] + "." + sig,
		"base64 estándar +":          strings.Replace(p64, p64[:1], "+", 1) + "." + sig,
		"relleno en la firma":        p64 + "." + sig + "=",
		"relleno en el payload":      p64 + "==." + sig,
		"salto de línea interno":     p64[:10] + "\n" + p64[10:] + "." + sig,
		"salto de línea final":       good + "\n",
		"CRLF final":                 good + "\r\n",
		"espacio":                    p64 + " ." + sig,
		"espacio inicial":            " " + good,
		"tabulador":                  p64 + "\t." + sig,
		"NUL":                        p64 + "\x00." + sig,
		"no ASCII":                   p64 + "é." + sig,
		"JSON roto con firma válida": rawTicket(tSecret, `{"acc":`),
		"payload binario firmado":    rawTicket(tSecret, "\xff\xfe\x00"),
	}
	for name, tok := range cases {
		_, err := Verify(tSecret, tok, tNow, tWld)
		wantErr(t, name, err, ErrMalformed)
	}
}

func TestVerifyChecksSignatureBeforeParsing(t *testing.T) {
	garbage := "esto no es JSON"
	tok := rawTicket(tSecret, garbage)
	_, err := Verify(tSecret, tok, tNow, tWld)
	wantErr(t, "basura con firma válida", err, ErrMalformed)

	p64, _, _ := strings.Cut(tok, ".")
	bad := p64 + "." + macB64([]byte("otro-secreto-cualquiera-de-32-bytes!!"), p64)
	_, err = Verify(tSecret, bad, tNow, tWld)
	wantErr(t, "basura con firma mala", err, ErrBadSignature)

	// Un payload válido de otro mundo y caducado pero con firma mala: firma primero.
	old := validPayload(nil)
	old.Exp = tNow.Unix() - 100
	p2, _, _ := strings.Cut(Sign(tSecret, old), ".")
	_, err = Verify(tSecret, p2+"."+macB64([]byte("otro-secreto-cualquiera-de-32-bytes!!"), p2), tNow, tOther)
	wantErr(t, "caducado + otro mundo + firma mala", err, ErrBadSignature)
}

func TestVerifyStrictPayload(t *testing.T) {
	const (
		acc = `"acc":"11111111-2222-4333-8444-555555555555"`
		wld = `"wld":"aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"`
		exp = `"exp":1795000060`
	)
	ok := `{` + acc + `,` + wld + `,"chr":null,` + exp + `}`
	if _, err := Verify(tSecret, rawTicket(tSecret, ok), tNow, tWld); err != nil {
		t.Fatalf("control positivo rechazado: %v", err)
	}
	cases := map[string]string{
		"campo desconocido":      `{` + acc + `,` + wld + `,"chr":null,` + exp + `,"x":1}`,
		"campo duplicado":        `{` + acc + `,` + acc + `,` + wld + `,"chr":null,` + exp + `}`,
		"falta chr":              `{` + acc + `,` + wld + `,` + exp + `}`,
		"falta exp":              `{` + acc + `,` + wld + `,"chr":null}`,
		"orden distinto":         `{` + wld + `,` + acc + `,"chr":null,` + exp + `}`,
		"espacios":               `{` + acc + `, ` + wld + `,"chr":null,` + exp + `}`,
		"salto de línea final":   ok + "\n",
		"uuid sin guiones":       `{"acc":"11111111222243338444555555555555",` + wld + `,"chr":null,` + exp + `}`,
		"uuid en mayúsculas":     `{"acc":"11111111-2222-4333-8444-55555555555A",` + wld + `,"chr":null,` + exp + `}`,
		"wld en mayúsculas":      `{` + acc + `,"wld":"AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE","chr":null,` + exp + `}`,
		"chr no canónico":        `{` + acc + `,` + wld + `,"chr":"99999999-8888-4777-8666-55555555555",` + exp + `}`,
		"chr vacío":              `{` + acc + `,` + wld + `,"chr":"",` + exp + `}`,
		"exp cadena":             `{` + acc + `,` + wld + `,"chr":null,"exp":"1795000060"}`,
		"exp decimal":            `{` + acc + `,` + wld + `,"chr":null,"exp":1795000060.0}`,
		"exp exponente":          `{` + acc + `,` + wld + `,"chr":null,"exp":1.79500006e9}`,
		"exp negativo":           `{` + acc + `,` + wld + `,"chr":null,"exp":-1}`,
		"exp con cero inicial":   `{` + acc + `,` + wld + `,"chr":null,"exp":01795000060}`,
		"exp desbordado":         `{` + acc + `,` + wld + `,"chr":null,"exp":99999999999999999999}`,
		"exp null":               `{` + acc + `,` + wld + `,"chr":null,"exp":null}`,
		"acc null":               `{"acc":null,` + wld + `,"chr":null,` + exp + `}`,
		"acc número":             `{"acc":1,` + wld + `,"chr":null,` + exp + `}`,
		"escape unicode en uuid": `{"acc":"1111111-2222-4333-8444-555555555555",` + wld + `,"chr":null,` + exp + `}`,
		"array":                  `[` + acc + `]`,
		"null":                   `null`,
	}
	for name, payload := range cases {
		_, err := Verify(tSecret, rawTicket(tSecret, payload), tNow, tWld)
		wantErr(t, name, err, ErrMalformed)
	}
}

// Base64 no canónico (bits sobrantes distintos de cero) en un payload
// correctamente firmado: el decodificador estricto lo rechaza.
func TestVerifyNonCanonicalBase64Payload(t *testing.T) {
	tok := Sign(tSecret, validPayload(nil))
	p64, _, _ := strings.Cut(tok, ".")
	mod, ok := nonCanonicalTail(p64)
	if !ok {
		t.Fatalf("el payload de control no tiene bits sobrantes (longitud %d)", len(p64))
	}
	_, err := Verify(tSecret, mod+"."+macB64(tSecret, mod), tNow, tWld)
	wantErr(t, "base64 no canónico", err, ErrMalformed)
}

// Firma base64 no canónica: el último de los 43 caracteres lleva 2 bits
// sobrantes; ponerlos a 1 da un texto que un decodificador LAXO lee como los
// mismos 32 bytes de la firma válida. El contrato exige bad_signature.
func TestVerifyNonCanonicalBase64Signature(t *testing.T) {
	for _, chr := range []*string{strp(tChr), nil} {
		tok := Sign(tSecret, validPayload(chr))
		if _, err := Verify(tSecret, tok, tNow, tWld); err != nil {
			t.Fatalf("control positivo: %v", err)
		}
		p64, sig, _ := strings.Cut(tok, ".")
		mod, ok := nonCanonicalTail(sig)
		if !ok || mod == sig {
			t.Fatalf("la firma de %d caracteres no tiene bits sobrantes", len(sig))
		}
		laxWant, _ := base64.RawURLEncoding.DecodeString(sig)
		laxGot, err := base64.RawURLEncoding.DecodeString(mod)
		if err != nil || string(laxGot) != string(laxWant) {
			t.Fatalf("la variante no decodifica (laxo) a los mismos bytes: %v", err)
		}
		_, err = Verify(tSecret, p64+"."+mod, tNow, tWld)
		wantErr(t, "firma no canónica", err, ErrBadSignature)
	}
}

func TestVerifyMaxLength(t *testing.T) {
	tok := Sign(tSecret, validPayload(nil))
	// Sin el tope esto sería una firma mala; con el tope es malformado antes de
	// calcular nada.
	long := tok + strings.Repeat("A", MaxTicketLen-len(tok)+1)
	if len(long) != MaxTicketLen+1 {
		t.Fatalf("longitud %d", len(long))
	}
	_, err := Verify(tSecret, long, tNow, tWld)
	wantErr(t, "1025 bytes", err, ErrMalformed)
	exact := tok + strings.Repeat("A", MaxTicketLen-len(tok))
	_, err = Verify(tSecret, exact, tNow, tWld)
	wantErr(t, "1024 bytes", err, ErrBadSignature)
	_, err = Verify(tSecret, strings.Repeat("A", 1<<20)+"."+"B", tNow, tWld)
	wantErr(t, "1 MiB", err, ErrMalformed)
}

func TestNewPayloadLifetime(t *testing.T) {
	now := time.Unix(1795000000, 999_000_000)
	p := NewPayload(tAcc, tWld, nil, now)
	if p.Exp != 1795000060 || Lifetime != 60*time.Second {
		t.Fatalf("exp = %d (Lifetime %v), se esperaba now + 60", p.Exp, Lifetime)
	}
}

func TestReason(t *testing.T) {
	for err, want := range map[error]string{
		nil:             "ok",
		ErrMalformed:    "malformed",
		ErrBadSignature: "bad_signature",
		ErrExpired:      "expired",
		ErrWrongWorld:   "wrong_world",
	} {
		if got := Reason(err); got != want {
			t.Errorf("Reason(%v) = %q, se esperaba %q", err, got, want)
		}
	}
	if Reason(errors.New("otro")) != "error" {
		t.Error("error desconocido")
	}
}

// Los errores nunca incluyen el secreto ni el ticket.
func TestErrorsDoNotLeak(t *testing.T) {
	tok := Sign(tSecret, validPayload(nil))
	for _, in := range []string{tok, tok + "x", "basura", rawTicket(tSecret, "x")} {
		for _, now := range []time.Time{tNow, tNow.Add(time.Hour)} {
			_, err := Verify(tSecret, in, now, tOther)
			if err == nil {
				t.Fatalf("aceptado: %q", in)
			}
			msg := err.Error()
			p64, _, _ := strings.Cut(tok, ".")
			if strings.Contains(msg, string(tSecret)) || strings.Contains(msg, p64) {
				t.Fatalf("el error filtra datos: %q", msg)
			}
		}
	}
}
