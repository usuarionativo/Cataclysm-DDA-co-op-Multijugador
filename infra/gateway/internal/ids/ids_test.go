package ids

import "testing"

func TestIsCanonicalUUID(t *testing.T) {
	good := []string{
		"00000000-0000-0000-0000-000000000000",
		"0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5b",
		"ffffffff-ffff-ffff-ffff-ffffffffffff",
	}
	for _, s := range good {
		if !IsCanonicalUUID(s) {
			t.Errorf("%q rechazado", s)
		}
	}
	bad := []string{
		"",
		"0F8E2A3C-1B4D-4E6F-8A9B-0C1D2E3F4A5B",   // mayúsculas: no canónico
		"0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5B",   // una sola mayúscula
		"{0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5b}", // llaves
		"0f8e2a3c1b4d4e6f8a9b0c1d2e3f4a5b",       // sin guiones
		"urn:uuid:0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5b",
		"0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5",   // corto
		"0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5b0", // largo
		"0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5g",  // no hex
		"0f8e2a3c-1b4d-4e6f-8a9b_0c1d2e3f4a5b",  // separador raro
		" 0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5b",
		"0f8e2a3c-1b4d-4e6f-8a9b-0c1d2e3f4a5b\n",
		"admin",
	}
	for _, s := range bad {
		if IsCanonicalUUID(s) {
			t.Errorf("%q aceptado", s)
		}
	}
}
