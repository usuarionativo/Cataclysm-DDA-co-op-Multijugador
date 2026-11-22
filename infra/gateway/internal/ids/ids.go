// Package ids valida identificadores. Un UUID "canónico" es exactamente la
// forma que PostgreSQL devuelve con id::text: 36 caracteres, hex en
// MINÚSCULAS, guiones en 8-4-4-4-12 (sin llaves, sin prefijo urn:, sin
// espacios). Cualquier versión/variante. Las mayúsculas se RECHAZAN (no se
// normalizan): el gateway solo emite la forma canónica, así que otra forma
// indica un token o ticket que no salió de aquí.
package ids

// IsCanonicalUUID indica si s es un UUID canónico (ver el paquete).
func IsCanonicalUUID(s string) bool {
	if len(s) != 36 {
		return false
	}
	for i := 0; i < 36; i++ {
		c := s[i]
		switch i {
		case 8, 13, 18, 23:
			if c != '-' {
				return false
			}
		default:
			if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
				return false
			}
		}
	}
	return true
}
