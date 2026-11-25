// cataclysm-probe: headless test client of the ticket handshake (I3, Task 11).
//
//   cataclysm-probe --host H --port P [--timeout-ms N] [--settle-ms N]
//                   [--hold-sec N [--until-eof]]
//
// Reads the join ticket from STANDARD INPUT (first line; never from argv or the
// environment), connects to the dedicated server with NetTicketClient and
// prints ONE result line:
//   ADMITTED player_id=<n>      exit 0
//   REJECTED <reason>           exit 1   (<reason> = net_reject_name(), e.g.
//                                         ticket_signature, banned, unavailable;
//                                         "disconnected" if the server closed
//                                         the connection right after accepting)
//   ERROR <text>                exit 3   (no connection / no answer in time)
// Usage errors exit 2. An accepted ack followed within --settle-ms (default
// 1500) by a rejection ack (the server denies a character after admitting the
// ticket) is reported as REJECTED.
//
// With --hold-sec N the probe stays connected after ADMITTED for up to N
// seconds (or, with --until-eof, until its standard input reaches end of file
// or a line "quit") and prints what the server sends, one line each:
//   EVENT replaced                       a newer connection of this account won
//   EVENT denied <reason>                a rejection ack after the admission
//   EVENT character_died <uuid>          NET_MSG_CHARACTER_DIED (20)
//   EVENT disconnected data=<n> (<reason>)  the server closed the connection
// then "HOLD_END connected|disconnected" and a graceful disconnection.
//
// It never prints the ticket. No engine code, no SDL: only ENet, the ticket
// client and the wire headers (net_protocol*.h).

#include "net_protocol.h"
#include "net_protocol_ticket.h"
#include "net_ticket_client.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{

// Server -> client notice of a character death (src/server_persistence.h:
// NET_MSG_CHARACTER_DIED = 20, NetCharacterDied = header + char[40]). Kept as
// constants here so the probe does not include the engine-side header.
constexpr uint8_t probe_msg_character_died = 20;
constexpr size_t probe_character_died_size = 5 + 40;

std::atomic<bool> g_stdin_done{ false };

long long steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

void out_line( const std::string &s )
{
    std::fputs( s.c_str(), stdout );
    std::fputc( '\n', stdout );
    std::fflush( stdout );
}

[[noreturn]] void finish( int rc )
{
    std::fflush( stdout );
    std::fflush( stderr );
    // _Exit: a --until-eof watcher thread may still be blocked reading stdin.
    std::_Exit( rc );
}

[[noreturn]] void usage( const char *msg )
{
    std::fprintf( stderr, "cataclysm-probe: %s\n"
                  "usage: cataclysm-probe --host H --port P [--timeout-ms N] [--settle-ms N]"
                  " [--hold-sec N [--until-eof]]  (ticket on standard input)\n", msg );
    finish( 2 );
}

bool parse_uint( const char *s, unsigned long long max, unsigned long long &out )
{
    if( s == nullptr || *s == '\0' || std::strlen( s ) > 12 ) {
        return false;
    }
    unsigned long long v = 0;
    for( const char *p = s; *p != '\0'; ++p ) {
        if( *p < '0' || *p > '9' ) {
            return false;
        }
        v = v * 10 + static_cast<unsigned long long>( *p - '0' );
    }
    if( v > max ) {
        return false;
    }
    out = v;
    return true;
}

// First line of stdin, at most 1024 bytes (+ CR/LF). False if empty, too long
// or containing a NUL. The ticket is never echoed.
bool read_ticket( std::string &ticket )
{
    ticket.clear();
    int c;
    while( ( c = std::getchar() ) != EOF && c != '\n' ) {
        if( c == '\0' ) {
            return false;
        }
        if( ticket.size() > 1025 ) {
            return false;
        }
        ticket.push_back( static_cast<char>( c ) );
    }
    if( !ticket.empty() && ticket.back() == '\r' ) {
        ticket.pop_back();
    }
    return !ticket.empty() && ticket.size() <= 1024;
}

void wipe( std::string &s )
{
    if( !s.empty() ) {
        volatile char *p = &s[0];
        for( size_t i = 0; i < s.size(); ++i ) {
            p[i] = '\0';
        }
    }
    s.clear();
}

std::string reject_name_of_data( uint32_t data )
{
    if( data <= static_cast<uint32_t>( NetReject::replaced ) ) {
        return net_reject_name( static_cast<NetReject>( data ) );
    }
    return "unknown";
}

// Drains the acks and the other received packets: prints the events, returns
// false once the server has disconnected.
bool report_events( NetTicketClient &cl )
{
    NetHandshakeTicketAck ack;
    NetHandshakeAck legacy;
    for( ;; ) {
        const NetTicketClient::ack_kind k = cl.wait_ack( 0, ack, legacy );
        if( k == NetTicketClient::ack_kind::none ) {
            break;
        }
        if( k == NetTicketClient::ack_kind::ticket && ack.accepted == 0 ) {
            if( ack.reject_code == NetReject::replaced ) {
                out_line( "EVENT replaced" );
            } else {
                out_line( std::string( "EVENT denied " ) + net_reject_name( ack.reject_code ) );
            }
        } else if( k == NetTicketClient::ack_kind::legacy && legacy.accepted == 0 ) {
            out_line( "EVENT denied version" );
        }
    }
    for( const std::vector<uint8_t> &pkt : cl.received() ) {
        if( pkt.size() == probe_character_died_size && pkt[0] == probe_msg_character_died ) {
            char id[41];
            std::memcpy( id, pkt.data() + 5, 40 );
            id[40] = '\0';
            std::string uuid;
            for( const char *p = id; *p != '\0'; ++p ) {
                const char ch = *p;
                const bool okc = ( ch >= '0' && ch <= '9' ) || ( ch >= 'a' && ch <= 'f' ) || ch == '-';
                uuid.push_back( okc ? ch : '?' );
            }
            out_line( "EVENT character_died " + uuid );
        }
    }
    cl.clear_received();
    if( cl.disconnected_by_server() ) {
        const uint32_t d = cl.disconnect_data();
        out_line( "EVENT disconnected data=" + std::to_string( d ) + " (" + reject_name_of_data( d ) + ")" );
        return false;
    }
    return true;
}

} // namespace

int main( int argc, char *argv[] )
{
    std::string host;
    unsigned long long port = 0;
    unsigned long long timeout_ms = 20000;
    unsigned long long settle_ms = 1500;
    unsigned long long hold_sec = 0;
    bool until_eof = false;
    bool have_port = false;
    for( int i = 1; i < argc; ++i ) {
        const char *a = argv[i];
        const bool has_val = i + 1 < argc;
        if( std::strcmp( a, "--host" ) == 0 && has_val ) {
            host = argv[++i];
        } else if( std::strcmp( a, "--port" ) == 0 && has_val ) {
            if( !parse_uint( argv[++i], 65535, port ) || port == 0 ) {
                usage( "--port must be 1-65535" );
            }
            have_port = true;
        } else if( std::strcmp( a, "--timeout-ms" ) == 0 && has_val ) {
            if( !parse_uint( argv[++i], 120000, timeout_ms ) || timeout_ms < 100 ) {
                usage( "--timeout-ms must be 100-120000" );
            }
        } else if( std::strcmp( a, "--settle-ms" ) == 0 && has_val ) {
            if( !parse_uint( argv[++i], 10000, settle_ms ) ) {
                usage( "--settle-ms must be 0-10000" );
            }
        } else if( std::strcmp( a, "--hold-sec" ) == 0 && has_val ) {
            if( !parse_uint( argv[++i], 86400, hold_sec ) ) {
                usage( "--hold-sec must be 0-86400" );
            }
        } else if( std::strcmp( a, "--until-eof" ) == 0 ) {
            until_eof = true;
        } else if( std::strcmp( a, "--help" ) == 0 ) {
            usage( "test client of the ticket handshake" );
        } else {
            usage( "unknown or incomplete argument" );
        }
    }
    if( host.empty() || !have_port ) {
        usage( "--host and --port are required" );
    }
    if( until_eof && hold_sec == 0 ) {
        usage( "--until-eof needs --hold-sec N (the upper bound)" );
    }

    std::string ticket;
    if( !read_ticket( ticket ) ) {
        wipe( ticket );
        usage( "no valid ticket on standard input (one line, 1-1024 bytes)" );
    }
    if( until_eof ) {
        // Watches the rest of stdin: end of file (the writer closed the pipe)
        // or a line "quit" ends the hold. Blocking read: never joined (_Exit).
        std::thread( [] {
            std::string line;
            while( std::getline( std::cin, line ) ) {
                if( line == "quit" || line == "quit\r" ) {
                    break;
                }
            }
            g_stdin_done.store( true );
        } ).detach();
    }

    NetTicketClient cl;
    NetHandshakeTicketAck ack;
    std::string err;
    const bool answered = cl.connect( host, static_cast<uint16_t>( port ), ticket,
                                      static_cast<uint32_t>( timeout_ms ), ack, err );
    wipe( ticket );
    if( !answered ) {
        out_line( "ERROR " + err );
        finish( 3 );
    }
    if( ack.accepted == 0 ) {
        out_line( std::string( "REJECTED " ) + net_reject_name( ack.reject_code ) );
        cl.disconnect( 300 );
        finish( 1 );
    }
    const uint32_t player_id = ack.player_id;
    // Settle: the server may deny the character right after the accepted ack
    // (a second ack accepted=0 followed by the disconnection).
    if( settle_ms > 0 ) {
        NetHandshakeTicketAck later;
        NetHandshakeAck legacy;
        const NetTicketClient::ack_kind k = cl.wait_ack( static_cast<uint32_t>( settle_ms ), later, legacy );
        if( k == NetTicketClient::ack_kind::ticket && later.accepted == 0 ) {
            out_line( std::string( "REJECTED " ) + net_reject_name( later.reject_code ) );
            cl.disconnect( 300 );
            finish( 1 );
        }
        if( k == NetTicketClient::ack_kind::legacy && legacy.accepted == 0 ) {
            out_line( "REJECTED version" );
            cl.disconnect( 300 );
            finish( 1 );
        }
        if( cl.disconnected_by_server() ) {
            out_line( "REJECTED disconnected" );
            finish( 1 );
        }
    }
    out_line( "ADMITTED player_id=" + std::to_string( player_id ) );
    if( hold_sec == 0 ) {
        cl.disconnect( 1000 );
        finish( 0 );
    }

    const long long deadline = steady_ms() + static_cast<long long>( hold_sec ) * 1000;
    bool connected = true;
    while( steady_ms() < deadline ) {
        if( until_eof && g_stdin_done.load() ) {
            break;
        }
        cl.pump( 50 );
        if( !report_events( cl ) ) {
            connected = false;
            break;
        }
    }
    out_line( std::string( "HOLD_END " ) + ( connected ? "connected" : "disconnected" ) );
    if( connected ) {
        cl.disconnect( 2000 );
    }
    finish( 0 );
}
