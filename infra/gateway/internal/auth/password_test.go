package auth

import (
	"encoding/base64"
	"strings"
	"testing"
)

func TestHashVerifyRoundTrip(t *testing.T) {
	for _, pw := range []string{"correcto caballo bateria", "ñandú-ñandú", "12345678", strings.Repeat("x", 128)} {
		h, err := HashPassword(pw)
		if err != nil {
			t.Fatalf("HashPassword: %v", err)
		}
		ok, err := VerifyPassword(pw, h)
		if err != nil || !ok {
			t.Fatalf("VerifyPassword(%q) = %v, %v; se esperaba true, nil", pw, ok, err)
		}
	}
}

func TestVerifyWrongPassword(t *testing.T) {
	h, err := HashPassword("contraseña-buena")
	if err != nil {
		t.Fatal(err)
	}
	for _, wrong := range []string{"contraseña-mala", "contraseña-buen", "contraseña-buena ", "Contraseña-buena", ""} {
		ok, err := VerifyPassword(wrong, h)
		if err != nil {
			t.Fatalf("VerifyPassword(%q): error inesperado %v", wrong, err)
		}
		if ok {
			t.Fatalf("VerifyPassword(%q) = true con un hash de otra contraseña", wrong)
		}
	}
}

func TestHashFormatIsPHCArgon2id(t *testing.T) {
	h, err := HashPassword("una contraseña")
	if err != nil {
		t.Fatal(err)
	}
	const prefix = "$argon2id$v=19$m=65536,t=1,p=4$"
	if !strings.HasPrefix(h, prefix) {
		t.Fatalf("hash %q no empieza por %q", h, prefix)
	}
	parts := strings.Split(strings.TrimPrefix(h, prefix), "$")
	if len(parts) != 2 {
		t.Fatalf("se esperaban sal$hash tras el prefijo: %q", h)
	}
	salt, err := base64.RawStdEncoding.DecodeString(parts[0])
	if err != nil || len(salt) != 16 {
		t.Fatalf("sal: %d bytes, err %v; se esperaban 16 bytes en base64 estándar sin relleno", len(salt), err)
	}
	key, err := base64.RawStdEncoding.DecodeString(parts[1])
	if err != nil || len(key) != 32 {
		t.Fatalf("clave: %d bytes, err %v; se esperaban 32", len(key), err)
	}
	if n := strings.Count(h, "="); n != 4 { // solo v=, m=, t=, p=: sin relleno base64
		t.Fatalf("hash con %d '=' (¿relleno base64?): %q", n, h)
	}
}

func TestHashesDifferForSamePassword(t *testing.T) {
	a, err := HashPassword("misma contraseña")
	if err != nil {
		t.Fatal(err)
	}
	b, err := HashPassword("misma contraseña")
	if err != nil {
		t.Fatal(err)
	}
	if a == b {
		t.Fatalf("dos hashes de la misma contraseña son iguales (¿sal fija?): %q", a)
	}
	saltA := strings.Split(a, "$")[4]
	saltB := strings.Split(b, "$")[4]
	if saltA == saltB {
		t.Fatalf("las sales coinciden: %q", saltA)
	}
}

// Hashes mal formados o no soportados: false + error, sin pánico y sin reservar
// memoria desmesurada (m demasiado grande se rechaza al parsear, antes de argon2).
func TestVerifyMalformedHash(t *testing.T) {
	good, err := HashPassword("pw-de-prueba")
	if err != nil {
		t.Fatal(err)
	}
	p := strings.Split(good, "$") // "", argon2id, v=19, m=..., sal, hash
	salt, key := p[4], p[5]
	join := func(parts ...string) string { return strings.Join(parts, "$") }

	cases := map[string]string{
		"vacío":                    "",
		"basura":                   "no-es-un-hash",
		"solo dólares":             "$$$$$",
		"bcrypt":                   "$2b$10$abcdefghijklmnopqrstuuJ8sQ2pYk0w5c2mJ9oWvJ5bY1ZQZQZQ",
		"argon2i":                  join("", "argon2i", "v=19", "m=65536,t=1,p=4", salt, key),
		"argon2d":                  join("", "argon2d", "v=19", "m=65536,t=1,p=4", salt, key),
		"versión 16":               join("", "argon2id", "v=16", "m=65536,t=1,p=4", salt, key),
		"sin versión":              join("", "argon2id", "m=65536,t=1,p=4", salt, key),
		"truncado sin hash":        join("", "argon2id", "v=19", "m=65536,t=1,p=4", salt),
		"truncado a medias":        good[:len(good)/2],
		"campo de más":             good + "$extra",
		"m enorme":                 join("", "argon2id", "v=19", "m=4294967295,t=1,p=4", salt, key),
		"m sobre el máximo":        join("", "argon2id", "v=19", "m=131073,t=1,p=4", salt, key),
		"m desbordado":             join("", "argon2id", "v=19", "m=99999999999999999999,t=1,p=4", salt, key),
		"t enorme":                 join("", "argon2id", "v=19", "m=65536,t=4294967295,p=4", salt, key),
		"t sobre el máximo":        join("", "argon2id", "v=19", "m=65536,t=4,p=4", salt, key),
		"sal enorme":               join("", "argon2id", "v=19", "m=65536,t=1,p=4", strings.Repeat("A", 4000), key),
		"t cero":                   join("", "argon2id", "v=19", "m=65536,t=0,p=4", salt, key),
		"p cero":                   join("", "argon2id", "v=19", "m=65536,t=1,p=0", salt, key),
		"p enorme":                 join("", "argon2id", "v=19", "m=65536,t=1,p=255", salt, key),
		"m negativo":               join("", "argon2id", "v=19", "m=-1,t=1,p=4", salt, key),
		"m con signo +":            join("", "argon2id", "v=19", "m=+65536,t=1,p=4", salt, key),
		"parámetros en otro orden": join("", "argon2id", "v=19", "t=1,m=65536,p=4", salt, key),
		"parámetro de más":         join("", "argon2id", "v=19", "m=65536,t=1,p=4,x=1", salt, key),
		"parámetros vacíos":        join("", "argon2id", "v=19", "", salt, key),
		"sal no base64":            join("", "argon2id", "v=19", "m=65536,t=1,p=4", "!!!!", key),
		"sal vacía":                join("", "argon2id", "v=19", "m=65536,t=1,p=4", "", key),
		"sal con relleno":          join("", "argon2id", "v=19", "m=65536,t=1,p=4", salt+"==", key),
		"hash no base64":           join("", "argon2id", "v=19", "m=65536,t=1,p=4", salt, "@@@@"),
		"hash vacío":               join("", "argon2id", "v=19", "m=65536,t=1,p=4", salt, ""),
		"hash enorme":              join("", "argon2id", "v=19", "m=65536,t=1,p=4", salt, strings.Repeat("A", 4000)),
		"sin $ inicial":            strings.TrimPrefix(good, "$"),
	}
	for name, phc := range cases {
		t.Run(name, func(t *testing.T) {
			defer func() {
				if v := recover(); v != nil {
					t.Fatalf("pánico con %q: %v", phc, v)
				}
			}()
			ok, err := VerifyPassword("pw-de-prueba", phc)
			if ok {
				t.Fatalf("VerifyPassword aceptó un hash inválido %q", phc)
			}
			if err == nil {
				t.Fatalf("VerifyPassword(%q): se esperaba error de hash mal formado", phc)
			}
		})
	}
}

// Los parámetros se leen DEL hash, no de las constantes: un hash con otros
// parámetros (válidos) se verifica correctamente.
func TestVerifyUsesParamsFromHash(t *testing.T) {
	phc := hashWithParams("otra-config", []byte("0123456789abcdef"), 2, 32*1024, 2, 32)
	if !strings.HasPrefix(phc, "$argon2id$v=19$m=32768,t=2,p=2$") {
		t.Fatalf("hash de prueba inesperado: %q", phc)
	}
	ok, err := VerifyPassword("otra-config", phc)
	if err != nil || !ok {
		t.Fatalf("VerifyPassword con parámetros t=2,m=32768,p=2 = %v, %v", ok, err)
	}
	ok, err = VerifyPassword("otra-cosa", phc)
	if err != nil || ok {
		t.Fatalf("contraseña errónea con parámetros propios = %v, %v", ok, err)
	}
}

// Los topes del parser son inclusivos: m=131072 (128 MiB) y t=3 se aceptan.
func TestVerifyAcceptsParamLimits(t *testing.T) {
	salt := []byte("0123456789abcdef")
	for _, phc := range []string{
		hashWithParams("limite", salt, 1, 128*1024, 4, 32),
		hashWithParams("limite", salt, 3, 8*1024, 1, 32),
	} {
		ok, err := VerifyPassword("limite", phc)
		if err != nil || !ok {
			t.Fatalf("VerifyPassword(%q) = %v, %v; se esperaba true en el límite", phc[:32], ok, err)
		}
	}
}

func TestNormalizeUsername(t *testing.T) {
	cases := []struct {
		in   string
		want string
		ok   bool
	}{
		{"Admin", "admin", true},
		{"ADMIN", "admin", true},
		{"ok_user1", "ok_user1", true},
		{"abc", "abc", true},
		{"_", "", false},
		{"ab", "", false},
		{"", "", false},
		{"a b", "", false},
		{" abc", "", false},
		{"abc ", "", false},
		{"abc\n", "", false},
		{"abc\x00", "", false},
		{"ab-c", "", false},
		{"ab.c", "", false},
		{"ñandú", "", false},
		{"ñan", "", false},
		{strings.Repeat("a", 32), strings.Repeat("a", 32), true},
		{strings.Repeat("A", 32), strings.Repeat("a", 32), true},
		{strings.Repeat("a", 33), "", false},
		// Parecidos Unicode: deben RECHAZARSE, nunca plegarse a ASCII.
		{"ſam", "", false},      // ſ (s larga): strings.ToLower/EqualFold la acercan a 's'
		{"Kelvin", "", false},   // K (signo Kelvin): unicode.ToLower da 'k'
		{"ａｂｃ", "", false},      // ａｂｃ de ancho completo
		{"admın", "", false},    // ı sin punto
		{"İstanbul", "", false}, // İ con punto
		{"admin​", "", false},   // espacio de ancho cero
		{"аdmin", "", false},    // а cirílica
		{"abć", "", false},     // combinante
	}
	for _, c := range cases {
		got, ok := NormalizeUsername(c.in)
		if ok != c.ok || got != c.want {
			t.Errorf("NormalizeUsername(%q) = %q, %v; se esperaba %q, %v", c.in, got, ok, c.want, c.ok)
		}
	}
}

// Contraseña: de 8 a 128 CARACTERES (runas Unicode), no bytes.
func TestValidPassword(t *testing.T) {
	cases := []struct {
		name string
		pw   string
		ok   bool
	}{
		{"vacía", "", false},
		{"7 ascii", strings.Repeat("a", 7), false},
		{"8 ascii", strings.Repeat("a", 8), true},
		{"128 ascii", strings.Repeat("a", 128), true},
		{"129 ascii", strings.Repeat("a", 129), false},
		{"7 ñ (14 bytes)", strings.Repeat("ñ", 7), false},
		{"8 ñ (16 bytes)", strings.Repeat("ñ", 8), true},
		{"128 ñ (256 bytes)", strings.Repeat("ñ", 128), true},
		{"129 ñ", strings.Repeat("ñ", 129), false},
		{"7 emoji (28 bytes)", strings.Repeat("😀", 7), false},
		{"8 emoji", strings.Repeat("😀", 8), true},
		{"128 emoji (512 bytes)", strings.Repeat("😀", 128), true},
		{"129 emoji", strings.Repeat("😀", 129), false},
		{"UTF-8 inválido", "abcdefg\xff", false},
		{"espacios cuentan", "        ", true},
	}
	for _, c := range cases {
		if got := ValidPassword(c.pw); got != c.ok {
			t.Errorf("ValidPassword(%s) = %v, se esperaba %v", c.name, got, c.ok)
		}
	}
}
