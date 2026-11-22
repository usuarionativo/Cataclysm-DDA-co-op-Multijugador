package main

import (
	"flag"
	"fmt"
	"io"
	"strings"
	"time"

	"github.com/cdda-coop/infra/gateway/internal/config"
	"github.com/cdda-coop/infra/gateway/internal/ids"
	"github.com/cdda-coop/infra/gateway/internal/ticket"
)

const verifyUsage = "FAIL usage: verify-ticket --world <uuid> < ticket"

// runVerifyTicket implementa "gateway verify-ticket --world <uuid>": lee UN
// ticket de stdin (se quita como mucho un salto de línea final, "\n" o
// "\r\n"; nada más), lo verifica con TICKET_SECRET (getenv) y el reloj now, e
// imprime en stdout una sola línea:
//
//	OK acc=<uuid> wld=<uuid> chr=<uuid|null> exp=<unix>
//	FAIL <malformed|bad_signature|expired|wrong_world>
//	FAIL usage: ...    /    FAIL config: ...
//
// Devuelve 0 si es válido y 1 en cualquier otro caso. Nunca imprime el ticket
// ni el secreto, y no toca PostgreSQL ni Redis (solo necesita TICKET_SECRET).
func runVerifyTicket(args []string, stdin io.Reader, stdout io.Writer, getenv func(string) string, now time.Time) int {
	fail := func(msg string) int {
		fmt.Fprintln(stdout, msg)
		return 1
	}
	fs := flag.NewFlagSet("verify-ticket", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	world := fs.String("world", "", "uuid del mundo")
	if err := fs.Parse(args); err != nil || fs.NArg() != 0 || !ids.IsCanonicalUUID(*world) {
		return fail(verifyUsage)
	}
	secret := getenv("TICKET_SECRET")
	if len(secret) < config.MinSecretLen {
		return fail("FAIL config: TICKET_SECRET missing or shorter than 32 characters")
	}

	// Lee como mucho MaxTicketLen + 2 ("\r\n") + 1 byte: lo que pase de ahí ya
	// es demasiado largo y Verify lo rechazará como malformed.
	b, err := io.ReadAll(io.LimitReader(stdin, ticket.MaxTicketLen+3))
	if err != nil {
		return fail("FAIL malformed")
	}
	tok := string(b)
	if strings.HasSuffix(tok, "\r\n") {
		tok = tok[:len(tok)-2]
	} else if strings.HasSuffix(tok, "\n") {
		tok = tok[:len(tok)-1]
	}

	p, err := ticket.Verify([]byte(secret), tok, now, *world)
	if err != nil {
		return fail("FAIL " + ticket.Reason(err))
	}
	chr := "null"
	if p.Chr != nil {
		chr = *p.Chr
	}
	fmt.Fprintf(stdout, "OK acc=%s wld=%s chr=%s exp=%d\n", p.Acc, p.Wld, chr, p.Exp)
	return 0
}
