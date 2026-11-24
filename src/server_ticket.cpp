#include "server_ticket.h"
#include "server_headless.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "json.h"

// ---------------------------------------------------------------------------
// verify_ticket
// ---------------------------------------------------------------------------

namespace
{

constexpr size_t sig_len = 32; // SHA-256

// Value of a base64url character (RFC 4648 §5), or -1 outside the alphabet.
int b64url_value( unsigned char c )
{
    if( c >= 'A' && c <= 'Z' ) {
        return c - 'A';
    }
    if( c >= 'a' && c <= 'z' ) {
        return c - 'a' + 26;
    }
    if( c >= '0' && c <= '9' ) {
        return c - '0' + 52;
    }
    if( c == '-' ) {
        return 62;
    }
    if( c == '_' ) {
        return 63;
    }
    return -1;
}

// HMAC-SHA256(secret, data) with OpenSSL's one-shot HMAC() (not deprecated in
// OpenSSL 3). False if OpenSSL fails or the secret is empty.
bool hmac_sha256( const std::string &secret, const std::string &data, unsigned char *md )
{
    if( secret.empty() || secret.size() > static_cast<size_t>( std::numeric_limits<int>::max() ) ) {
        return false;
    }
    unsigned int md_len = 0;
    const unsigned char *r = HMAC( EVP_sha256(), secret.data(), static_cast<int>( secret.size() ),
                                   reinterpret_cast<const unsigned char *>( data.data() ),
                                   data.size(), md, &md_len );
    return r != nullptr && md_len == sig_len;
}

// Selftest instrumentation, not part of the API and without effect on any
// result: passes over the ticket's bytes made by verify_ticket() on this
// thread (find_single_dot and is_b64url each count one). The selftest uses
// it to prove deterministically that an oversized ticket is rejected before
// any scan. thread_local: no shared state between threads.
thread_local unsigned long ticket_input_scans = 0;

// Position of the only '.' of `t`, or npos if there is none or more than one.
size_t find_single_dot( const std::string &t )
{
    ++ticket_input_scans;
    const size_t dot = t.find( '.' );
    if( dot == std::string::npos || t.find( '.', dot + 1 ) != std::string::npos ) {
        return std::string::npos;
    }
    return dot;
}

// Non-empty and only [A-Za-z0-9_-].
bool is_b64url( const std::string &s )
{
    ++ticket_input_scans;
    if( s.empty() ) {
        return false;
    }
    for( const char ch : s ) {
        if( b64url_value( static_cast<unsigned char>( ch ) ) < 0 ) {
            return false;
        }
    }
    return true;
}

// Strict base64url decoding (RFC 4648 §5, no padding), like Go's
// base64.RawURLEncoding.Strict(): only [A-Za-z0-9_-] (no '=', no blanks, no
// line breaks), a length of 1 modulo 4 is invalid, and the unused low bits of
// the last character must be zero (exactly one encoding per byte string).
bool b64url_decode_strict( const std::string &in, std::string &out )
{
    out.clear();
    if( in.size() % 4 == 1 ) {
        return false;
    }
    out.reserve( in.size() / 4 * 3 + 2 );
    uint32_t acc = 0;
    int bits = 0;
    for( const char ch : in ) {
        const int v = b64url_value( static_cast<unsigned char>( ch ) );
        if( v < 0 ) {
            return false;
        }
        acc = ( acc << 6 ) | static_cast<uint32_t>( v );
        bits += 6;
        if( bits >= 8 ) {
            bits -= 8;
            out.push_back( static_cast<char>( ( acc >> bits ) & 0xFFu ) );
        }
    }
    // Left-over bits of the last character (4 after a 2-character tail, 2
    // after a 3-character tail) must be zero.
    if( bits > 0 && ( acc & ( ( 1u << bits ) - 1u ) ) != 0 ) {
        return false;
    }
    return true;
}

// Payload grammar: an exact hand-written equivalent of Go's anchored regexp
// ^\{"acc":"(U)","wld":"(U)","chr":(null|"U"),"exp":(0|[1-9][0-9]{0,18})\}$
// (in Go, '$' without the m flag matches only at the end of the text, so a
// trailing newline is rejected too).
class grammar_cursor
{
    public:
        explicit grammar_cursor( const std::string &s ) : s_( s ) {}

        bool literal( const char *lit ) {
            for( const char *p = lit; *p != '\0'; ++p ) {
                if( pos_ >= s_.size() || s_[pos_] != *p ) {
                    return false;
                }
                ++pos_;
            }
            return true;
        }
        // Canonical UUID: 36 characters, lowercase hex, 8-4-4-4-12.
        bool uuid( std::string &out ) {
            if( s_.size() - pos_ < 36 ) {
                return false;
            }
            for( size_t i = 0; i < 36; ++i ) {
                const char c = s_[pos_ + i];
                if( i == 8 || i == 13 || i == 18 || i == 23 ) {
                    if( c != '-' ) {
                        return false;
                    }
                } else if( !( ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ) ) ) {
                    return false;
                }
            }
            out.assign( s_, pos_, 36 );
            pos_ += 36;
            return true;
        }
        // 0|[1-9][0-9]{0,18}, ASCII digits only, value <= INT64_MAX. Never
        // through double: at most 19 digits always fit in uint64_t, so the
        // range check against INT64_MAX is exact.
        bool exp_int64( int64_t &out ) {
            if( pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9' ) {
                return false;
            }
            if( s_[pos_] == '0' ) {
                ++pos_;
                out = 0;
                return true;
            }
            uint64_t v = 0;
            int digits = 0;
            while( pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9' ) {
                if( ++digits > 19 ) {
                    return false;
                }
                v = v * 10u + static_cast<uint64_t>( s_[pos_] - '0' );
                ++pos_;
            }
            if( v > static_cast<uint64_t>( std::numeric_limits<int64_t>::max() ) ) {
                return false;
            }
            out = static_cast<int64_t>( v );
            return true;
        }
        bool at_end() const {
            return pos_ == s_.size();
        }
        bool peek( char c ) const {
            return pos_ < s_.size() && s_[pos_] == c;
        }

    private:
        const std::string &s_;
        size_t pos_ = 0;
};

bool parse_payload( const std::string &raw, ticket_payload &p )
{
    grammar_cursor g( raw );
    if( !g.literal( "{\"acc\":\"" ) || !g.uuid( p.acc ) || !g.literal( "\",\"wld\":\"" ) ||
        !g.uuid( p.wld ) || !g.literal( "\",\"chr\":" ) ) {
        return false;
    }
    if( g.peek( 'n' ) ) {
        if( !g.literal( "null" ) ) {
            return false;
        }
        p.chr.reset();
    } else {
        std::string chr;
        if( !g.literal( "\"" ) || !g.uuid( chr ) || !g.literal( "\"" ) ) {
            return false;
        }
        p.chr = chr;
    }
    return g.literal( ",\"exp\":" ) && g.exp_int64( p.exp ) && g.literal( "}" ) && g.at_end();
}

} // namespace

const char *ticket_error_name( ticket_error e )
{
    switch( e ) {
        case ticket_error::ok:
            return "ok";
        case ticket_error::malformed:
            return "malformed";
        case ticket_error::bad_signature:
            return "bad_signature";
        case ticket_error::expired:
            return "expired";
        case ticket_error::wrong_world:
            return "wrong_world";
    }
    return "error";
}

ticket_error verify_ticket( const std::string &secret, const std::string &ticket,
                            int64_t now_unix, const std::string &want_world, ticket_payload &out )
{
    out = ticket_payload();

    // 1. Structure. The length first: O(1), before any scan of the input.
    if( ticket.empty() || ticket.size() > ticket_max_len ) {
        return ticket_error::malformed;
    }
    const size_t dot = find_single_dot( ticket );
    if( dot == std::string::npos ) {
        return ticket_error::malformed;
    }
    const std::string p64 = ticket.substr( 0, dot );
    const std::string s64 = ticket.substr( dot + 1 );
    if( !is_b64url( p64 ) || !is_b64url( s64 ) ) {
        return ticket_error::malformed;
    }

    // 2. Signature, BEFORE anything of the payload is decoded: HMAC over the
    //    payload_b64 text as received, constant-time comparison.
    if( secret.empty() ) {
        return ticket_error::bad_signature;
    }
    std::string sig;
    if( !b64url_decode_strict( s64, sig ) || sig.size() != sig_len ) {
        return ticket_error::bad_signature;
    }
    unsigned char mac[sig_len];
    if( !hmac_sha256( secret, p64, mac ) || CRYPTO_memcmp( sig.data(), mac, sig_len ) != 0 ) {
        return ticket_error::bad_signature;
    }

    // 3. Payload: strict base64url and the exact grammar.
    std::string raw;
    if( !b64url_decode_strict( p64, raw ) ) {
        return ticket_error::malformed;
    }
    ticket_payload p;
    if( !parse_payload( raw, p ) ) {
        return ticket_error::malformed;
    }

    // 4. Expiry: now == exp is already expired. No maximum exp (by design).
    if( now_unix >= p.exp ) {
        return ticket_error::expired;
    }
    // 5. World: exact byte comparison.
    if( p.wld != want_world ) {
        return ticket_error::wrong_world;
    }
    out = std::move( p );
    return ticket_error::ok;
}

std::string read_ticket_secret_from_env( std::string *err )
{
    const char *env = std::getenv( "TICKET_SECRET" );
    const std::string secret = env == nullptr ? std::string() : std::string( env );
    if( secret.size() < ticket_min_secret_len ) {
        if( err != nullptr ) {
            *err = env == nullptr || secret.empty() ?
                   "falta la variable de entorno TICKET_SECRET (debe tener al menos 32 caracteres; "
                   "es el mismo valor que usa el gateway, ver docs/infra.md)" :
                   "TICKET_SECRET tiene menos de 32 caracteres (su valor no se muestra; debe ser el "
                   "mismo que usa el gateway, ver docs/infra.md)";
        }
        return std::string();
    }
    if( err != nullptr ) {
        err->clear();
    }
    return secret;
}

// ---------------------------------------------------------------------------
// --ticket-selftest
// ---------------------------------------------------------------------------

namespace
{

const char *const ticket_tag = "[ticket-selftest]";
constexpr size_t min_vector_cases = 55;
constexpr int watchdog_seconds = 60;

void ticket_line( const std::string &line )
{
    std::printf( "%s\n", line.c_str() );
    std::fflush( stdout );
}

// Ends the process if the selftest does not finish in time (a hang in the
// parser or the verifier). Same pattern as the other selftests.
class ticket_watchdog
{
    public:
        ticket_watchdog() {
            deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds( watchdog_seconds );
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~ticket_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        ticket_watchdog( const ticket_watchdog & ) = delete;
        ticket_watchdog &operator=( const ticket_watchdog & ) = delete;

    private:
        void run() {
            while( !stop_.load() ) {
                if( std::chrono::steady_clock::now() > deadline_ ) {
                    std::printf( "%s WATCHDOG: el autotest no terminó en %d s (colgado); se aborta "
                                 "el proceso\nRESULT: FAIL\n", ticket_tag, watchdog_seconds );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
            }
        }

        std::atomic<bool> stop_{ false };
        std::chrono::steady_clock::time_point deadline_;
        std::thread thread_;
};

// Test-only encoder (the verifier never encodes): base64url without padding.
std::string b64url_encode( const std::string &in )
{
    static const char *const alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    size_t i = 0;
    for( ; i + 3 <= in.size(); i += 3 ) {
        const uint32_t v = static_cast<uint32_t>( static_cast<unsigned char>( in[i] ) ) << 16 |
                           static_cast<uint32_t>( static_cast<unsigned char>( in[i + 1] ) ) << 8 |
                           static_cast<uint32_t>( static_cast<unsigned char>( in[i + 2] ) );
        out += alphabet[( v >> 18 ) & 63];
        out += alphabet[( v >> 12 ) & 63];
        out += alphabet[( v >> 6 ) & 63];
        out += alphabet[v & 63];
    }
    const size_t rest = in.size() - i;
    if( rest == 1 ) {
        const uint32_t v = static_cast<uint32_t>( static_cast<unsigned char>( in[i] ) ) << 16;
        out += alphabet[( v >> 18 ) & 63];
        out += alphabet[( v >> 12 ) & 63];
    } else if( rest == 2 ) {
        const uint32_t v = static_cast<uint32_t>( static_cast<unsigned char>( in[i] ) ) << 16 |
                           static_cast<uint32_t>( static_cast<unsigned char>( in[i + 1] ) ) << 8;
        out += alphabet[( v >> 18 ) & 63];
        out += alphabet[( v >> 12 ) & 63];
        out += alphabet[( v >> 6 ) & 63];
    }
    return out;
}

// Test-only: a ticket with a valid signature over an arbitrary payload_b64
// TEXT (canonical or not), signed as it travels.
std::string sign_p64_for_test( const std::string &secret, const std::string &p64 )
{
    unsigned char md[sig_len];
    if( !hmac_sha256( secret, p64, md ) ) {
        return std::string();
    }
    return p64 + "." + b64url_encode( std::string( reinterpret_cast<const char *>( md ), sig_len ) );
}

// Test-only signer, like Go's ticket.Sign but over arbitrary payload bytes.
std::string sign_for_test( const std::string &secret, const std::string &payload )
{
    return sign_p64_for_test( secret, b64url_encode( payload ) );
}

// Test-only: the base64url character of a 6-bit value.
char b64url_char( int v )
{
    return "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"[v & 63];
}

// Test-only: decimal string `a` (digits only) plus `b`, without overflow.
std::string decimal_add( std::string a, uint64_t b )
{
    for( size_t i = a.size(); i-- > 0 && b != 0; ) {
        uint64_t s = static_cast<uint64_t>( a[i] - '0' ) + b % 10;
        b /= 10;
        if( s >= 10 ) {
            s -= 10;
            ++b;
        }
        a[i] = static_cast<char>( '0' + s );
    }
    return b == 0 ? a : std::to_string( b ) + a;
}

// Source-level guard (it cannot be observed black-box): the MAC comparison
// must be CRYPTO_memcmp. Reads src/server_ticket.cpp from the current
// directory (the repo root, like the default vectors path). Limitation: it
// checks the source on disk, not the compiled binary, and is a textual search
// (the needles are built from pieces so this function does not match itself).
bool source_uses_constant_time_compare( std::string &why )
{
    const std::string path = "src/server_ticket.cpp";
    std::ifstream f( path, std::ios::binary );
    if( !f.is_open() ) {
        why = "no se puede leer " + path + " (ejecutar desde la raíz del repo)";
        return false;
    }
    const std::string src( ( std::istreambuf_iterator<char>( f ) ), std::istreambuf_iterator<char>() );
    const std::string prefix = "CRYPTO_";
    const std::string mem = std::string( "mem" ) + "cmp(";
    // Every occurrence of `mem` must be preceded by `prefix` (comments too).
    for( size_t at = src.find( mem ); at != std::string::npos; at = src.find( mem, at + 1 ) ) {
        if( at < prefix.size() || src.compare( at - prefix.size(), prefix.size(), prefix ) != 0 ) {
            why = "comparación no constante (" + mem + " sin " + prefix + ") en " + path;
            return false;
        }
    }
    const std::vector<std::string> banned = {
        std::string( "str" ) + "cmp(", std::string( "std::" ) + "equal(", std::string( "sig " ) + "==",
        std::string( "== " ) + "sig ", std::string( "== " ) + "sig.", std::string( "mac " ) + "==",
        std::string( "== " ) + "mac"
    };
    for( const std::string &b : banned ) {
        if( src.find( b ) != std::string::npos ) {
            why = "comparación sospechosa '" + b + "' en " + path;
            return false;
        }
    }
    const std::string call = prefix + mem + " sig.data(), mac, sig_len )";
    const size_t first = src.find( call );
    if( first == std::string::npos || src.find( call, first + 1 ) != std::string::npos ) {
        why = "la llamada exacta " + call + " no aparece exactamente una vez en " + path;
        return false;
    }
    return true;
}

struct selftest_counts {
    int ok = 0;
    int fail = 0;
};

void report_case( selftest_counts &counts, const std::string &name, const std::string &want,
                  const std::string &got, const std::string &detail = std::string() )
{
    if( want == got && detail.empty() ) {
        ++counts.ok;
        ticket_line( "OK " + name );
    } else {
        ++counts.fail;
        ticket_line( "FAIL " + name + ": esperado " + want + ", obtenido " + got +
                     ( detail.empty() ? std::string() : " (" + detail + ")" ) );
    }
}

bool known_expect( const std::string &e )
{
    return e == "ok" || e == "malformed" || e == "bad_signature" || e == "expired" ||
           e == "wrong_world";
}

// Runs every case of the vectors file. Returns false (with `err`) if the file
// cannot be used as the contract at all; individual case results go to
// `counts`.
bool run_vector_cases( const std::string &path, selftest_counts &counts, std::string &secret_out,
                       int64_t &now_out, std::string &err )
{
    std::ifstream file( path, std::ios::binary );
    if( !file.is_open() ) {
        err = "no se puede abrir el archivo de vectores '" + path + "'";
        return false;
    }
    TextJsonIn jsin( file, path );
    TextJsonObject root = jsin.get_object();
    root.allow_omitted_members();

    const std::string format = root.get_string( "format" );
    if( format != "cdda-join-ticket-v1" ) {
        err = "formato '" + format + "', se esperaba 'cdda-join-ticket-v1'";
        return false;
    }
    const std::string secret = root.get_string( "secret" );
    const int64_t now = root.get_raw( "now" )->get_int64();
    const int64_t max_bytes = root.get_raw( "max_ticket_bytes" )->get_int64();
    if( max_bytes != static_cast<int64_t>( ticket_max_len ) ) {
        err = "max_ticket_bytes = " + std::to_string( max_bytes ) + ", el motor usa " +
              std::to_string( ticket_max_len );
        return false;
    }
    for( const std::string &v : root.get_string_array( "expect_values" ) ) {
        if( !known_expect( v ) ) {
            err = "expect_values contiene un valor desconocido: '" + v + "'";
            return false;
        }
    }
    ticket_line( std::string( ticket_tag ) + " vectores: " + path + " (formato " + format +
                 ", now=" + std::to_string( now ) + ", secreto SOLO DE PRUEBA del archivo)" );

    std::set<std::string> names;
    size_t n_cases = 0;
    bool bad_file = false;
    for( TextJsonObject c : root.get_array( "cases" ) ) {
        c.allow_omitted_members();
        ++n_cases;
        const std::string name = c.get_string( "name" );
        const std::string ticket = c.get_string( "ticket" );
        const std::string want_world = c.get_string( "want_world" );
        const std::string expect = c.get_string( "expect" );
        if( !names.insert( name ).second ) {
            ++counts.fail;
            bad_file = true;
            ticket_line( "FAIL " + name + ": nombre de caso repetido en el archivo" );
            continue;
        }
        if( !known_expect( expect ) ) {
            ++counts.fail;
            bad_file = true;
            ticket_line( "FAIL " + name + ": expect desconocido '" + expect + "'" );
            continue;
        }
        ticket_payload got_payload;
        got_payload.acc = "relleno-previo";
        const ticket_error got = verify_ticket( secret, ticket, now, want_world, got_payload );
        std::string detail;
        if( got == ticket_error::ok && expect == "ok" ) {
            if( !c.has_object( "payload" ) ) {
                detail = "el caso ok no trae payload";
            } else {
                TextJsonObject p = c.get_object( "payload" );
                p.allow_omitted_members();
                const std::string acc = p.get_string( "acc" );
                const std::string wld = p.get_string( "wld" );
                std::optional<std::string> chr;
                if( !p.has_null( "chr" ) ) {
                    chr = p.get_string( "chr" );
                }
                const int64_t exp = p.get_raw( "exp" )->get_int64();
                if( got_payload.acc != acc || got_payload.wld != wld || got_payload.chr != chr ||
                    got_payload.exp != exp ) {
                    detail = "payload distinto: acc=" + got_payload.acc + " wld=" + got_payload.wld +
                             " chr=" + got_payload.chr.value_or( "null" ) + " exp=" +
                             std::to_string( got_payload.exp ) + "; esperado acc=" + acc + " wld=" +
                             wld + " chr=" + chr.value_or( "null" ) + " exp=" +
                             std::to_string( exp );
                }
            }
        } else if( got != ticket_error::ok &&
                   ( !got_payload.acc.empty() || !got_payload.wld.empty() || got_payload.chr ||
                     got_payload.exp != 0 ) ) {
            detail = "el payload de salida no se vació tras el error";
        }
        report_case( counts, name, expect, ticket_error_name( got ), detail );
    }
    ticket_line( std::string( ticket_tag ) + " casos en el archivo: " + std::to_string( n_cases ) );
    if( n_cases < min_vector_cases ) {
        err = "el archivo trae " + std::to_string( n_cases ) + " casos; se exigen al menos " +
              std::to_string( min_vector_cases );
        return false;
    }
    if( bad_file ) {
        err = "el archivo de vectores tiene casos inválidos (ver arriba)";
        return false;
    }
    secret_out = secret;
    now_out = now;
    return true;
}

// Cases that are not in the vectors file (engine-side edge cases).
void run_extra_cases( const std::string &secret, int64_t now, selftest_counts &counts )
{
    const std::string acc = "11111111-2222-4333-8444-555555555555";
    const std::string wld = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
    const std::string chr = "99999999-8888-4777-8666-555555555555";
    const auto payload = [&]( const std::string & chr_json, const std::string & exp_json ) {
        return "{\"acc\":\"" + acc + "\",\"wld\":\"" + wld + "\",\"chr\":" + chr_json +
               ",\"exp\":" + exp_json + "}";
    };
    const std::string valid = sign_for_test( secret, payload( "\"" + chr + "\"",
                              std::to_string( now + 60 ) ) );
    const auto run = [&]( const std::string & name, const std::string & key,
    const std::string & ticket, int64_t at, const std::string & want ) {
        ticket_payload out;
        out.acc = "relleno-previo";
        const ticket_error got = verify_ticket( key, ticket, at, wld, out );
        std::string detail;
        if( got != ticket_error::ok && ( !out.acc.empty() || out.chr || out.exp != 0 ) ) {
            detail = "el payload de salida no se vació tras el error";
        }
        report_case( counts, "extra_" + name, want, ticket_error_name( got ), detail );
        return out;
    };

    // Sanity: the test signer agrees with the verifier (and with Go: the
    // vectors file proves the verifier, this proves the signer).
    {
        const ticket_payload out = run( "own_signer_valid", secret, valid, now, "ok" );
        if( out.acc != acc || out.wld != wld || out.chr != chr || out.exp != now + 60 ) {
            ++counts.fail;
            ticket_line( "FAIL extra_own_signer_valid_payload: payload devuelto distinto" );
        }
    }
    {
        const ticket_payload out = run( "own_signer_chr_null_int64_max", secret,
                                        sign_for_test( secret, payload( "null", "9223372036854775807" ) ),
                                        now, "ok" );
        if( out.chr || out.exp != std::numeric_limits<int64_t>::max() ) {
            ++counts.fail;
            ticket_line( "FAIL extra_own_signer_chr_null_int64_max_payload: chr o exp distintos" );
        }
    }

    // Length: a valid ticket padded to 1025 bytes (only the cap rejects it).
    {
        std::string t = valid;
        t.append( ticket_max_len + 1 - t.size(), 'A' );
        run( "1025_bytes_valid_plus_padding", secret, t, now, "malformed" );
    }
    // Oversized input: the length check comes before ANY pass over the bytes.
    // Deterministic proof: the scan counter (ticket_input_scans) must stay at
    // 0 for a 1 MiB part without a dot and for 1025 bytes, and must move for
    // a normal ticket (control). The timing of 1000 calls is only an
    // informative smoke line (it does not affect RESULT: a memchr over 1 MiB
    // is fast enough to hide a reordered check).
    {
        const std::string huge( 1u << 20, 'A' );
        const auto scans_for = [&]( const std::string & t ) {
            ticket_input_scans = 0;
            ticket_payload out;
            const ticket_error e = verify_ticket( secret, t, now, wld, out );
            return std::make_pair( e, ticket_input_scans );
        };
        const std::pair<ticket_error, unsigned long> h = scans_for( huge );
        report_case( counts, "extra_1mib_without_dot_no_scan", "malformed", ticket_error_name( h.first ),
                     h.second == 0 ? "" : "se recorrió la entrada " + std::to_string( h.second ) +
                     " veces antes de rechazarla por longitud" );
        std::string padded = valid;
        padded.append( ticket_max_len + 1 - padded.size(), 'A' );
        const std::pair<ticket_error, unsigned long> p = scans_for( padded );
        report_case( counts, "extra_1025_bytes_no_scan", "malformed", ticket_error_name( p.first ),
                     p.second == 0 ? "" : "se recorrió la entrada " + std::to_string( p.second ) +
                     " veces antes de rechazarla por longitud" );
        const std::pair<ticket_error, unsigned long> v = scans_for( valid );
        report_case( counts, "extra_scan_counter_control_valid_ticket", "ok", ticket_error_name( v.first ),
                     v.second >= 3 ? "" : "el contador de recorridos no se movió (" +
                     std::to_string( v.second ) + "): la prueba de arriba sería vacía" );

        const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        for( int i = 0; i < 1000; ++i ) {
            ticket_payload out;
            verify_ticket( secret, huge, now, wld, out );
        }
        const long long us = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - t0 ).count();
        ticket_line( std::string( ticket_tag ) + " INFO (no afecta al resultado): 1000 tickets de "
                     "1 MiB sin punto en " + std::to_string( us ) + " us" );
    }
    // Embedded NUL: inside the payload part, and right after a complete valid
    // ticket (a C-string view would stop at the NUL and see the valid ticket).
    {
        std::string t = valid;
        t.insert( 10, 1, '\0' );
        run( "nul_inside_payload_part", secret, t, now, "malformed" );
        std::string u = valid;
        u.push_back( '\0' );
        u += "AAAA";
        run( "nul_after_valid_ticket", secret, u, now, "malformed" );
        std::string v = valid;
        v.push_back( '\0' );
        run( "trailing_nul_after_valid_ticket", secret, v, now, "malformed" );
    }
    // exp grammar: negative (malformed even with a valid signature), 0 (valid
    // grammar, expired), now exactly (expired), now + 1 (ok).
    run( "exp_negative_validly_signed", secret, sign_for_test( secret, payload( "null", "-5" ) ),
         now, "malformed" );
    run( "exp_zero_validly_signed", secret, sign_for_test( secret, payload( "null", "0" ) ), now,
         "expired" );
    run( "exp_equals_now", secret, sign_for_test( secret, payload( "null",
            std::to_string( now ) ) ), now, "expired" );
    run( "exp_now_plus_one", secret, sign_for_test( secret, payload( "null",
            std::to_string( now + 1 ) ) ), now, "ok" );
    // Empty secret: Go's Verify returns ErrBadSignature once the structure
    // passes (and never computes an HMAC with an empty key).
    run( "empty_secret_valid_ticket", std::string(), valid, now, "bad_signature" );
    run( "empty_secret_malformed_ticket", std::string(), "abc", now, "malformed" );
    // Degenerate structures.
    run( "empty_ticket", secret, std::string(), now, "malformed" );
    run( "only_dot", secret, ".", now, "malformed" );
    run( "only_two_dots", secret, "..", now, "malformed" );
    // Order: a valid signature over a payload outside the grammar is
    // malformed (signature first, then grammar) ...
    run( "valid_signature_grammar_fails", secret, sign_for_test( secret, "{\"acc\":\"x\"}" ), now,
         "malformed" );
    run( "valid_signature_payload_not_json", secret, sign_for_test( secret, "garbage" ), now,
         "malformed" );
    // ... and a bad signature over a garbage payload is bad_signature (the
    // payload is never looked at before the signature).
    {
        const std::string sig = valid.substr( valid.find( '.' ) );
        run( "bad_signature_over_garbage_payload", secret, b64url_encode( "garbage" ) + sig, now,
             "bad_signature" );
        // A payload_b64 with len % 4 == 1 (undecodable) and a bad signature:
        // still bad_signature (the payload is decoded only after the MAC).
        run( "bad_signature_over_undecodable_payload", secret, "AAAAA" + sig, now, "bad_signature" );
    }
    // A signature of 33 / 31 bytes is bad_signature, not malformed.
    {
        const std::string p64 = valid.substr( 0, valid.find( '.' ) );
        run( "signature_33_bytes", secret, p64 + "." + b64url_encode( std::string( 33, 'x' ) ), now,
             "bad_signature" );
        run( "signature_31_bytes", secret, p64 + "." + b64url_encode( std::string( 31, 'x' ) ), now,
             "bad_signature" );
    }
    // Precedence: expired and wrong world -> expired; wrong world only.
    {
        const std::string other = "{\"acc\":\"" + acc +
                                  "\",\"wld\":\"bbbbbbbb-cccc-4ddd-8eee-ffffffffffff\",\"chr\":null,\"exp\":";
        run( "expired_and_wrong_world", secret, sign_for_test( secret, other + "1}" ), now, "expired" );
        run( "wrong_world_only", secret, sign_for_test( secret, other + std::to_string( now + 60 ) + "}" ),
             now, "wrong_world" );
    }
    // Duplicate key / extra trailing byte after the closing brace.
    run( "duplicate_exp_key", secret, sign_for_test( secret, payload( "null",
            "1,\"exp\":" + std::to_string( now + 60 ) ) ), now, "malformed" );
    run( "trailing_byte_after_brace", secret, sign_for_test( secret, payload( "null",
            std::to_string( now + 60 ) ) + " " ), now, "malformed" );

    // ---- One-line mutations that the 55 vectors do not catch ----
    const std::string valid_p64 = valid.substr( 0, valid.find( '.' ) );
    const std::string valid_s64 = valid.substr( valid.find( '.' ) + 1 );
    const auto with_char = []( std::string s, size_t i, char c ) {
        s[i] = c;
        return s;
    };
    const std::string exp_ok = std::to_string( now + 60 );
    const auto signed_with = [&]( const std::string & a, const std::string & w,
    const std::string & chr_json ) {
        return sign_for_test( secret, "{\"acc\":\"" + a + "\",\"wld\":\"" + w + "\",\"chr\":" +
                              chr_json + ",\"exp\":" + exp_ok + "}" );
    };

    // (a) '+' and '/' (standard base64) are not base64url, in either part.
    run( "plus_in_payload_part", secret, with_char( valid_p64, 5, '+' ) + "." + valid_s64, now,
         "malformed" );
    run( "slash_in_payload_part", secret, with_char( valid_p64, 5, '/' ) + "." + valid_s64, now,
         "malformed" );
    run( "plus_in_signature_part", secret, valid_p64 + "." + with_char( valid_s64, 5, '+' ), now,
         "malformed" );
    run( "slash_in_signature_part", secret, valid_p64 + "." + with_char( valid_s64, 5, '/' ), now,
         "malformed" );

    // (b) Trailing bits when len % 4 == 2 (4 unused bits; the vectors only
    //     cover len % 4 == 3, 2 unused bits).
    {
        std::string p;
        for( int64_t e = now + 60; ; e *= 10 ) {
            p = payload( "null", std::to_string( e ) );
            if( p.size() % 3 == 1 ) {
                break;
            }
        }
        const std::string canon = b64url_encode( p );
        run( "len_mod4_eq2_payload_canonical_validly_signed", secret,
             sign_p64_for_test( secret, canon ), now, "ok" );
        if( canon.size() % 4 != 2 ) {
            ++counts.fail;
            ticket_line( "FAIL extra_len_mod4_eq2_setup: el payload_b64 mide " +
                         std::to_string( canon.size() ) + " (no es % 4 == 2)" );
        }
        std::string lax = canon;
        lax.back() = b64url_char( b64url_value( static_cast<unsigned char>( lax.back() ) ) | 0x0C );
        run( "len_mod4_eq2_payload_nonzero_4_trailing_bits_validly_signed", secret,
             sign_p64_for_test( secret, lax ), now, "malformed" );
        // A 31-byte signature (42 characters, % 4 == 2) with non-zero
        // trailing bits: bad_signature (any decoder; it is not 32 bytes).
        std::string sig31 = b64url_encode( std::string( 31, 'x' ) );
        sig31.back() = b64url_char( b64url_value( static_cast<unsigned char>( sig31.back() ) ) | 0x0C );
        run( "signature_42_chars_nonzero_trailing_bits", secret, valid_p64 + "." + sig31, now,
             "bad_signature" );
    }

    // (c) UUIDs: a non-hex letter, and '0' at each dash position, in acc and
    //     in wld (a mutated wld would give wrong_world, not malformed).
    run( "acc_non_hex_g", secret, signed_with( with_char( acc, 0, 'g' ), wld, "null" ), now,
         "malformed" );
    run( "wld_non_hex_g", secret, signed_with( acc, with_char( wld, 0, 'g' ), "null" ), now,
         "malformed" );
    const size_t dash_at[] = { 8, 13, 18, 23 };
    for( const size_t i : dash_at ) {
        run( "acc_dash_" + std::to_string( i ) + "_is_0", secret,
             signed_with( with_char( acc, i, '0' ), wld, "null" ), now, "malformed" );
        run( "wld_dash_" + std::to_string( i ) + "_is_0", secret,
             signed_with( acc, with_char( wld, i, '0' ), "null" ), now, "malformed" );
    }

    // (d) chr: lowercase with letters (control, ok), UPPERCASE and empty.
    run( "chr_lowercase_hex_letters", secret,
         signed_with( acc, wld, "\"abcdef01-2345-4678-89ab-cdef01234567\"" ), now, "ok" );
    run( "chr_uppercase", secret, signed_with( acc, wld, "\"ABCDEF01-2345-4678-89AB-CDEF01234567\"" ),
         now, "malformed" );
    run( "chr_empty_string", secret, signed_with( acc, wld, "\"\"" ), now, "malformed" );

    // (e) One flipped bit in the first, a middle and the last MAC byte (the
    //     signature is re-encoded canonically, the unused bits stay zero).
    {
        std::string mac;
        if( !b64url_decode_strict( valid_s64, mac ) || mac.size() != sig_len ) {
            ++counts.fail;
            ticket_line( "FAIL extra_signature_flip_setup: la firma válida no decodifica a 32 bytes" );
        } else {
            // Signature length malleability: the VALID 32-byte MAC with bytes
            // added or removed (canonical encoding: b64url_encode leaves the
            // unused bits at zero) must be bad_signature; only the length rule
            // rejects the longer ones. Control: the exact 32 bytes give ok.
            run( "signature_valid_mac_reencoded_control", secret,
                 valid_p64 + "." + b64url_encode( mac ), now, "ok" );
            run( "signature_valid_mac_plus_one_byte", secret,
                 valid_p64 + "." + b64url_encode( mac + std::string( 1, '\0' ) ), now, "bad_signature" );
            run( "signature_valid_mac_plus_three_bytes", secret,
                 valid_p64 + "." + b64url_encode( mac + "\x01\x02\x03" ), now, "bad_signature" );
            run( "signature_valid_mac_minus_one_byte", secret,
                 valid_p64 + "." + b64url_encode( mac.substr( 0, sig_len - 1 ) ), now, "bad_signature" );
            const size_t flip_at[] = { 0, 16, 31 };
            for( const size_t i : flip_at ) {
                std::string b = mac;
                b[i] = static_cast<char>( b[i] ^ 0x01 );
                run( "signature_byte_" + std::to_string( i ) + "_flipped", secret,
                     valid_p64 + "." + b64url_encode( b ), now, "bad_signature" );
            }
        }
    }

    // (f) exp = 2^64 + (now + 60): 20 digits; a wrapping uint64 parser would
    //     read a valid future exp.
    run( "exp_2_pow_64_plus_valid_validly_signed", secret,
         sign_for_test( secret, payload( "null", decimal_add( "18446744073709551616",
                                         static_cast<uint64_t>( now + 60 ) ) ) ), now, "malformed" );

    // (g) The MAC comparison is constant-time (source-level guard).
    {
        std::string why;
        const bool ok = source_uses_constant_time_compare( why );
        report_case( counts, "extra_source_mac_compare_is_crypto_memcmp", "ok", ok ? "ok" : "error",
                     why );
    }
}

int ticket_selftest_impl( const std::string &vectors_path )
{
    ticket_watchdog watchdog;
    selftest_counts counts;
    std::string secret;
    int64_t now = 0;
    std::string err;
    const bool file_ok = run_vector_cases( vectors_path, counts, secret, now, err );
    const int vector_ok = counts.ok;
    const int vector_fail = counts.fail;
    if( !file_ok ) {
        ticket_line( std::string( ticket_tag ) + " FAIL archivo de vectores: " + err );
        ticket_line( std::string( ticket_tag ) + " vectores: " + std::to_string( vector_ok ) +
                     " OK, " + std::to_string( vector_fail ) + " FAIL" );
        ticket_line( "RESULT: FAIL" );
        return 1;
    }
    selftest_counts extra;
    run_extra_cases( secret, now, extra );
    ticket_line( std::string( ticket_tag ) + " vectores: " + std::to_string( vector_ok ) + "/" +
                 std::to_string( vector_ok + vector_fail ) + " OK; casos propios: " +
                 std::to_string( extra.ok ) + "/" + std::to_string( extra.ok + extra.fail ) + " OK" );
    const bool pass = vector_fail == 0 && extra.fail == 0;
    ticket_line( pass ? "RESULT: PASS" : "RESULT: FAIL" );
    return pass ? 0 : 1;
}

} // namespace

std::string ticket_sign_for_test( const std::string &secret, const std::string &payload )
{
    return sign_for_test( secret, payload );
}

namespace server_headless
{

int run_ticket_selftest( const std::string &vectors_path )
{
    try {
        return ticket_selftest_impl( vectors_path );
    } catch( const std::exception &e ) {
        ticket_line( std::string( ticket_tag ) + " FAIL excepción: " + e.what() );
    } catch( ... ) {
        ticket_line( std::string( ticket_tag ) + " FAIL excepción desconocida" );
    }
    ticket_line( "RESULT: FAIL" );
    return 1;
}

} // namespace server_headless
