package ticket

import (
	"bytes"
	"encoding/json"
	"flag"
	"os"
	"strings"
	"testing"
	"time"
)

// Vectores de prueba compartidos con el motor C++ (I3). El archivo lo produce
// ESTE código de forma determinista:
//
//	go test ./internal/ticket -run TestVectorsFileUpToDate -update
//
// (en Docker: ver "make vectors" y docs/infra.md). TestVectorsFileUpToDate
// falla si el archivo commiteado no es byte a byte lo que genera el código.
var update = flag.Bool("update", false, "regenerar testdata/ticket_vectors.json")

const vectorsPath = "../../testdata/ticket_vectors.json"

const (
	wantTicketWithChr = "eyJhY2MiOiIxMTExMTExMS0yMjIyLTQzMzMtODQ0NC01NTU1NTU1NTU1NTUiLCJ3bGQiOiJhYWFhYWFhYS1iYmJiLTRjY2MtOGRkZC1lZWVlZWVlZWVlZWUiLCJjaHIiOiI5OTk5OTk5OS04ODg4LTQ3NzctODY2Ni01NTU1NTU1NTU1NTUiLCJleHAiOjE3OTUwMDAwNjB9.-hbpMbj9suk1DEcemtTu2aDykUplmrzlq-VUpKqpvg8"
	wantTicketNullChr = "eyJhY2MiOiIxMTExMTExMS0yMjIyLTQzMzMtODQ0NC01NTU1NTU1NTU1NTUiLCJ3bGQiOiJhYWFhYWFhYS1iYmJiLTRjY2MtOGRkZC1lZWVlZWVlZWVlZWUiLCJjaHIiOm51bGwsImV4cCI6MTc5NTAwMDA2MH0.G-yqxMjgKpGEymWn5ZSARiStOic7xKVBBI_jFggLgTU"
)

type vectorPayload struct {
	Acc string  `json:"acc"`
	Wld string  `json:"wld"`
	Chr *string `json:"chr"`
	Exp int64   `json:"exp"`
}

type vectorCase struct {
	Name      string         `json:"name"`
	Ticket    string         `json:"ticket"`
	WantWorld string         `json:"want_world"`
	Expect    string         `json:"expect"`
	Payload   *vectorPayload `json:"payload,omitempty"`
}

type vectorFile struct {
	Format          string       `json:"format"`
	Note            string       `json:"note"`
	Secret          string       `json:"secret"`
	Now             int64        `json:"now"`
	LifetimeSeconds int64        `json:"lifetime_seconds"`
	MaxTicketBytes  int          `json:"max_ticket_bytes"`
	Expect          []string     `json:"expect_values"`
	Cases           []vectorCase `json:"cases"`
}

// Secreto SOLO de prueba: público en el repositorio, nunca usarlo en un .env.
const vectorSecret = "TEST-ONLY-ticket-secret-NEVER-use-in-production-0123456789"

const (
	vNow   int64 = 1795000000
	vAcc         = "11111111-2222-4333-8444-555555555555"
	vWld         = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"
	vChr         = "99999999-8888-4777-8666-555555555555"
	vOther       = "bbbbbbbb-cccc-4ddd-8eee-ffffffffffff"
)

// nonCanonicalTail cambia el último carácter de un base64url sin relleno por
// otro con los bits sobrantes distintos de cero (mismo valor decodificado con
// un decodificador laxo). false si la longitud no deja bits sobrantes.
func nonCanonicalTail(s string) (string, bool) {
	const alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
	// Con longitud % 4 == 2 sobran 4 bits del último carácter; con 3, 2 bits.
	// Son los bits bajos: poner a 1 el bit 0 lo hace no canónico.
	if l := len(s) % 4; l != 2 && l != 3 {
		return "", false
	}
	v := strings.IndexByte(alphabet, s[len(s)-1])
	if v < 0 || v&1 == 1 {
		return "", false
	}
	return s[:len(s)-1] + string(alphabet[v|1]), true
}

func buildVectors() vectorFile {
	secret := []byte(vectorSecret)
	pl := func(chr *string, exp int64) Payload { return Payload{Acc: vAcc, Wld: vWld, Chr: chr, Exp: exp} }
	vp := func(p Payload) *vectorPayload {
		return &vectorPayload{Acc: p.Acc, Wld: p.Wld, Chr: p.Chr, Exp: p.Exp}
	}
	chr := vChr
	valid := pl(&chr, vNow+60)
	validNull := pl(nil, vNow+60)
	tokValid := Sign(secret, valid)
	tokNull := Sign(secret, validNull)
	p64, sig, _ := strings.Cut(tokValid, ".")
	n64, nsig, _ := strings.Cut(tokNull, ".")

	// Firma con el primer byte alterado (XOR 0x01) y recodificada.
	rawSig, _ := b64.DecodeString(sig)
	flipped := append([]byte(nil), rawSig...)
	flipped[0] ^= 0x01
	// Payload alterado (otra cuenta) con la firma vieja.
	tampered := valid
	tampered.Acc = "11111111-2222-4333-8444-555555555556"
	t64, _, _ := strings.Cut(Sign(secret, tampered), ".")
	otherSecret := []byte("another-secret-that-is-not-the-test-one-000")
	garbage := b64.EncodeToString([]byte("not json at all"))
	nonCanon, _ := nonCanonicalTail(n64)
	padded := b64.EncodeToString([]byte(`{"acc":"` + vAcc + `","wld":"` + vWld + `","chr":null,"exp":1795000060}`))
	paddedStd := padded + strings.Repeat("=", (4-len(padded)%4)%4)
	longPayload := `{"acc":"` + vAcc + `","wld":"` + vWld + `","chr":null,"exp":1795000060,"pad":"` + strings.Repeat("x", 800) + `"}`

	const (
		ok  = "ok"
		bad = "bad_signature"
		exp = "expired"
		ww  = "wrong_world"
		mal = "malformed"
	)
	payloadCase := func(name, payload string) vectorCase {
		return vectorCase{Name: name, Ticket: rawTicket(secret, payload), WantWorld: vWld, Expect: mal}
	}
	base := `"acc":"` + vAcc + `","wld":"` + vWld + `"`
	cases := []vectorCase{
		{Name: "valid_with_chr", Ticket: tokValid, WantWorld: vWld, Expect: ok, Payload: vp(valid)},
		{Name: "valid_chr_null", Ticket: tokNull, WantWorld: vWld, Expect: ok, Payload: vp(validNull)},
		{Name: "valid_one_second_left", Ticket: Sign(secret, pl(nil, vNow+1)), WantWorld: vWld, Expect: ok, Payload: vp(pl(nil, vNow+1))},
		{Name: "expired_exactly_at_exp", Ticket: Sign(secret, pl(nil, vNow)), WantWorld: vWld, Expect: exp},
		{Name: "expired_one_second_ago", Ticket: Sign(secret, pl(&chr, vNow-1)), WantWorld: vWld, Expect: exp},
		{Name: "expired_exp_zero", Ticket: Sign(secret, pl(nil, 0)), WantWorld: vWld, Expect: exp},
		{Name: "wrong_world", Ticket: tokValid, WantWorld: vOther, Expect: ww},
		{Name: "wrong_world_uppercase_want", Ticket: tokValid, WantWorld: strings.ToUpper(vWld), Expect: ww},
		{Name: "expired_and_wrong_world_reports_expired", Ticket: Sign(secret, pl(nil, vNow-5)), WantWorld: vOther, Expect: exp},
		{Name: "bad_signature_flipped_byte", Ticket: p64 + "." + b64.EncodeToString(flipped), WantWorld: vWld, Expect: bad},
		{Name: "bad_signature_other_secret", Ticket: Sign(otherSecret, valid), WantWorld: vWld, Expect: bad},
		{Name: "bad_signature_tampered_payload", Ticket: t64 + "." + sig, WantWorld: vWld, Expect: bad},
		{Name: "bad_signature_swapped_signature", Ticket: p64 + "." + nsig, WantWorld: vWld, Expect: bad},
		{Name: "bad_signature_truncated", Ticket: p64 + "." + b64.EncodeToString(rawSig[:31]), WantWorld: vWld, Expect: bad},
		{Name: "bad_signature_on_garbage_payload", Ticket: garbage + "." + macB64(otherSecret, garbage), WantWorld: vWld, Expect: bad},
		{Name: "bad_signature_on_expired_other_world", Ticket: Sign(otherSecret, pl(nil, vNow-5)), WantWorld: vOther, Expect: bad},
		{Name: "malformed_empty", Ticket: "", WantWorld: vWld, Expect: mal},
		{Name: "malformed_no_dot", Ticket: p64 + sig, WantWorld: vWld, Expect: mal},
		{Name: "malformed_two_dots", Ticket: p64 + "." + sig + ".x", WantWorld: vWld, Expect: mal},
		{Name: "malformed_empty_payload", Ticket: "." + sig, WantWorld: vWld, Expect: mal},
		{Name: "malformed_empty_signature", Ticket: p64 + ".", WantWorld: vWld, Expect: mal},
		{Name: "malformed_bad_base64_char", Ticket: "*" + p64[1:] + "." + sig, WantWorld: vWld, Expect: mal},
		{Name: "malformed_padding_on_signature", Ticket: p64 + "." + sig + "=", WantWorld: vWld, Expect: mal},
		{Name: "malformed_padding_on_payload_validly_signed", Ticket: paddedStd + "." + macB64(secret, paddedStd), WantWorld: vWld, Expect: mal},
		{Name: "malformed_trailing_newline", Ticket: tokValid + "\n", WantWorld: vWld, Expect: mal},
		{Name: "malformed_inner_newline", Ticket: p64[:20] + "\n" + p64[20:] + "." + sig, WantWorld: vWld, Expect: mal},
		{Name: "malformed_space", Ticket: p64 + " ." + sig, WantWorld: vWld, Expect: mal},
		{Name: "malformed_noncanonical_base64_payload_validly_signed", Ticket: nonCanon + "." + macB64(secret, nonCanon), WantWorld: vWld, Expect: mal},
		{Name: "malformed_too_long", Ticket: rawTicket(secret, longPayload), WantWorld: vWld, Expect: mal},
		{Name: "malformed_garbage_json_validly_signed", Ticket: garbage + "." + macB64(secret, garbage), WantWorld: vWld, Expect: mal},
		payloadCase("malformed_truncated_json_validly_signed", `{`+base+`,"chr":null,"exp":1795000060`),
		payloadCase("malformed_extra_field_validly_signed", `{`+base+`,"chr":null,"exp":1795000060,"role":"admin"}`),
		payloadCase("malformed_reordered_fields_validly_signed", `{"wld":"`+vWld+`","acc":"`+vAcc+`","chr":null,"exp":1795000060}`),
		payloadCase("malformed_whitespace_validly_signed", `{"acc": "`+vAcc+`","wld":"`+vWld+`","chr":null,"exp":1795000060}`),
		payloadCase("malformed_uppercase_uuid_validly_signed", `{"acc":"`+vAcc+`","wld":"`+strings.ToUpper(vWld)+`","chr":null,"exp":1795000060}`),
		payloadCase("malformed_exp_string_validly_signed", `{`+base+`,"chr":null,"exp":"1795000060"}`),
		payloadCase("malformed_exp_float_validly_signed", `{`+base+`,"chr":null,"exp":1795000060.0}`),
		payloadCase("malformed_exp_negative_validly_signed", `{`+base+`,"chr":null,"exp":-1}`),
		payloadCase("malformed_acc_null_validly_signed", `{"acc":null,"wld":"`+vWld+`","chr":null,"exp":1795000060}`),
		payloadCase("malformed_chr_missing_validly_signed", `{`+base+`,"exp":1795000060}`),
	}
	return vectorFile{
		Format: "cdda-join-ticket-v1",
		Note: "TEST-ONLY vectors generated by infra/gateway/internal/ticket (go test -run TestVectorsFileUpToDate -update). " +
			"The secret below is public and must never be used outside tests. For each case: Verify(secret, ticket, now, want_world) " +
			"must return expect; for expect=ok the decoded payload must equal payload. Ticket strings are used byte for byte (no trimming).",
		Secret:          vectorSecret,
		Now:             vNow,
		LifetimeSeconds: int64(Lifetime / time.Second),
		MaxTicketBytes:  MaxTicketLen,
		Expect:          []string{ok, mal, bad, exp, ww},
		Cases:           cases,
	}
}

func encodeVectors(t *testing.T, v vectorFile) []byte {
	t.Helper()
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	enc.SetIndent("", "  ")
	if err := enc.Encode(v); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func TestVectorsFileUpToDate(t *testing.T) {
	want := encodeVectors(t, buildVectors())
	if *update {
		if err := os.WriteFile(vectorsPath, want, 0o644); err != nil {
			t.Fatalf("escribir %s: %v", vectorsPath, err)
		}
		t.Logf("escrito %s (%d bytes)", vectorsPath, len(want))
	}
	got, err := os.ReadFile(vectorsPath)
	if err != nil {
		t.Fatalf("leer %s: %v", vectorsPath, err)
	}
	if !bytes.Equal(got, want) {
		t.Fatalf("%s no coincide con lo que genera el código: regenerarlo con -update (make vectors)", vectorsPath)
	}
}

// TestVectorsFile lee el archivo tal cual (como hará el motor C++) y comprueba
// cada caso contra Verify.
func TestVectorsFile(t *testing.T) {
	raw, err := os.ReadFile(vectorsPath)
	if err != nil {
		t.Fatalf("leer %s: %v", vectorsPath, err)
	}
	var v vectorFile
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&v); err != nil {
		t.Fatalf("decodificar: %v", err)
	}
	if len(v.Secret) < 32 || !strings.Contains(v.Secret, "TEST-ONLY") {
		t.Fatalf("el secreto de prueba debe medir >= 32 y estar marcado TEST-ONLY")
	}
	if v.LifetimeSeconds != 60 || v.MaxTicketBytes != MaxTicketLen {
		t.Fatalf("lifetime %d / max %d", v.LifetimeSeconds, v.MaxTicketBytes)
	}
	seen := map[string]bool{}
	names := map[string]bool{}
	for _, c := range v.Cases {
		if names[c.Name] {
			t.Fatalf("nombre de caso repetido %q", c.Name)
		}
		names[c.Name] = true
		seen[c.Expect] = true
		got, err := Verify([]byte(v.Secret), c.Ticket, time.Unix(v.Now, 0), c.WantWorld)
		if r := Reason(err); r != c.Expect {
			t.Errorf("%s: %s, se esperaba %s", c.Name, r, c.Expect)
			continue
		}
		if c.Expect == "ok" {
			if c.Payload == nil {
				t.Errorf("%s: caso ok sin payload", c.Name)
				continue
			}
			w := c.Payload
			if got.Acc != w.Acc || got.Wld != w.Wld || got.Exp != w.Exp ||
				(got.Chr == nil) != (w.Chr == nil) || (got.Chr != nil && *got.Chr != *w.Chr) {
				t.Errorf("%s: payload %+v, se esperaba %+v", c.Name, got, *w)
			}
		} else if c.Payload != nil {
			t.Errorf("%s: payload solo en casos ok", c.Name)
		}
	}
	for _, e := range v.Expect {
		if !seen[e] {
			t.Errorf("ningún caso con expect=%s", e)
		}
	}
	if len(v.Cases) < 20 {
		t.Fatalf("solo %d casos", len(v.Cases))
	}
}
