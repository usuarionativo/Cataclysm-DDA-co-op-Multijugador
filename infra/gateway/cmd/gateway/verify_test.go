package main

import (
	"bytes"
	"strings"
	"testing"
	"time"

	"github.com/cdda-coop/infra/gateway/internal/ticket"
)

const (
	cliSecret = "cli-test-ticket-secret-0123456789abcdef"
	cliAcc    = "11111111-2222-4333-8444-555555555555"
	cliWld    = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"
	cliChr    = "99999999-8888-4777-8666-555555555555"
	cliOther  = "bbbbbbbb-cccc-4ddd-8eee-ffffffffffff"
)

var cliNow = time.Unix(1795000000, 0)

func env(m map[string]string) func(string) string {
	return func(k string) string { return m[k] }
}

func runCLI(args []string, stdin string, getenv func(string) string) (int, string) {
	var out bytes.Buffer
	code := runVerifyTicket(args, strings.NewReader(stdin), &out, getenv, cliNow)
	return code, out.String()
}

func TestVerifyTicketCLI(t *testing.T) {
	goodEnv := env(map[string]string{"TICKET_SECRET": cliSecret})
	chr := cliChr
	withChr := ticket.Sign([]byte(cliSecret), ticket.NewPayload(cliAcc, cliWld, &chr, cliNow))
	nullChr := ticket.Sign([]byte(cliSecret), ticket.NewPayload(cliAcc, cliWld, nil, cliNow))
	expired := ticket.Sign([]byte(cliSecret), ticket.NewPayload(cliAcc, cliWld, nil, cliNow.Add(-61*time.Second)))
	otherSecret := ticket.Sign([]byte("a-different-secret-0123456789abcdef!!"), ticket.NewPayload(cliAcc, cliWld, nil, cliNow))

	cases := []struct {
		name   string
		args   []string
		stdin  string
		getenv func(string) string
		code   int
		out    string
	}{
		{"ok con chr y salto final", []string{"--world", cliWld}, withChr + "\n", goodEnv, 0,
			"OK acc=" + cliAcc + " wld=" + cliWld + " chr=" + cliChr + " exp=1795000060\n"},
		{"ok chr null sin salto", []string{"--world", cliWld}, nullChr, goodEnv, 0,
			"OK acc=" + cliAcc + " wld=" + cliWld + " chr=null exp=1795000060\n"},
		{"ok con CRLF final", []string{"-world=" + cliWld}, nullChr + "\r\n", goodEnv, 0,
			"OK acc=" + cliAcc + " wld=" + cliWld + " chr=null exp=1795000060\n"},
		{"dos saltos finales", []string{"--world", cliWld}, nullChr + "\n\n", goodEnv, 1, "FAIL malformed\n"},
		{"espacio final", []string{"--world", cliWld}, nullChr + " \n", goodEnv, 1, "FAIL malformed\n"},
		{"caducado", []string{"--world", cliWld}, expired + "\n", goodEnv, 1, "FAIL expired\n"},
		{"otro mundo", []string{"--world", cliOther}, withChr + "\n", goodEnv, 1, "FAIL wrong_world\n"},
		{"firma de otro secreto", []string{"--world", cliWld}, otherSecret, goodEnv, 1, "FAIL bad_signature\n"},
		{"basura", []string{"--world", cliWld}, "esto no es un ticket\n", goodEnv, 1, "FAIL malformed\n"},
		{"vacío", []string{"--world", cliWld}, "", goodEnv, 1, "FAIL malformed\n"},
		{"enorme", []string{"--world", cliWld}, strings.Repeat("A", 1<<20), goodEnv, 1, "FAIL malformed\n"},
		{"sin secreto", []string{"--world", cliWld}, withChr, env(nil), 1, "FAIL config: TICKET_SECRET missing or shorter than 32 characters\n"},
		{"secreto corto", []string{"--world", cliWld}, withChr, env(map[string]string{"TICKET_SECRET": strings.Repeat("x", 31)}), 1,
			"FAIL config: TICKET_SECRET missing or shorter than 32 characters\n"},
		{"sin --world", nil, withChr, goodEnv, 1, "FAIL usage: verify-ticket --world <uuid> < ticket\n"},
		{"--world vacío", []string{"--world", ""}, withChr, goodEnv, 1, "FAIL usage: verify-ticket --world <uuid> < ticket\n"},
		{"--world no uuid", []string{"--world", "valle-muerto"}, withChr, goodEnv, 1, "FAIL usage: verify-ticket --world <uuid> < ticket\n"},
		{"--world mayúsculas", []string{"--world", strings.ToUpper(cliWld)}, withChr, goodEnv, 1, "FAIL usage: verify-ticket --world <uuid> < ticket\n"},
		{"argumento de sobra", []string{"--world", cliWld, "extra"}, withChr, goodEnv, 1, "FAIL usage: verify-ticket --world <uuid> < ticket\n"},
		{"flag desconocida", []string{"--world", cliWld, "--secret", "x"}, withChr, goodEnv, 1, "FAIL usage: verify-ticket --world <uuid> < ticket\n"},
	}
	for _, tc := range cases {
		code, out := runCLI(tc.args, tc.stdin, tc.getenv)
		if code != tc.code || out != tc.out {
			t.Errorf("%s: código %d salida %q; se esperaba %d %q", tc.name, code, out, tc.code, tc.out)
		}
		// Nunca imprime el ticket ni el secreto.
		if strings.Contains(out, cliSecret) || (len(tc.stdin) > 20 && strings.Contains(out, strings.TrimSpace(tc.stdin))) {
			t.Errorf("%s: la salida filtra el ticket o el secreto: %q", tc.name, out)
		}
		if strings.Count(out, "\n") != 1 {
			t.Errorf("%s: se esperaba exactamente una línea: %q", tc.name, out)
		}
	}
}
