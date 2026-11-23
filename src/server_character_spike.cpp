// jsonb viability spike for a real avatar (I3, Task 7; --character-jsonb-spike).
// Only compiled into cataclysm-server with -DDB=ON (SERVER_DB_SOURCES).
//
// Boots the engine headless, gives a second avatar recognisable state, stores
// it with avatar::serialize/store (the same JsonOut path game::serialize uses
// for "player"), writes it into the REAL `characters` table of the test
// database with the engine role, reads it back, loads it into fresh avatars
// with avatar::deserialize/load and compares field by field and as JSON trees
// (semantically: key order and whitespace ignored). Also measures sizes and
// timings and probes the loader with empty/malformed/extra-key/missing-key
// data. Prints "[jsonb-spike] ..." lines and "RESULT: PASS|FAIL".

#include "server_headless.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "avatar.h"
#include "bodypart.h"
#include "calendar.h"
#include "character.h"
#include "coordinates.h"
#include "current_avatar.h"
#include "debug.h"
#include "filesystem.h"
#include "game.h"
#include "item.h"
#include "item_location.h"
#include "json.h"
#include "json_loader.h"
#include "map.h"
#include "path_info.h"
#include "pocket_type.h"
#include "ret_val.h"
#include "server_db.h"
#include "server_zone.h"
#include "skill.h"
#include "type_id.h"
#include "visitable.h"

namespace
{

const char *const sp_tag = "[jsonb-spike]";

// Recognisable avatar name: non-ASCII letters, a double quote and a backslash
// (UTF-8 and escaping through JsonOut, libpq and jsonb).
const char *const spike_name = "Pepa \"\xC3\x91" "and\xC3\xBA\" \\ spike";

const itype_id itype_backpack( "backpack" );
const itype_id itype_9mm( "9mm" );
const itype_id itype_rock( "rock" );
const itype_id itype_knife_combat( "knife_combat" );
const skill_id skill_survival( "survival" );
const efftype_id effect_bleed( "bleed" );
const efftype_id effect_took_prozac_visible( "took_prozac_visible" );
const trait_id trait_FLEET( "FLEET" );
const morale_type morale_food_good( "morale_food_good" );

void sp_line( const std::string &line )
{
    std::printf( "%s %s\n", sp_tag, line.c_str() );
    std::fflush( stdout );
}

long long sp_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

double sp_now_us()
{
    return static_cast<double>( std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch() ).count() );
}

// Same safety timer as the other engine selftests: a blocked step ends the
// process with a clear line instead of hanging forever.
class sp_watchdog
{
    public:
        sp_watchdog() {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~sp_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        sp_watchdog( const sp_watchdog & ) = delete;
        sp_watchdog &operator=( const sp_watchdog & ) = delete;

        void arm( int step, int seconds ) {
            step_.store( step );
            budget_s_.store( seconds );
            deadline_ms_.store( sp_now_ms() + seconds * 1000LL );
        }
        void disarm() {
            deadline_ms_.store( 0 );
        }

    private:
        void run() {
            while( !stop_.load() ) {
                const long long deadline = deadline_ms_.load();
                if( deadline != 0 && sp_now_ms() > deadline ) {
                    std::printf( "%s FAIL step %d: WATCHDOG: el paso no terminó en %d s (colgado); "
                                 "se aborta el proceso\nRESULT: FAIL\n", sp_tag, step_.load(),
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
            }
        }

        std::atomic<bool> stop_{ false };
        std::atomic<int> step_{ 0 };
        std::atomic<int> budget_s_{ 0 };
        std::atomic<long long> deadline_ms_{ 0 };
        std::thread thread_;
};

// ---------------------------------------------------------------------------
// Minimal strict JSON tree (RFC 8259): keeps object members in source order
// and duplicates, number tokens as written and strings both decoded and raw,
// so the spike can tell semantic differences from formatting ones. Rejects
// NaN/Infinity and any other non-JSON token.
// ---------------------------------------------------------------------------

struct jnode {
    enum class kind { object, array, string, number, boolean, null };
    kind k = kind::null;
    std::string text; // number: token; string: decoded UTF-8; boolean: true/false
    std::string raw;  // string: bytes between the quotes, as written
    std::vector<std::pair<std::string, jnode>> members;
    std::vector<jnode> items;
};

void append_utf8( std::string &out, unsigned long cp )
{
    if( cp < 0x80 ) {
        out += static_cast<char>( cp );
    } else if( cp < 0x800 ) {
        out += static_cast<char>( 0xC0 | ( cp >> 6 ) );
        out += static_cast<char>( 0x80 | ( cp & 0x3F ) );
    } else if( cp < 0x10000 ) {
        out += static_cast<char>( 0xE0 | ( cp >> 12 ) );
        out += static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) );
        out += static_cast<char>( 0x80 | ( cp & 0x3F ) );
    } else {
        out += static_cast<char>( 0xF0 | ( cp >> 18 ) );
        out += static_cast<char>( 0x80 | ( ( cp >> 12 ) & 0x3F ) );
        out += static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) );
        out += static_cast<char>( 0x80 | ( cp & 0x3F ) );
    }
}

class jparser
{
    public:
        explicit jparser( const std::string &s ) : s_( s ) {}

        bool parse( jnode &out, std::string &err ) {
            try {
                ws();
                value( out, "$", 0 );
                ws();
                if( pos_ != s_.size() ) {
                    fail( "datos tras el valor" );
                }
                return true;
            } catch( const std::runtime_error &e ) {
                err = e.what();
                return false;
            }
        }

        int duplicate_keys = 0;
        std::vector<std::string> duplicate_paths;
        int non_finite_tokens = 0;

    private:
        [[noreturn]] void fail( const std::string &why ) const {
            throw std::runtime_error( why + " en el byte " + std::to_string( pos_ ) );
        }
        void ws() {
            while( pos_ < s_.size() && ( s_[pos_] == ' ' || s_[pos_] == '\n' || s_[pos_] == '\r' ||
                                         s_[pos_] == '\t' ) ) {
                ++pos_;
            }
        }
        bool lit( const char *word ) {
            const std::string w( word );
            if( s_.compare( pos_, w.size(), w ) == 0 ) {
                pos_ += w.size();
                return true;
            }
            return false;
        }
        unsigned long hex4() {
            if( pos_ + 4 > s_.size() ) {
                fail( "escape \\u corto" );
            }
            unsigned long v = 0;
            for( int i = 0; i < 4; ++i ) {
                const char c = s_[pos_++];
                v <<= 4;
                if( c >= '0' && c <= '9' ) {
                    v |= static_cast<unsigned long>( c - '0' );
                } else if( c >= 'a' && c <= 'f' ) {
                    v |= static_cast<unsigned long>( c - 'a' + 10 );
                } else if( c >= 'A' && c <= 'F' ) {
                    v |= static_cast<unsigned long>( c - 'A' + 10 );
                } else {
                    fail( "escape \\u no hexadecimal" );
                }
            }
            return v;
        }
        void parse_string( std::string &decoded, std::string &raw ) {
            ++pos_; // opening quote
            const size_t start = pos_;
            while( true ) {
                if( pos_ >= s_.size() ) {
                    fail( "cadena sin cerrar" );
                }
                const unsigned char c = static_cast<unsigned char>( s_[pos_] );
                if( c == '"' ) {
                    raw = s_.substr( start, pos_ - start );
                    ++pos_;
                    return;
                }
                if( c < 0x20 ) {
                    fail( "carácter de control sin escapar en una cadena" );
                }
                if( c != '\\' ) {
                    decoded += static_cast<char>( c );
                    ++pos_;
                    continue;
                }
                ++pos_;
                if( pos_ >= s_.size() ) {
                    fail( "escape al final" );
                }
                const char e = s_[pos_++];
                switch( e ) {
                    case '"':
                        decoded += '"';
                        break;
                    case '\\':
                        decoded += '\\';
                        break;
                    case '/':
                        decoded += '/';
                        break;
                    case 'b':
                        decoded += '\b';
                        break;
                    case 'f':
                        decoded += '\f';
                        break;
                    case 'n':
                        decoded += '\n';
                        break;
                    case 'r':
                        decoded += '\r';
                        break;
                    case 't':
                        decoded += '\t';
                        break;
                    case 'u': {
                        unsigned long cp = hex4();
                        if( cp >= 0xD800 && cp <= 0xDBFF ) {
                            if( !lit( "\\u" ) ) {
                                fail( "sustituto alto sin pareja" );
                            }
                            const unsigned long lo = hex4();
                            if( lo < 0xDC00 || lo > 0xDFFF ) {
                                fail( "sustituto bajo inválido" );
                            }
                            cp = 0x10000 + ( ( cp - 0xD800 ) << 10 ) + ( lo - 0xDC00 );
                        } else if( cp >= 0xDC00 && cp <= 0xDFFF ) {
                            fail( "sustituto bajo suelto" );
                        }
                        append_utf8( decoded, cp );
                        break;
                    }
                    default:
                        fail( "escape inválido" );
                }
            }
        }
        void parse_number( std::string &tok ) {
            const size_t start = pos_;
            auto digit = [this]() {
                return pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9';
            };
            if( pos_ < s_.size() && s_[pos_] == '-' ) {
                ++pos_;
            }
            if( !digit() ) {
                fail( "número inválido" );
            }
            if( s_[pos_] == '0' ) {
                ++pos_;
            } else {
                while( digit() ) {
                    ++pos_;
                }
            }
            if( pos_ < s_.size() && s_[pos_] == '.' ) {
                ++pos_;
                if( !digit() ) {
                    fail( "número inválido (sin decimales)" );
                }
                while( digit() ) {
                    ++pos_;
                }
            }
            if( pos_ < s_.size() && ( s_[pos_] == 'e' || s_[pos_] == 'E' ) ) {
                ++pos_;
                if( pos_ < s_.size() && ( s_[pos_] == '+' || s_[pos_] == '-' ) ) {
                    ++pos_;
                }
                if( !digit() ) {
                    fail( "número inválido (exponente)" );
                }
                while( digit() ) {
                    ++pos_;
                }
            }
            tok = s_.substr( start, pos_ - start );
        }
        void value( jnode &out, const std::string &path, int depth ) {
            if( depth > 512 ) {
                fail( "anidamiento excesivo" );
            }
            if( pos_ >= s_.size() ) {
                fail( "fin inesperado" );
            }
            const char c = s_[pos_];
            if( c == '{' ) {
                out.k = jnode::kind::object;
                ++pos_;
                ws();
                if( pos_ < s_.size() && s_[pos_] == '}' ) {
                    ++pos_;
                    return;
                }
                while( true ) {
                    ws();
                    if( pos_ >= s_.size() || s_[pos_] != '"' ) {
                        fail( "se esperaba una clave" );
                    }
                    std::string key;
                    std::string raw;
                    parse_string( key, raw );
                    for( const auto &m : out.members ) {
                        if( m.first == key ) {
                            ++duplicate_keys;
                            if( duplicate_paths.size() < 10 ) {
                                duplicate_paths.push_back( path + "." + key );
                            }
                            break;
                        }
                    }
                    ws();
                    if( pos_ >= s_.size() || s_[pos_] != ':' ) {
                        fail( "se esperaba ':'" );
                    }
                    ++pos_;
                    ws();
                    jnode child;
                    value( child, path + "." + key, depth + 1 );
                    out.members.emplace_back( key, std::move( child ) );
                    ws();
                    if( pos_ < s_.size() && s_[pos_] == ',' ) {
                        ++pos_;
                        continue;
                    }
                    if( pos_ < s_.size() && s_[pos_] == '}' ) {
                        ++pos_;
                        return;
                    }
                    fail( "se esperaba ',' o '}'" );
                }
            }
            if( c == '[' ) {
                out.k = jnode::kind::array;
                ++pos_;
                ws();
                if( pos_ < s_.size() && s_[pos_] == ']' ) {
                    ++pos_;
                    return;
                }
                while( true ) {
                    ws();
                    jnode child;
                    value( child, path + "[" + std::to_string( out.items.size() ) + "]", depth + 1 );
                    out.items.push_back( std::move( child ) );
                    ws();
                    if( pos_ < s_.size() && s_[pos_] == ',' ) {
                        ++pos_;
                        continue;
                    }
                    if( pos_ < s_.size() && s_[pos_] == ']' ) {
                        ++pos_;
                        return;
                    }
                    fail( "se esperaba ',' o ']'" );
                }
            }
            if( c == '"' ) {
                out.k = jnode::kind::string;
                parse_string( out.text, out.raw );
                return;
            }
            if( lit( "true" ) ) {
                out.k = jnode::kind::boolean;
                out.text = "true";
                return;
            }
            if( lit( "false" ) ) {
                out.k = jnode::kind::boolean;
                out.text = "false";
                return;
            }
            if( lit( "null" ) ) {
                out.k = jnode::kind::null;
                return;
            }
            if( c == '-' || ( c >= '0' && c <= '9' ) ) {
                const size_t save = pos_;
                if( c == '-' && ( lit( "-nan" ) || lit( "-inf" ) ) ) {
                    pos_ = save;
                    ++non_finite_tokens;
                    fail( "número no finito (-nan/-inf)" );
                }
                out.k = jnode::kind::number;
                parse_number( out.text );
                return;
            }
            if( lit( "nan" ) || lit( "NaN" ) || lit( "inf" ) || lit( "Infinity" ) ) {
                ++non_finite_tokens;
                fail( "número no finito (NaN/Infinity)" );
            }
            fail( "token no válido" );
        }

        const std::string &s_;
        size_t pos_ = 0;
};

// Whether `s` is valid UTF-8 (no overlongs, no surrogates, <= U+10FFFF).
// Returns the offset of the first bad byte, or npos.
size_t first_invalid_utf8( const std::string &s )
{
    size_t i = 0;
    while( i < s.size() ) {
        const unsigned char c = static_cast<unsigned char>( s[i] );
        if( c < 0x80 ) {
            ++i;
            continue;
        }
        int n = 0;
        unsigned long cp = 0;
        unsigned long min = 0;
        if( ( c & 0xE0 ) == 0xC0 ) {
            n = 1;
            cp = c & 0x1F;
            min = 0x80;
        } else if( ( c & 0xF0 ) == 0xE0 ) {
            n = 2;
            cp = c & 0x0F;
            min = 0x800;
        } else if( ( c & 0xF8 ) == 0xF0 ) {
            n = 3;
            cp = c & 0x07;
            min = 0x10000;
        } else {
            return i;
        }
        for( int k = 1; k <= n; ++k ) {
            if( i + k >= s.size() ) {
                return i;
            }
            const unsigned char cc = static_cast<unsigned char>( s[i + k] );
            if( ( cc & 0xC0 ) != 0x80 ) {
                return i;
            }
            cp = ( cp << 6 ) | ( cc & 0x3F );
        }
        if( cp < min || cp > 0x10FFFF || ( cp >= 0xD800 && cp <= 0xDFFF ) ) {
            return i;
        }
        i += n + 1;
    }
    return std::string::npos;
}

// Formatting differences found while diffing (not semantic losses).
struct norm_stats {
    int number_format = 0; // same value, different token (e.g. 1.500000 vs 1.5)
    int string_escape = 0; // same text, different escaping
    int key_order = 0;     // objects whose (deduplicated) key order differs
    std::vector<std::string> number_examples;
    std::vector<std::string> escape_examples;
};

// Index of the LAST member named `key` (jsonb keeps the last duplicate).
const jnode *member( const jnode &obj, const std::string &key )
{
    const jnode *found = nullptr;
    for( const auto &m : obj.members ) {
        if( m.first == key ) {
            found = &m.second;
        }
    }
    return found;
}

std::vector<std::string> unique_keys( const jnode &obj )
{
    std::vector<std::string> keys;
    for( const auto &m : obj.members ) {
        if( std::find( keys.begin(), keys.end(), m.first ) == keys.end() ) {
            keys.push_back( m.first );
        }
    }
    return keys;
}

const char *kind_name( jnode::kind k )
{
    switch( k ) {
        case jnode::kind::object:
            return "objeto";
        case jnode::kind::array:
            return "array";
        case jnode::kind::string:
            return "cadena";
        case jnode::kind::number:
            return "número";
        case jnode::kind::boolean:
            return "booleano";
        case jnode::kind::null:
            return "null";
    }
    return "?";
}

std::string short_text( const std::string &s, size_t cap = 60 )
{
    if( s.size() <= cap ) {
        return s;
    }
    return s.substr( 0, cap ) + "...";
}

// Semantic diff: key order and whitespace ignored, numbers compared by value,
// strings by decoded text; every differing path goes to `out` (`total` counts
// them all, `out` keeps at most `cap`).
void jdiff( const jnode &a, const jnode &b, const std::string &path, std::vector<std::string> &out,
            int &total, size_t cap, norm_stats &st )
{
    auto add = [&]( const std::string & what ) {
        ++total;
        if( out.size() < cap ) {
            out.push_back( path + ": " + what );
        }
    };
    if( a.k != b.k ) {
        add( std::string( kind_name( a.k ) ) + " -> " + kind_name( b.k ) );
        return;
    }
    switch( a.k ) {
        case jnode::kind::object: {
            const std::vector<std::string> ka = unique_keys( a );
            const std::vector<std::string> kb = unique_keys( b );
            if( ka != kb ) {
                ++st.key_order;
            }
            for( const std::string &k : ka ) {
                const jnode *vb = member( b, k );
                if( vb == nullptr ) {
                    add( "clave \"" + k + "\" solo en el primero" );
                } else {
                    jdiff( *member( a, k ), *vb, path + "." + k, out, total, cap, st );
                }
            }
            for( const std::string &k : kb ) {
                if( member( a, k ) == nullptr ) {
                    add( "clave \"" + k + "\" solo en el segundo" );
                }
            }
            return;
        }
        case jnode::kind::array: {
            if( a.items.size() != b.items.size() ) {
                add( "array de " + std::to_string( a.items.size() ) + " -> " +
                     std::to_string( b.items.size() ) + " elementos" );
            }
            const size_t n = std::min( a.items.size(), b.items.size() );
            for( size_t i = 0; i < n; ++i ) {
                jdiff( a.items[i], b.items[i], path + "[" + std::to_string( i ) + "]", out, total, cap, st );
            }
            return;
        }
        case jnode::kind::number: {
            if( a.text == b.text ) {
                return;
            }
            const long double va = std::strtold( a.text.c_str(), nullptr );
            const long double vb = std::strtold( b.text.c_str(), nullptr );
            if( va == vb ) {
                ++st.number_format;
                if( st.number_examples.size() < 5 ) {
                    st.number_examples.push_back( path + " " + a.text + " -> " + b.text );
                }
            } else {
                add( a.text + " -> " + b.text );
            }
            return;
        }
        case jnode::kind::string: {
            if( a.text != b.text ) {
                add( "\"" + short_text( a.text ) + "\" -> \"" + short_text( b.text ) + "\"" );
            } else if( a.raw != b.raw ) {
                ++st.string_escape;
                if( st.escape_examples.size() < 5 ) {
                    st.escape_examples.push_back( path + " \"" + short_text( a.raw ) + "\" -> \"" +
                                                  short_text( b.raw ) + "\"" );
                }
            }
            return;
        }
        case jnode::kind::boolean:
            if( a.text != b.text ) {
                add( a.text + " -> " + b.text );
            }
            return;
        case jnode::kind::null:
            return;
    }
}

void emit_string( std::string &out, const std::string &s )
{
    out += '"';
    for( const char ch : s ) {
        const unsigned char c = static_cast<unsigned char>( ch );
        if( c == '"' ) {
            out += "\\\"";
        } else if( c == '\\' ) {
            out += "\\\\";
        } else if( c < 0x20 ) {
            char buf[8];
            std::snprintf( buf, sizeof( buf ), "\\u%04x", static_cast<unsigned>( c ) );
            out += buf;
        } else {
            out += ch;
        }
    }
    out += '"';
}

// Compact JSON text of a tree (members in stored order, duplicates kept).
void emit( std::string &out, const jnode &n )
{
    switch( n.k ) {
        case jnode::kind::object: {
            out += '{';
            bool first = true;
            for( const auto &m : n.members ) {
                if( !first ) {
                    out += ',';
                }
                first = false;
                emit_string( out, m.first );
                out += ':';
                emit( out, m.second );
            }
            out += '}';
            return;
        }
        case jnode::kind::array: {
            out += '[';
            for( size_t i = 0; i < n.items.size(); ++i ) {
                if( i != 0 ) {
                    out += ',';
                }
                emit( out, n.items[i] );
            }
            out += ']';
            return;
        }
        case jnode::kind::string:
            emit_string( out, n.text );
            return;
        case jnode::kind::number:
        case jnode::kind::boolean:
            out += n.text;
            return;
        case jnode::kind::null:
            out += "null";
            return;
    }
}

bool parse_tree( const std::string &text, jnode &out, std::string &err, int *dups = nullptr,
                 std::vector<std::string> *dup_paths = nullptr )
{
    jparser p( text );
    const bool ok = p.parse( out, err );
    if( dups != nullptr ) {
        *dups = p.duplicate_keys;
    }
    if( dup_paths != nullptr ) {
        *dup_paths = p.duplicate_paths;
    }
    return ok;
}

// Copy of `n` without the "uid" members of items nested in a container (path
// under ".contents.contents") and with "$.traits" sorted. Nothing else.
void engine_normalise_in( jnode &n, const std::string &path )
{
    if( n.k == jnode::kind::object ) {
        if( path.find( ".contents.contents" ) != std::string::npos ) {
            n.members.erase( std::remove_if( n.members.begin(), n.members.end(),
            []( const std::pair<std::string, jnode> &m ) {
                return m.first == "uid";
            } ), n.members.end() );
        }
        for( auto &m : n.members ) {
            engine_normalise_in( m.second, path + "." + m.first );
        }
    } else if( n.k == jnode::kind::array ) {
        for( size_t i = 0; i < n.items.size(); ++i ) {
            engine_normalise_in( n.items[i], path + "[" + std::to_string( i ) + "]" );
        }
        if( path == "$.traits" ) {
            std::sort( n.items.begin(), n.items.end(), []( const jnode & x, const jnode & y ) {
                return x.text < y.text;
            } );
        }
    }
}

jnode engine_normalised( const jnode &n )
{
    jnode out = n;
    engine_normalise_in( out, "$" );
    return out;
}

// ---------------------------------------------------------------------------
// Engine side
// ---------------------------------------------------------------------------

// What the engine's save code does for "player": JsonOut + avatar::serialize
// (start_object, avatar::store, end_object). Compact (game.cpp uses pretty
// print for the file; the database does not need it).
std::string store_text( const avatar &a )
{
    std::ostringstream os;
    JsonOut jo( os );
    a.serialize( jo );
    return os.str();
}

// What game::unserialize does for "player": a JsonObject read into the avatar
// with avatar::deserialize (allow_omitted_members + avatar::load). Swapped in
// so engine code reached through get_avatar() sees the avatar being loaded.
bool load_avatar( avatar &into, const std::string &text, std::string &err )
{
    try {
        swap_avatar as_loaded( into );
        JsonValue jv = json_loader::from_string( text );
        JsonObject jo = jv.get_object();
        into.deserialize( jo );
        return true;
    } catch( const std::exception &e ) {
        err = e.what();
        return false;
    }
}

// Debug log size/tail (see hm_debug_log_count in server_headless.cpp: a write
// larger than the filebuf buffer forces the pending bytes to the file).
std::string debug_log_text()
{
    DebugLog( D_INFO, D_MAIN ) << "jsonb-spike log sync " << std::string( 1100, '.' );
    return read_entire_file( PATH_INFO::debug().generic_u8string() );
}

// New debug log lines after `offset`, without the spike's own sync lines.
std::vector<std::string> debug_log_new_lines( size_t offset )
{
    const std::string log = debug_log_text();
    std::vector<std::string> lines;
    if( offset >= log.size() ) {
        return lines;
    }
    std::istringstream is( log.substr( offset ) );
    std::string line;
    while( std::getline( is, line ) ) {
        if( line.empty() || line.find( "jsonb-spike log sync" ) != std::string::npos ) {
            continue;
        }
        lines.push_back( line );
    }
    return lines;
}

std::string describe_log( const std::vector<std::string> &lines )
{
    // Shows the message lines, not the backtrace frames ("  #3 ...",
    // "(dbghelp: ...)") that debugmsg prints before the message.
    std::string out = std::to_string( lines.size() ) + " líneas nuevas en debug.log";
    int shown = 0;
    for( const std::string &l : lines ) {
        if( shown >= 3 || l.empty() || l[0] == ' ' || l[0] == '\t' || l[0] == '(' ||
            l.find( "error message will follow backtrace" ) != std::string::npos ) {
            continue;
        }
        out += " | " + short_text( l, 220 );
        ++shown;
    }
    return out;
}

std::string tri( const tripoint_abs_ms &p )
{
    return std::to_string( p.x() ) + "," + std::to_string( p.y() ) + "," + std::to_string( p.z() );
}

std::string item_key( const item &it )
{
    return it.typeId().str() + "x" + std::to_string( it.charges );
}

std::string join_sorted( std::vector<std::string> v )
{
    std::sort( v.begin(), v.end() );
    std::string out;
    for( const std::string &s : v ) {
        out += ( out.empty() ? "" : " " ) + s;
    }
    return out;
}

// The gameplay facts compared field by field (ordered key -> value).
std::vector<std::pair<std::string, std::string>> facts( const avatar &a )
{
    std::vector<std::pair<std::string, std::string>> f;
    f.emplace_back( "name", a.name );
    f.emplace_back( "id", std::to_string( a.getID().get_value() ) );
    f.emplace_back( "pos_abs", tri( a.pos_abs() ) );
    for( const bodypart_id &bp : a.get_all_body_parts() ) {
        f.emplace_back( "hp." + bp.id().str(), std::to_string( a.get_part_hp_cur( bp ) ) + "/" +
                        std::to_string( a.get_part_hp_max( bp ) ) );
    }
    const std::vector<const item *> all = a.items_with( []( const item & ) {
        return true;
    } );
    std::vector<std::string> keys;
    keys.reserve( all.size() );
    for( const item *it : all ) {
        keys.push_back( item_key( *it ) );
    }
    f.emplace_back( "items.count", std::to_string( all.size() ) );
    f.emplace_back( "items.all", join_sorted( keys ) );
    std::vector<std::string> bp_contents;
    int backpacks = 0;
    for( const item *it : all ) {
        if( it->typeId() == itype_backpack ) {
            ++backpacks;
            for( const item *in : it->all_items_top( pocket_type::CONTAINER ) ) {
                bp_contents.push_back( item_key( *in ) );
            }
        }
    }
    f.emplace_back( "backpack.count", std::to_string( backpacks ) );
    f.emplace_back( "backpack.contents", join_sorted( bp_contents ) );
    const item_location w = a.get_wielded_item();
    f.emplace_back( "wielded", w ? item_key( *w ) : std::string( "(nada)" ) );
    const SkillLevel &sk = a.get_skill_level_object( skill_survival );
    f.emplace_back( "skill.survival", "level=" + std::to_string( sk.level() ) + " exercise_raw=" +
                    std::to_string( sk.exercise( true ) ) + " knowledge=" + std::to_string( sk.knowledgeLevel() ) +
                    " knowledge_exp_raw=" + std::to_string( sk.knowledgeExperience( true ) ) );
    f.emplace_back( "effect.bleed.arm_l", "int=" + std::to_string( a.get_effect_int( effect_bleed,
                    bodypart_id( "arm_l" ) ) ) + " dur=" + std::to_string( to_turns<int>( a.get_effect_dur(
                                effect_bleed, bodypart_id( "arm_l" ) ) ) ) );
    f.emplace_back( "effect.took_prozac_visible", "dur=" + std::to_string( to_turns<int>
                    ( a.get_effect_dur( effect_took_prozac_visible ) ) ) );
    std::vector<std::string> muts;
    for( const trait_id &t : a.get_mutations() ) {
        muts.push_back( t.str() );
    }
    f.emplace_back( "mutations", join_sorted( muts ) );
    f.emplace_back( "trait.FLEET", a.has_trait( trait_FLEET ) ? "yes" : "no" );
    f.emplace_back( "stats.base", "str=" + std::to_string( a.get_str_base() ) + " dex=" +
                    std::to_string( a.get_dex_base() ) + " int=" + std::to_string( a.get_int_base() ) + " per=" +
                    std::to_string( a.get_per_base() ) );
    f.emplace_back( "needs", "hunger=" + std::to_string( a.get_hunger() ) + " thirst=" +
                    std::to_string( a.get_thirst() ) + " stamina=" + std::to_string( a.get_stamina() ) );
    f.emplace_back( "morale.food_good", std::to_string( a.has_morale( morale_food_good ) ) );
    return f;
}

// Differences between two fact lists ("key: a -> b").
std::vector<std::string> fact_diff( const std::vector<std::pair<std::string, std::string>> &a,
                                    const std::vector<std::pair<std::string, std::string>> &b )
{
    std::map<std::string, std::string> mb( b.begin(), b.end() );
    std::vector<std::string> out;
    for( const auto &kv : a ) {
        const auto it = mb.find( kv.first );
        if( it == mb.end() ) {
            out.push_back( kv.first + ": falta en el segundo" );
        } else if( it->second != kv.second ) {
            out.push_back( kv.first + ": " + short_text( kv.second, 200 ) + " -> " +
                           short_text( it->second, 200 ) );
        }
        if( it != mb.end() ) {
            mb.erase( it );
        }
    }
    for( const auto &kv : mb ) {
        out.push_back( kv.first + ": falta en el primero" );
    }
    return out;
}

std::string fact( const std::vector<std::pair<std::string, std::string>> &f,
                  const std::string &key )
{
    for( const auto &kv : f ) {
        if( kv.first == key ) {
            return kv.second;
        }
    }
    return std::string();
}

// Median and p99 (nearest rank) of samples in microseconds, printed in ms.
std::string stats_ms( std::vector<double> v, double *median_out = nullptr,
                      double *p99_out = nullptr )
{
    if( v.empty() ) {
        return "sin muestras";
    }
    std::sort( v.begin(), v.end() );
    const size_t n = v.size();
    const double median = n % 2 == 1 ? v[n / 2] : ( v[n / 2 - 1] + v[n / 2] ) / 2.0;
    const size_t rank = static_cast<size_t>( std::ceil( 0.99 * static_cast<double>( n ) ) );
    const double p99 = v[std::max<size_t>( rank, 1 ) - 1];
    if( median_out != nullptr ) {
        *median_out = median / 1000.0;
    }
    if( p99_out != nullptr ) {
        *p99_out = p99 / 1000.0;
    }
    char buf[160];
    std::snprintf( buf, sizeof( buf ), "n=%zu median=%.3f ms p99=%.3f ms min=%.3f ms max=%.3f ms", n,
                   median / 1000.0, p99 / 1000.0, v.front() / 1000.0, v.back() / 1000.0 );
    return buf;
}

int sp_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\n", sp_tag, step, reason.c_str() );
    std::printf( "RESULT: FAIL\n" );
    std::fflush( stdout );
    server_headless::shutdown();
    return 1;
}

void sp_ok( int step, const std::string &what )
{
    sp_line( "OK step " + std::to_string( step ) + ": " + what );
}

std::string describe( const db_result &r )
{
    if( r.ok ) {
        return "ok (" + std::to_string( r.rows.size() ) + " filas, " + std::to_string( r.affected ) +
               " afectadas)";
    }
    return "SQLSTATE " + ( r.sqlstate.empty() ? std::string( "(vacío)" ) : r.sqlstate ) + ": " +
           r.error;
}

bool is_uuid( const std::string &s )
{
    if( s.size() != 36 ) {
        return false;
    }
    for( size_t i = 0; i < s.size(); ++i ) {
        const char c = s[i];
        if( i == 8 || i == 13 || i == 18 || i == 23 ) {
            if( c != '-' ) {
                return false;
            }
        } else if( !( ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ) ) ) {
            return false;
        }
    }
    return true;
}

std::string env_or_empty( const char *name )
{
    const char *v = std::getenv( name );
    return v == nullptr ? std::string() : std::string( v );
}

// Top-level object `tree` without member `key` (all its occurrences).
jnode without_key( const jnode &tree, const std::string &key )
{
    jnode out = tree;
    out.members.erase( std::remove_if( out.members.begin(), out.members.end(),
    [&key]( const std::pair<std::string, jnode> &m ) {
        return m.first == key;
    } ), out.members.end() );
    return out;
}

const char *const insert_sql =
    "insert into characters (account_id, world_id, name, status, pos_x, pos_y, pos_z, data, "
    "version, saved_at) values ($1::uuid, $2::uuid, $3, $4, $5::int, $6::int, $7::int, $8::jsonb, "
    "0, now()) returning id::text, version";
// The versioned save statement of the plan (Task 8).
const char *const update_sql =
    "update characters set data=$1::jsonb, version=version+1, saved_at=now() "
    "where id=$2 and version=$3";
const char *const read_sql =
    "select data::text, name, pos_x, pos_y, pos_z, version, octet_length(data::text) "
    "from characters where id = $1::uuid";

int run_spike_impl( const std::string &user_dir, const std::string &sabotage, int &step )
{
    sp_watchdog watchdog;
    std::string err;

    // 0. Environment and database (before the slow engine boot).
    step = 0;
    watchdog.arm( 0, 30 );
    const std::string url = env_or_empty( "DATABASE_URL" );
    const std::string account_id = env_or_empty( "SPIKE_ACCOUNT_ID" );
    const std::string world_id = env_or_empty( "SPIKE_WORLD_ID" );
    if( url.empty() ) {
        return sp_fail( 0, "falta DATABASE_URL (lanzar con infra/engine-spike.sh / make -C infra "
                        "engine-spike, que pasa por infra/engine-env.sh)" );
    }
    if( !is_uuid( account_id ) || !is_uuid( world_id ) ) {
        return sp_fail( 0, "SPIKE_ACCOUNT_ID / SPIKE_WORLD_ID ausentes o no son uuid (los crea "
                        "infra/engine-spike.sh)" );
    }
    if( !sabotage.empty() && sabotage != "truncate" && sabotage != "drop-skills" ) {
        return sp_fail( 0, "sabotaje desconocido: " + sabotage );
    }
    std::unique_ptr<server_db> db = server_db::connect( url, err );
    if( !db ) {
        return sp_fail( 0, "no conecta con la base: " + err );
    }
    {
        const db_result r = db->query( "select current_user::text, current_database()::text, "
                                       "(select rolsuper from pg_roles where rolname = current_user)::text" );
        if( !r.ok || r.rows.size() != 1 ) {
            return sp_fail( 0, "consulta de sesión: " + describe( r ) );
        }
        if( r.value( 0, 0 ) != "cdda_engine" || r.value( 0, 2 ) != "false" ) {
            return sp_fail( 0, "el rol es '" + r.value( 0, 0 ) + "' (superusuario=" + r.value( 0, 2 ) +
                            "): se exige cdda_engine" );
        }
        if( r.value( 0, 1 ) != "cdda_test" ) {
            return sp_fail( 0, "la base es '" + r.value( 0, 1 ) + "': el spike solo corre en cdda_test" );
        }
        sp_ok( 0, "conectado como cdda_engine (no superusuario) a cdda_test; cuenta y mundo "
               "desechables recibidos" + std::string( sabotage.empty() ? "" : "; SABOTAJE=" + sabotage ) );
    }

    // 1. Boot.
    step = 1;
    watchdog.arm( 1, 900 );
    const long long boot_t0 = sp_now_ms();
    if( !server_headless::boot( "JsonbSpike", user_dir, true, err ) ) {
        return sp_fail( 1, err );
    }
    sp_ok( 1, "motor arrancado sin pantalla (mundo JsonbSpike, " + std::to_string( sp_now_ms() -
            boot_t0 ) + " ms)" );

    // 2. A second avatar with recognisable state.
    step = 2;
    watchdog.arm( 2, 120 );
    avatar *b = server_headless::add_extra_avatar( spike_name, err );
    if( b == nullptr ) {
        return sp_fail( 2, "add_extra_avatar: " + err );
    }
    map &here = get_map();
    const tripoint_abs_ms spawn = b->pos_abs();
    {
        // Position: a free tile 4-12 tiles from where add_extra_avatar put it.
        const tripoint_bub_ms centre = b->pos_bub();
        std::optional<tripoint_bub_ms> spot;
        for( const tripoint_bub_ms &p : closest_points_first( centre, 12 ) ) {
            if( std::max( std::abs( p.x() - centre.x() ), std::abs( p.y() - centre.y() ) ) < 4 ||
                p.z() != centre.z() || !server_headless::internal::good_start_tile( here, p ) ) {
                continue;
            }
            bool taken = false;
            for( const avatar *o : g->all_avatars() ) {
                taken = taken || o->pos_bub() == p;
            }
            if( !taken ) {
                spot = p;
                break;
            }
        }
        if( !spot ) {
            return sp_fail( 2, "no hay casilla libre a 4-12 casillas para mover el avatar" );
        }
        b->setpos( here, *spot );
    }
    // Stats before the damage (strength changes the HP maximum).
    b->set_str_base( 13 );
    b->set_dex_base( 7 );
    b->set_int_base( 11 );
    b->set_per_base( 9 );
    b->set_mutation( trait_FLEET );
    const bodypart_id arm_l( "arm_l" );
    b->set_part_hp_cur( arm_l, std::max( 1, b->get_part_hp_max( arm_l ) - 7 ) );
    {
        item bp( itype_backpack );
        const ret_val<void> r1 = bp.put_in( item( itype_9mm, calendar::turn, 23 ),
                                            pocket_type::CONTAINER );
        const ret_val<void> r2 = bp.put_in( item( itype_rock ), pocket_type::CONTAINER );
        if( !r1.success() || !r2.success() ) {
            return sp_fail( 2, "no se pudo meter 9mm x23 / rock en la mochila: " + r1.str() + " / " +
                            r2.str() );
        }
        swap_avatar as_b( *b );
        if( !b->wear_item( bp, false ) ) {
            return sp_fail( 2, "wear_item(backpack) falló" );
        }
        item knife( itype_knife_combat );
        if( !b->wield( knife ) ) {
            return sp_fail( 2, "wield(knife_combat) falló" );
        }
    }
    b->set_skill_level( skill_survival, 3 );
    b->get_skill_level_object( skill_survival ).set_exercise( 1234, true );
    b->add_effect( effect_bleed, 15_minutes, arm_l, false, 2 );
    b->add_effect( effect_took_prozac_visible, 2_hours );
    b->set_hunger( 150 );
    b->set_thirst( 120 );
    b->set_stamina( b->get_stamina_max() / 2 );
    b->add_morale( morale_food_good, 15, 20, 2_hours, 30_minutes );

    const std::vector<std::pair<std::string, std::string>> f_orig = facts( *b );
    {
        // The state must really be there (a no-op setter would make the
        // comparison vacuous).
        std::vector<std::string> missing;
        if( b->pos_abs() == spawn ) {
            missing.emplace_back( "posición sin cambiar" );
        }
        if( b->get_part_hp_cur( arm_l ) >= b->get_part_hp_max( arm_l ) ) {
            missing.emplace_back( "brazo izquierdo sin daño" );
        }
        if( fact( f_orig, "backpack.contents" ).find( "9mmx23" ) == std::string::npos ||
            fact( f_orig, "backpack.contents" ).find( "rockx" ) == std::string::npos ) {
            missing.emplace_back( "mochila sin 9mm x23 o sin rock: " + fact( f_orig, "backpack.contents" ) );
        }
        if( fact( f_orig, "wielded" ).rfind( "knife_combat", 0 ) != 0 ) {
            missing.emplace_back( "arma empuñada " + fact( f_orig, "wielded" ) );
        }
        const SkillLevel &sk = b->get_skill_level_object( skill_survival );
        if( sk.level() != 3 || sk.exercise( true ) <= 0 ) {
            missing.emplace_back( "survival " + fact( f_orig, "skill.survival" ) );
        }
        if( b->get_effect_int( effect_bleed, arm_l ) <= 0 ||
            b->get_effect_dur( effect_took_prozac_visible ) <= 0_turns ) {
            missing.emplace_back( "efectos ausentes" );
        }
        if( !b->has_trait( trait_FLEET ) ) {
            missing.emplace_back( "sin FLEET" );
        }
        if( b->get_str_base() != 13 || b->get_hunger() != 150 || b->get_thirst() != 120 ||
            b->has_morale( morale_food_good ) <= 0 ) {
            missing.emplace_back( "estadísticas/necesidades/moral no aplicadas" );
        }
        if( !missing.empty() ) {
            std::string all;
            for( const std::string &m : missing ) {
                all += ( all.empty() ? "" : "; " ) + m;
            }
            return sp_fail( 2, "estado reconocible no aplicado: " + all );
        }
        std::string list;
        for( const auto &kv : f_orig ) {
            if( kv.first.rfind( "hp.", 0 ) == 0 && kv.first != "hp.arm_l" ) {
                continue;
            }
            if( kv.first == "items.all" ) {
                continue;
            }
            list += ( list.empty() ? "" : "; " ) + kv.first + "=" + short_text( kv.second, 120 );
        }
        sp_ok( 2, "avatar B con estado reconocible: " + list );
        sp_line( "INFO items.all (" + fact( f_orig, "items.count" ) + "): " + short_text( fact( f_orig,
                 "items.all" ), 400 ) );
    }

    // 3. Serialize (store) and check the text.
    step = 3;
    watchdog.arm( 3, 60 );
    const std::string t0 = store_text( *b );
    jnode tree_t0;
    int dups_t0 = 0;
    std::vector<std::string> dup_paths_t0;
    {
        const size_t bad = first_invalid_utf8( t0 );
        if( bad != std::string::npos ) {
            return sp_fail( 3, "avatar::store produce UTF-8 inválido en el byte " + std::to_string( bad ) );
        }
        if( !parse_tree( t0, tree_t0, err, &dups_t0, &dup_paths_t0 ) ) {
            return sp_fail( 3, "avatar::store no produce JSON estricto (RFC 8259): " + err +
                            " (NaN/Infinity u otro token)" );
        }
        if( tree_t0.k != jnode::kind::object ) {
            return sp_fail( 3, "avatar::store no produce un objeto" );
        }
        std::string dup_list;
        for( const std::string &p : dup_paths_t0 ) {
            dup_list += " " + p;
        }
        sp_ok( 3, "avatar::store -> " + std::to_string( t0.size() ) + " bytes de JSON compacto, " +
               std::to_string( tree_t0.members.size() ) + " claves de primer nivel, UTF-8 válido, sin "
               "NaN/Infinity (parser estricto), claves duplicadas=" + std::to_string( dups_t0 ) + dup_list );
        std::ostringstream pretty;
        JsonOut jp( pretty, true );
        b->serialize( jp );
        sp_line( "INFO tamaño con pretty-print (como el archivo .sav del juego): " +
                 std::to_string( pretty.str().size() ) + " bytes" );
    }

    // 4. INSERT into the real characters table, read back.
    step = 4;
    watchdog.arm( 4, 60 );
    std::string written = t0;
    if( sabotage == "truncate" ) {
        written = t0.substr( 0, t0.size() / 2 );
        sp_line( "INFO SABOTAJE truncate: se escribe la primera mitad del JSON (" + std::to_string(
                     written.size() ) + " bytes)" );
    } else if( sabotage == "drop-skills" ) {
        written.clear();
        emit( written, without_key( tree_t0, "skills" ) );
        sp_line( "INFO SABOTAJE drop-skills: se escribe el JSON sin la clave \"skills\" (" +
                 std::to_string( written.size() ) + " bytes)" );
    }
    const tripoint_abs_ms pos = b->pos_abs();
    std::string char_id;
    int version = -1;
    std::string p_text;
    {
        const double t_ins0 = sp_now_us();
        const db_result r = db->query( insert_sql, { account_id, world_id, b->name, std::string( "alive" ),
                                       std::to_string( pos.x() ), std::to_string( pos.y() ), std::to_string( pos.z() ), written } );
        const double t_ins = ( sp_now_us() - t_ins0 ) / 1000.0;
        if( !r.ok || r.rows.size() != 1 ) {
            return sp_fail( 4, "INSERT en characters: " + describe( r ) );
        }
        char_id = r.value( 0, 0 );
        version = std::atoi( r.value( 0, 1 ).c_str() );
        const db_result rd = db->query( read_sql, { char_id } );
        if( !rd.ok || rd.rows.size() != 1 ) {
            return sp_fail( 4, "SELECT de la fila: " + describe( rd ) );
        }
        p_text = rd.value( 0, 0 );
        const std::string col_pos = rd.value( 0, 2 ) + "," + rd.value( 0, 3 ) + "," + rd.value( 0, 4 );
        if( rd.value( 0, 1 ) != b->name || col_pos != tri( pos ) || version != 0 ) {
            return sp_fail( 4, "columnas releídas distintas: name='" + rd.value( 0, 1 ) + "' pos=" + col_pos +
                            " version=" + std::to_string( version ) );
        }
        char buf[64];
        std::snprintf( buf, sizeof( buf ), "%.3f", t_ins );
        sp_ok( 4, "INSERT (rol cdda_engine, tabla real characters, data $8::jsonb) en " + std::string(
                   buf ) + " ms; releído: name y pos_x/y/z = " + tri( pos ) + " coinciden; data::text = " +
               std::to_string( p_text.size() ) + " bytes (octet_length " + rd.value( 0, 6 ) + "), "
               "escrito " + std::to_string( written.size() ) + " bytes" );
    }

    // 5. Load into fresh avatars: from the text read back and from the
    // original text (to separate jsonb effects from the engine's own).
    step = 5;
    watchdog.arm( 5, 120 );
    avatar from_pg;
    avatar from_t0;
    {
        size_t log_off = debug_log_text().size();
        if( !load_avatar( from_pg, p_text, err ) ) {
            return sp_fail( 5, "avatar::deserialize del texto de PostgreSQL: " + err );
        }
        const std::vector<std::string> log_pg = debug_log_new_lines( log_off );
        log_off = debug_log_text().size();
        if( !load_avatar( from_t0, t0, err ) ) {
            return sp_fail( 5, "avatar::deserialize del texto original: " + err );
        }
        const std::vector<std::string> log_t0 = debug_log_new_lines( log_off );
        sp_ok( 5, "cargado en dos avatares nuevos (sin registrar en el juego): desde PostgreSQL (" +
               describe_log( log_pg ) + ") y desde el texto original (" + describe_log( log_t0 ) + ")" );
    }

    // 6. Field by field.
    step = 6;
    watchdog.arm( 6, 60 );
    const std::vector<std::pair<std::string, std::string>> f_pg = facts( from_pg );
    const std::vector<std::pair<std::string, std::string>> f_t0 = facts( from_t0 );
    {
        const std::vector<std::string> d = fact_diff( f_orig, f_pg );
        const std::vector<std::string> d0 = fact_diff( f_orig, f_t0 );
        if( !d.empty() ) {
            std::string all;
            for( const std::string &s : d ) {
                all += "\n    " + s;
            }
            return sp_fail( 6, "campo a campo, original vs cargado desde PostgreSQL: " + std::to_string(
                                d.size() ) + " diferencias:" + all );
        }
        if( !d0.empty() ) {
            return sp_fail( 6, "campo a campo, original vs cargado del texto original: " + d0.front() );
        }
        sp_ok( 6, std::to_string( f_orig.size() ) + " campos iguales (original = cargado desde PG = "
               "cargado del texto original): nombre, id, posición, PV de las " + std::to_string(
                   b->get_all_body_parts().size() ) + " partes, " + fact( f_orig, "items.count" ) +
               " objetos (tipo y cargas), contenido de la mochila, arma, habilidad (nivel, ejercicio, "
               "conocimiento), efectos (intensidad, duración), mutaciones, estadísticas, necesidades, moral" );
    }

    // 7. Structural JSON diffs.
    step = 7;
    watchdog.arm( 7, 60 );
    const std::string a_text = store_text( from_t0 );
    const std::string b_text = store_text( from_pg );
    {
        jnode tree_p;
        jnode tree_a;
        jnode tree_b;
        int dups_p = 0;
        if( !parse_tree( p_text, tree_p, err, &dups_p ) ) {
            return sp_fail( 7, "el texto releído de PostgreSQL no es JSON estricto: " + err );
        }
        if( !parse_tree( a_text, tree_a, err ) || !parse_tree( b_text, tree_b, err ) ) {
            return sp_fail( 7, "store() de un avatar cargado no es JSON estricto: " + err );
        }
        const size_t cap = 40;
        norm_stats st1;
        std::vector<std::string> d1;
        int n1 = 0;
        jdiff( tree_t0, tree_p, "$", d1, n1, cap, st1 );
        norm_stats st2;
        std::vector<std::string> d2;
        int n2 = 0;
        jdiff( tree_a, tree_b, "$", d2, n2, cap, st2 );
        norm_stats st3;
        std::vector<std::string> d3;
        int n3 = 0;
        jdiff( tree_t0, tree_b, "$", d3, n3, cap, st3 );

        sp_line( "INFO diff semántico (a) store(original) vs texto releído de jsonb: " +
                 std::to_string( n1 ) + " rutas distintas" );
        for( const std::string &s : d1 ) {
            sp_line( "    " + s );
        }
        sp_line( "INFO diff semántico (b) store(cargado del texto original) vs store(cargado desde "
                 "PG): " + std::to_string( n2 ) + " rutas distintas" );
        for( const std::string &s : d2 ) {
            sp_line( "    " + s );
        }
        sp_line( "INFO diff semántico (c) store(original) vs store(cargado desde PG) [ciclo completo "
                 "del motor]: " + std::to_string( n3 ) + " rutas distintas" );
        for( const std::string &s : d3 ) {
            sp_line( "    " + s );
        }
        // Normalisation (textual) between what the engine wrote and what
        // jsonb returns.
        sp_line( "INFO normalización jsonb: texto idéntico=" + std::string( t0 == p_text ? "sí" : "no" ) +
                 "; bytes " + std::to_string( t0.size() ) + " -> " + std::to_string( p_text.size() ) +
                 "; objetos con otro orden de claves=" + std::to_string( st1.key_order ) +
                 "; números con otro formato y mismo valor=" + std::to_string( st1.number_format ) +
                 "; cadenas con otro escape y mismo texto=" + std::to_string( st1.string_escape ) +
                 "; claves duplicadas escritas=" + std::to_string( dups_t0 ) + ", releídas=" +
                 std::to_string( dups_p ) );
        for( const std::string &s : st1.number_examples ) {
            sp_line( "    número: " + s );
        }
        for( const std::string &s : st1.escape_examples ) {
            sp_line( "    escape: " + s );
        }
        {
            std::string first_keys_t0;
            std::string first_keys_p;
            for( size_t i = 0; i < 6 && i < tree_t0.members.size(); ++i ) {
                first_keys_t0 += " " + tree_t0.members[i].first;
            }
            for( size_t i = 0; i < 6 && i < tree_p.members.size(); ++i ) {
                first_keys_p += " " + tree_p.members[i].first;
            }
            sp_line( "    primeras claves escritas:" + first_keys_t0 + " | releídas:" + first_keys_p );
            sp_line( "    primeros 120 bytes releídos: " + short_text( p_text, 120 ) );
        }
        const size_t bad_p = first_invalid_utf8( p_text );
        if( n1 != 0 ) {
            return sp_fail( 7, "jsonb cambió el contenido semántico del JSON (" + std::to_string( n1 ) +
                            " rutas; ver arriba)" );
        }
        if( bad_p != std::string::npos ) {
            return sp_fail( 7, "el texto releído tiene UTF-8 inválido en el byte " + std::to_string( bad_p ) );
        }
        // (b) and (c) again after removing ONLY the two differences the
        // engine itself introduces on every load (with or without jsonb;
        // (b) compares two loads of semantically identical JSON): the uid of
        // items nested in a container (item_uid's copy constructor draws a
        // new uid when item_contents copies the loaded items) and the order
        // of "traits" (an std::unordered_set). Anything else must match.
        const jnode na = engine_normalised( tree_a );
        const jnode nb = engine_normalised( tree_b );
        const jnode nt0 = engine_normalised( tree_t0 );
        norm_stats st2n;
        std::vector<std::string> d2n;
        int n2n = 0;
        jdiff( na, nb, "$", d2n, n2n, cap, st2n );
        norm_stats st3n;
        std::vector<std::string> d3n;
        int n3n = 0;
        jdiff( nt0, nb, "$", d3n, n3n, cap, st3n );
        for( const std::string &s : d2n ) {
            sp_line( "    (b) sin uid anidados ni orden de traits: " + s );
        }
        for( const std::string &s : d3n ) {
            sp_line( "    (c) sin uid anidados ni orden de traits: " + s );
        }
        if( n2n != 0 ) {
            return sp_fail( 7, "cargar desde PG no da lo mismo que cargar el texto original (" +
                            std::to_string( n2n ) + " rutas además de uid anidados / orden de traits)" );
        }
        if( n3n != 0 ) {
            return sp_fail( 7, "el ciclo store -> jsonb -> load -> store pierde o cambia " +
                            std::to_string( n3n ) + " rutas además de uid anidados / orden de traits" );
        }
        sp_ok( 7, "jsonb conserva el JSON semánticamente ((a) = 0 rutas); (b) = " + std::to_string( n2 ) +
               " y (c) = " + std::to_string( n3 ) + " rutas, TODAS uid de objetos anidados en un "
               "contenedor (el motor los renueva al cargar, también desde archivo) u orden del "
               "unordered_set \"traits\"; sin ellas (b) = 0 y (c) = 0" );
    }

    // 8. Timings: 50 x (store, versioned UPDATE, read) and 50 x load.
    step = 8;
    watchdog.arm( 8, 300 );
    {
        std::vector<double> t_store;
        std::vector<double> t_update;
        std::vector<double> t_read;
        std::vector<double> t_store_update;
        std::vector<double> t_load;
        size_t min_size = std::string::npos;
        size_t max_size = 0;
        for( int i = 0; i < 50; ++i ) {
            const double s0 = sp_now_us();
            const std::string text = store_text( *b );
            const double s1 = sp_now_us();
            const db_result u = db->query( update_sql, { text, char_id, std::to_string( version ) } );
            const double s2 = sp_now_us();
            if( !u.ok || u.affected != 1 ) {
                return sp_fail( 8, "UPDATE versionado (iteración " + std::to_string( i ) + ", version " +
                                std::to_string( version ) + "): " + describe( u ) );
            }
            ++version;
            const db_result rd = db->query( "select data::text from characters where id = $1::uuid",
            { char_id } );
            const double s3 = sp_now_us();
            if( !rd.ok || rd.rows.size() != 1 ) {
                return sp_fail( 8, "lectura (iteración " + std::to_string( i ) + "): " + describe( rd ) );
            }
            t_store.push_back( s1 - s0 );
            t_update.push_back( s2 - s1 );
            t_read.push_back( s3 - s2 );
            t_store_update.push_back( s2 - s0 );
            min_size = std::min( min_size, text.size() );
            max_size = std::max( max_size, text.size() );
        }
        for( int i = 0; i < 50; ++i ) {
            avatar tmp;
            const double l0 = sp_now_us();
            if( !load_avatar( tmp, p_text, err ) ) {
                return sp_fail( 8, "carga (iteración " + std::to_string( i ) + "): " + err );
            }
            t_load.push_back( sp_now_us() - l0 );
        }
        const db_result rv = db->query( "select version from characters where id = $1::uuid", { char_id } );
        if( !rv.ok || rv.value( 0, 0 ) != std::to_string( version ) || version != 50 ) {
            return sp_fail( 8, "version tras 50 UPDATE = " + rv.value( 0, 0 ) + " (se esperaba 50)" );
        }
        // A stale version must update nothing (optimistic concurrency).
        const db_result stale = db->query( update_sql, { t0, char_id, std::to_string( version - 1 ) } );
        if( !stale.ok || stale.affected != 0 ) {
            return sp_fail( 8, "UPDATE con version obsoleta: " + describe( stale ) + " (se esperaban 0 filas)" );
        }
        double su_med = 0;
        double su_p99 = 0;
        sp_line( "INFO tamaño del JSON en las 50 escrituras: " + std::to_string( min_size ) + "-" +
                 std::to_string( max_size ) + " bytes" );
        sp_line( "INFO tiempo store (avatar::serialize a texto): " + stats_ms( t_store ) );
        sp_line( "INFO tiempo UPDATE versionado (bloqueante, ida y vuelta a PG): " + stats_ms( t_update ) );
        sp_line( "INFO tiempo lectura data::text: " + stats_ms( t_read ) );
        sp_line( "INFO tiempo store + UPDATE: " + stats_ms( t_store_update, &su_med, &su_p99 ) );
        sp_line( "INFO tiempo carga (json_loader + avatar::deserialize): " + stats_ms( t_load ) );
        char buf[200];
        std::snprintf( buf, sizeof( buf ), "store+UPDATE mediana %.3f ms, p99 %.3f ms: %s del objetivo "
                       "< 50 ms y del tick de 1000 ms", su_med, su_p99, su_p99 < 50.0 ? "dentro" : "FUERA" );
        sp_ok( 8, std::string( buf ) + "; version 0 -> 50; UPDATE con version obsoleta = 0 filas" );
    }

    // 9. Negative and robustness checks.
    step = 9;
    watchdog.arm( 9, 120 );
    {
        // 9a. Truncated JSON: PostgreSQL rejects it and the row is unchanged.
        const std::string truncated = t0.substr( 0, t0.size() / 2 );
        const db_result r = db->query( update_sql, { truncated, char_id, std::to_string( version ) } );
        const db_result rv = db->query( "select version from characters where id = $1::uuid",
        { char_id } );
        if( r.ok || r.sqlstate != "22P02" ) {
            return sp_fail( 9, "JSON truncado: se esperaba SQLSTATE 22P02, se obtuvo " + describe( r ) );
        }
        if( !rv.ok || rv.value( 0, 0 ) != std::to_string( version ) ) {
            return sp_fail( 9, "JSON truncado: la fila cambió (version " + rv.value( 0, 0 ) + ")" );
        }
        sp_ok( 9, "(a) JSON truncado a " + std::to_string( truncated.size() ) + " bytes: UPDATE "
               "rechazado con SQLSTATE 22P02 (" + short_text( r.error, 80 ) + "), fila intacta (version " +
               rv.value( 0, 0 ) + ")" );
    }
    {
        // 9b. Semantic sabotage (valid JSON without "skills"): the
        // comparison must catch it.
        std::string sabotaged;
        emit( sabotaged, without_key( tree_t0, "skills" ) );
        const db_result r = db->query( insert_sql, { account_id, world_id, std::string( "spike-sabotage" ),
                                       std::string( "dead" ), std::to_string( pos.x() ), std::to_string( pos.y() ),
                                       std::to_string( pos.z() ), sabotaged } );
        if( !r.ok || r.rows.size() != 1 ) {
            return sp_fail( 9, "INSERT del sabotaje: " + describe( r ) );
        }
        const db_result rd = db->query( read_sql, { r.value( 0, 0 ) } );
        avatar sab;
        if( !rd.ok || !load_avatar( sab, rd.value( 0, 0 ), err ) ) {
            return sp_fail( 9, "carga del sabotaje: " + ( rd.ok ? err : describe( rd ) ) );
        }
        const std::vector<std::string> d = fact_diff( f_orig, facts( sab ) );
        jnode tree_s;
        norm_stats st;
        std::vector<std::string> ds;
        int ns = 0;
        if( !parse_tree( rd.value( 0, 0 ), tree_s, err ) ) {
            return sp_fail( 9, "sabotaje releído no es JSON: " + err );
        }
        jdiff( tree_t0, tree_s, "$", ds, ns, 5, st );
        if( d.empty() || ns == 0 ) {
            return sp_fail( 9, "el sabotaje sin \"skills\" NO se detectó (campo a campo " +
                            std::to_string( d.size() ) + ", diff " + std::to_string( ns ) + ")" );
        }
        sp_ok( 9, "(b) sabotaje sin \"skills\": la comparación FALLA como debe (campo a campo: " +
               d.front() + "; diff: " + ( ds.empty() ? std::string() : ds.front() ) + ")" );
    }
    {
        // 9c. A row written with the column default data = '{}'.
        const db_result r = db->query( "insert into characters (account_id, world_id, name, status) "
                                       "values ($1::uuid, $2::uuid, 'spike-empty', 'dead') returning id::text, data::text",
        { account_id, world_id } );
        if( !r.ok || r.rows.size() != 1 || r.value( 0, 1 ) != "{}" ) {
            return sp_fail( 9, "INSERT con data por defecto: " + describe( r ) + " data=" + r.value( 0, 1 ) );
        }
        const size_t off = debug_log_text().size();
        avatar empty;
        const long long l0 = sp_now_ms();
        const bool ok = load_avatar( empty, r.value( 0, 1 ), err );
        const long long ms = sp_now_ms() - l0;
        const std::vector<std::string> lg = debug_log_new_lines( off );
        sp_ok( 9, "(c) data = '{}' (valor por defecto de la columna): carga " + std::string(
                   ok ? "SIN excepción" : "con excepción: " + short_text( err, 160 ) ) + " en " +
               std::to_string( ms ) + " ms, sin colgarse; " + describe_log( lg ) + "; resultado: name='" +
               empty.name + "' id=" + std::to_string( empty.getID().get_value() ) + " pos=" + tri(
                   empty.pos_abs() ) + " objetos=" + fact( facts( empty ), "items.count" ) + " hp.torso=" +
               fact( facts( empty ), "hp.torso" ) );
    }
    {
        // 9d. Malformed: invalid JSON (never reaches a jsonb column) and
        // valid JSON with wrong types (does reach it).
        const std::vector<std::pair<std::string, std::string>> cases = {
            { "no-JSON", "{\"name\": \"x\", " },
            { "tipos erróneos", "{\"name\": 5, \"skills\": 7, \"location\": \"aqui\", \"body\": []}" },
            { "array", "[1, 2, 3]" },
        };
        for( const auto &c : cases ) {
            const db_result pg = db->query( "select $1::jsonb::text", { c.second } );
            const size_t off = debug_log_text().size();
            avatar bad;
            const long long l0 = sp_now_ms();
            const bool ok = load_avatar( bad, c.second, err );
            const long long ms = sp_now_ms() - l0;
            const std::vector<std::string> lg = debug_log_new_lines( off );
            sp_ok( 9, "(d) malformado '" + c.first + "': PostgreSQL jsonb " + ( pg.ok ? std::string(
                        "lo acepta" ) : "lo rechaza (" + pg.sqlstate + ")" ) + "; carga " + ( ok ?
                                std::string( "SIN excepción" ) : "con excepción: " + short_text( err, 160 ) ) + " en " +
                   std::to_string( ms ) + " ms; " + describe_log( lg ) );
        }
    }
    {
        // 9e. Unknown extra key; 9f. missing keys ("location", "skills").
        jnode extra = tree_t0;
        jnode payload;
        payload.k = jnode::kind::object;
        jnode one;
        one.k = jnode::kind::number;
        one.text = "1";
        payload.members.emplace_back( "a", one );
        extra.members.emplace_back( "spike_unknown_key", payload );
        std::string extra_text;
        emit( extra_text, extra );
        const std::vector<std::pair<std::string, std::string>> cases = {
            { "clave extra desconocida", extra_text },
            { "sin \"location\"", std::string() },
            { "sin \"skills\"", std::string() },
            { "sin \"body\"", std::string() },
        };
        for( const auto &c0 : cases ) {
            std::string text = c0.second;
            if( c0.first == "sin \"location\"" ) {
                emit( text, without_key( tree_t0, "location" ) );
            } else if( c0.first == "sin \"skills\"" ) {
                emit( text, without_key( tree_t0, "skills" ) );
            } else if( c0.first == "sin \"body\"" ) {
                emit( text, without_key( tree_t0, "body" ) );
            }
            const size_t off = debug_log_text().size();
            avatar t;
            const bool ok = load_avatar( t, text, err );
            const std::vector<std::string> lg = debug_log_new_lines( off );
            std::string summary;
            if( ok ) {
                const std::vector<std::string> d = fact_diff( f_orig, facts( t ) );
                summary = std::to_string( d.size() ) + " campos distintos del original";
                for( size_t i = 0; i < d.size() && i < 3; ++i ) {
                    summary += " | " + d[i];
                }
            }
            sp_ok( 9, "(e/f) " + c0.first + ": carga " + ( ok ? std::string( "SIN excepción" ) :
                    "con excepción: " + short_text( err, 160 ) ) + "; " + summary + "; " + describe_log( lg ) );
        }
    }
    {
        // 9g. Character id: what loading does with the stored id.
        const server_zone::id_counters before = server_zone::peek_ids();
        const int b_id = b->getID().get_value();
        const int pg_id = from_pg.getID().get_value();
        jnode high = without_key( tree_t0, "id" );
        jnode idn;
        idn.k = jnode::kind::number;
        idn.text = "900000";
        high.members.emplace_back( "id", idn );
        std::string high_text;
        emit( high_text, high );
        avatar h;
        if( !load_avatar( h, high_text, err ) ) {
            return sp_fail( 9, "carga con id 900000: " + err );
        }
        const server_zone::id_counters after = server_zone::peek_ids();
        // Loading into an avatar that already has an id.
        avatar with_id;
        with_id.setID( character_id( 4242 ), false );
        const size_t off = debug_log_text().size();
        if( !load_avatar( with_id, t0, err ) ) {
            return sp_fail( 9, "carga sobre un avatar con id: " + err );
        }
        const std::vector<std::string> lg = debug_log_new_lines( off );
        sp_ok( 9, "(g) id: el avatar vivo B tiene id " + std::to_string( b_id ) + "; el cargado desde PG "
               "recibe el id GUARDADO " + std::to_string( pg_id ) + ( pg_id == b_id ?
                       " (= el del vivo: dos avatares con el mismo id, el motor NO lo detecta)" : "" ) +
               "; con \"id\": 900000 el cargado tiene id " + std::to_string( h.getID().get_value() ) +
               " y el contador next_npc_id sigue en " + std::to_string( before.next_npc_id ) + " -> " +
               std::to_string( after.next_npc_id ) + " (la carga NO sube el contador: los ids nuevos "
               "colisionarán; Task 10 debe llamar a raise_ids/take_ids); cargar sobre un avatar que ya "
               "tiene id 4242 deja id " + std::to_string( with_id.getID().get_value() ) + " (" +
               describe_log( lg ) + ")" );
    }

    watchdog.arm( 9, 120 );
    server_headless::shutdown();
    watchdog.disarm();
    if( !sabotage.empty() ) {
        // A sabotaged run that reaches the end did not catch the sabotage.
        std::printf( "%s FAIL: el sabotaje '%s' no hizo fallar la comparación\nRESULT: FAIL\n", sp_tag,
                     sabotage.c_str() );
        std::fflush( stdout );
        return 1;
    }
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace

namespace server_headless
{

int run_character_jsonb_spike( const std::string &user_dir, const std::string &sabotage )
{
    int step = 0;
    try {
        return run_spike_impl( user_dir, sabotage, step );
    } catch( const std::exception &e ) {
        return sp_fail( step, std::string( "excepción: " ) + e.what() );
    } catch( ... ) {
        return sp_fail( step, "excepción desconocida" );
    }
}

} // namespace server_headless
