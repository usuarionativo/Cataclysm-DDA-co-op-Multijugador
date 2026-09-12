# Authoritative World Server (Subsystem 1) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make `cataclysm-server` own a single real `map`/`overmapbuffer`/`calendar` and a registry of authoritative per-client characters, so connected clients play inside one shared world instead of each simulating its own.

**Architecture:** The server links the full engine (`cataclysm-common`) and boots it headless by reusing the engine's existing `test_mode` no-window guard plus the bootstrap sequence already proven in `tests/test_main.cpp`. The `g->u` singleton is not removed; instead a `current_avatar`/`swap_avatar` indirection (an exact mirror of the existing `current_map`/`swap_map` pair) rebinds what `get_avatar()`/`get_player_character()`/`get_player_view()` return while the server processes one client's action. Four additive message types (`PLAYER_ACTION`, `MAP_DELTA`, `ENTITY_UPDATE`, `WORLD_SNAPSHOT`) extend `net_protocol.h`; clients in `--connect` mode build no world of their own and use their local `map` purely as a render cache fed by server deltas.

**Tech Stack:** C++17, CMake + Ninja (MSYS2 UCRT64), ENet/UDP, Catch2 (`tests/`), ncurses (PDCurses on Windows) / SDL2 for the client targets.

**Spec:** docs/superpowers/specs/2026-09-12-authoritative-world-server-design.md

## Global Constraints

- Todo cambio debe compilar sin errores ni warnings nuevos (regla de `CLAUDE.md`, línea 521), en los 3 targets: `cataclysm`, `cataclysm-tiles`, `cataclysm-server`.
- Modo single-player: jugar sin `--connect` (sin servidor) debe seguir funcionando exactamente igual que hoy, sin ningún cambio de comportamiento ni de código en ese camino.
- Los mensajes `HANDSHAKE`, `HANDSHAKE_ACK`, `PING`, `PONG`, `DISCONNECT` y `PLAYER_STATE` de `net_protocol.h` siguen vigentes: se extiende, no se reemplaza. Ningún struct existente cambia de layout ni ningún valor de enum existente cambia de número.
- El proceso servidor no abre ninguna ventana ncurses/SDL. Sigue siendo headless, como hoy.
- Los mensajes de posición/HP de alta frecuencia (`PLAYER_STATE`) se mantienen en el canal no confiable; `PLAYER_ACTION`, `MAP_DELTA` y `WORLD_SNAPSHOT` van por `NET_CHANNEL_RELIABLE`.
- El servidor es el único proceso que lee/escribe el save del mundo compartido.
- Fuera de alcance, no se implementa nada de: IA o movimiento autoritativo de NPCs, sincronización de items en el mapa, inventario autoritativo/persistente (subsistemas 2, 3 y 4).
- Task 1 es un gate bloqueante: si falla, no se ejecuta ninguna tarea posterior sin reconsiderar el enfoque con el usuario.

### Baseline facts verified in the current tree (do not re-derive)

| Hecho | Dónde se verificó |
|---|---|
| `cataclysm-server` **no** linkea `cataclysm-common` hoy; solo `enet` + `server_main.cpp` + `net_server.cpp` + `net_client.cpp` | `src/CMakeLists.txt:293-316` |
| `net_server.cpp`/`net_client.cpp` **ya están** dentro de `CATACLYSM_DDA_SOURCES` cuando `NET=ON` | `src/CMakeLists.txt:64-66` |
| `messages.cpp` está excluido de la librería común y se agrega por ejecutable | `src/CMakeLists.txt:47, 86, 113, 220, 231` |
| `add_definitions(-DNET_ENABLED)` es global cuando `NET=ON` (aplica a tests también) | `CMakeLists.txt:452-453` |
| `test_mode` (`extern bool test_mode;` en `src/cached_options.h:44`) desactiva curses/SDL/ImGui/popups/animaciones en todo el motor | `src/ui_manager.cpp:365,501`, `src/popup.cpp:288`, `src/ncurses_def.cpp:388,415`, `src/output.cpp:2937`, `src/sdltiles.cpp:535` |
| `tests/test_main.cpp:95-172` ya bootea `game` + `map` + `overmapbuffer` reales sin ventana | `tests/test_main.cpp` |
| Solo **3** usos reales de `g->u` en todo `src/`, y los 3 están dentro de `get_player_character()`, `get_player_view()` y `get_avatar()` | `src/game.cpp:11482-11496` (el resto de los matches de `g->u` son comentarios) |
| `get_avatar()`/`get_player_character()`/`get_player_view()` ya son `friend` de `game` | `src/game.h:184-186` |
| `current_map`/`swap_map` es el patrón RAII de indirección ya existente en el motor | `src/current_map.h`, `src/current_map.cpp` |

---

### Task 1: Headless engine spike (BLOCKING GATE — Riesgo 1)

**Files:**
- Create: `src/server_headless.h`
- Create: `src/server_headless.cpp`
- Modify: `src/CMakeLists.txt:293-316` (bloque `if (NET) add_executable(cataclysm-server ...)`)
- Modify: `src/server_main.cpp:16-40` (usage + parseo de argumentos) y `src/server_main.cpp:42-44`
- Test: verificación manual ejecutando `build-coop/src/cataclysm-server.exe --headless-selftest`

**Interfaces:**
- Consumes: nada (primera tarea).
- Produces:
  - `bool server_headless::boot( const std::string &world_name, const std::string &user_dir, std::string &err )`
  - `void server_headless::shutdown()`
  - `int server_headless::run_selftest( const std::string &user_dir )`
  - Target CMake `cataclysm-server` linkeado contra el motor completo.

- [ ] **Step 1: Create `src/server_headless.h`** with exactly this content:
```cpp
#pragma once
#ifndef CATA_SRC_SERVER_HEADLESS_H
#define CATA_SRC_SERVER_HEADLESS_H

#include <string>

// Boots the full CDDA engine inside a process that never opens an ncurses or
// SDL window. Implemented by reusing the engine's existing `test_mode` guard
// (src/cached_options.h) plus the bootstrap order proven in tests/test_main.cpp.
namespace server_headless
{

// Brings up options, static data, the world and the mods, then installs an
// empty reality bubble. `world_name` is reused if it already exists on disk,
// otherwise it is created. `user_dir` must end with '/'.
// Returns false and fills `err` with a human readable reason on failure.
bool boot( const std::string &world_name, const std::string &user_dir, std::string &err );

// Releases the global `g`. Safe to call when boot() was never called.
void shutdown();

// Riesgo 1 gate. Boots the engine, generates and loads a submap grid, advances
// the calendar and writes the world to disk, printing a machine-checkable
// report on stdout. Returns 0 only if every step succeeded.
int run_selftest( const std::string &user_dir );

} // namespace server_headless

#endif // CATA_SRC_SERVER_HEADLESS_H
```

- [ ] **Step 2: Create `src/server_headless.cpp`** with exactly this content:
```cpp
#include "server_headless.h"

#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#include "avatar.h"
#include "cached_options.h"
#include "calendar.h"
#include "color.h"
#include "coordinates.h"
#include "filesystem.h"
#include "game.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "mod_manager.h"
#include "options.h"
#include "overmapbuffer.h"
#include "path_info.h"
#include "point.h"
#include "type_id.h"
#include "weather.h"
#include "worldfactory.h"

static const mod_id MOD_INFORMATION_dda( "dda" );

bool server_headless::boot( const std::string &world_name, const std::string &user_dir,
                            std::string &err )
{
    try {
        // The engine already guards every window/ImGui/popup entry point behind
        // this flag; the dedicated server is a second legitimate consumer of it.
        test_mode = true;

        if( !assure_dir_exist( user_dir ) ) {
            err = "cannot create user dir " + user_dir;
            return false;
        }
        PATH_INFO::init_base_path( "" );
        PATH_INFO::init_user_dir( user_dir );
        PATH_INFO::set_standard_filenames();
        if( !assure_dir_exist( PATH_INFO::config_dir() ) ) {
            err = "cannot create config dir under " + user_dir;
            return false;
        }
        if( !assure_dir_exist( PATH_INFO::savedir() ) ) {
            err = "cannot create save dir under " + user_dir;
            return false;
        }

        get_options().init();
        get_options().load();
        init_colors();

        g = std::make_unique<game>();
        g->new_game = true;
        g->load_static_data();

        world_generator->set_active_world( nullptr );
        world_generator->init();
        WORLD *world = nullptr;
        if( world_generator->has_world( world_name ) ) {
            world = world_generator->get_world( world_name );
        } else {
            const std::vector<mod_id> mods{ MOD_INFORMATION_dda };
            world = world_generator->make_new_world( world_name, mods );
        }
        if( world == nullptr ) {
            err = "could not create or open world '" + world_name + "'";
            return false;
        }
        world_generator->set_active_world( world );

        calendar::set_eternal_season( get_option<bool>( "ETERNAL_SEASON" ) );
        calendar::set_season_length( get_option<int>( "SEASON_LENGTH" ) );

        world_generator->get_mod_manager().check_mods_list( world );
        g->load_core_data();
        g->load_world_modfiles();

        g->start_calendar();
        get_map() = map();
        get_weather().update_weather();
        return true;
    } catch( const std::exception &e ) {
        err = e.what();
        return false;
    }
}

void server_headless::shutdown()
{
    g.reset();
}

int server_headless::run_selftest( const std::string &user_dir )
{
    printf( "[selftest] step 1/5 boot engine headless\n" );
    std::string err;
    if( !boot( "ServerSelfTest", user_dir, err ) ) {
        fprintf( stderr, "[selftest] FAIL step 1: %s\n", err.c_str() );
        return 1;
    }
    const size_t ter_types = ter_t::count();
    printf( "[selftest] step 1/5 OK terrain_types=%zu\n", ter_types );
    if( ter_types < 2 ) {
        fprintf( stderr, "[selftest] FAIL step 1: no terrain data loaded\n" );
        return 1;
    }

    printf( "[selftest] step 2/5 generate and load submaps\n" );
    // Centre of overmap (0,0): an overmap is 180x180 OMT, i.e. 360x360 submaps.
    const tripoint_abs_sm bubble_origin( 180, 180, 0 );
    try {
        map &here = get_map();
        here.load( bubble_origin, false );
    } catch( const std::exception &e ) {
        fprintf( stderr, "[selftest] FAIL step 2: %s\n", e.what() );
        return 1;
    }
    map &here = get_map();
    if( here.get_abs_sub() != bubble_origin ) {
        fprintf( stderr, "[selftest] FAIL step 2: reality bubble not at requested origin\n" );
        return 1;
    }
    int non_null = 0;
    for( int x = 0; x < MAPSIZE_X; x += 8 ) {
        for( int y = 0; y < MAPSIZE_Y; y += 8 ) {
            if( here.ter( tripoint_bub_ms( x, y, 0 ) ) != t_null ) {
                ++non_null;
            }
        }
    }
    printf( "[selftest] step 2/5 OK sampled_non_null_tiles=%d\n", non_null );
    if( non_null == 0 ) {
        fprintf( stderr, "[selftest] FAIL step 2: mapgen produced only null terrain\n" );
        return 1;
    }

    printf( "[selftest] step 3/5 submaps present in MAPBUFFER\n" );
    if( !MAPBUFFER.submap_exists( bubble_origin ) ) {
        fprintf( stderr, "[selftest] FAIL step 3: submap missing from MAPBUFFER\n" );
        return 1;
    }
    printf( "[selftest] step 3/5 OK\n" );

    printf( "[selftest] step 4/5 advance calendar\n" );
    const int before = to_turn<int>( calendar::turn );
    calendar::turn += 1_hours;
    const int after = to_turn<int>( calendar::turn );
    printf( "[selftest] step 4/5 OK turn_before=%d turn_after=%d\n", before, after );
    if( after - before != 3600 ) {
        fprintf( stderr, "[selftest] FAIL step 4: calendar did not advance by 3600 turns\n" );
        return 1;
    }

    printf( "[selftest] step 5/5 save shared world\n" );
    try {
        here.save();
        overmap_buffer.save();
        MAPBUFFER.save();
    } catch( const std::exception &e ) {
        fprintf( stderr, "[selftest] FAIL step 5: %s\n", e.what() );
        return 1;
    }
    printf( "[selftest] step 5/5 OK\n" );

    shutdown();
    printf( "[selftest] RESULT: PASS\n" );
    return 0;
}
```

- [ ] **Step 3: Replace `src/CMakeLists.txt:293-316`** (the whole `if (NET) ... endif ()` block that defines `cataclysm-server`) with:
```cmake
# Dedicated co-op server (requires -DNET=ON)
# The server links the full engine object library so it can own a real
# map/overmapbuffer/calendar. net_server.cpp and net_client.cpp are ALREADY
# part of CATACLYSM_DDA_SOURCES when NET=ON (see the list(APPEND ...) above),
# so they must NOT be listed here again or we get duplicate symbols.
# messages.cpp is excluded from the object library, so every executable that
# links it has to compile it itself - same as cataclysm and cataclysm-tiles.
if (NET)
    if (TARGET cataclysm-common)
        set(SERVER_ENGINE_LIB cataclysm-common)
    elseif (TARGET cataclysm-tiles-common)
        set(SERVER_ENGINE_LIB cataclysm-tiles-common)
    else ()
        message(FATAL_ERROR
            "NET=ON requires CURSES=ON or TILES=ON: cataclysm-server links the full engine")
    endif ()

    add_executable(cataclysm-server
        ${SERVER_MAIN_CPP}
        ${MESSAGES_CPP})

    target_include_directories(cataclysm-server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_features(cataclysm-server PRIVATE cxx_std_17)
    target_compile_definitions(cataclysm-server PRIVATE NET_ENABLED SDL_MAIN_HANDLED)
    add_dependencies(cataclysm-server get_version)
    target_link_libraries(cataclysm-server PRIVATE ${SERVER_ENGINE_LIB})
    target_link_libraries(cataclysm-server PRIVATE enet)

    if (CMAKE_THREAD_LIBS_INIT)
        target_link_libraries(cataclysm-server PRIVATE ${CMAKE_THREAD_LIBS_INIT})
    endif ()

    if (WIN32)
        target_link_libraries(cataclysm-server PRIVATE ws2_32 winmm)
    endif ()

    if (RELEASE)
        install(TARGETS cataclysm-server RUNTIME)
    endif ()

    message(STATUS "Co-op networking: ENABLED — cataclysm-server links ${SERVER_ENGINE_LIB}")
endif ()
```

- [ ] **Step 4: Add the `--headless-selftest` flag to `src/server_main.cpp`.** Add `#include "server_headless.h"` right after `#include "net_protocol.h"` (line 2), add `#include <string>` after `#include <thread>`, replace the body of `print_usage` with:
```cpp
static void print_usage( const char *prog ) {
    printf( "Usage: %s [--port PORT] [--players MAX] [--user-dir DIR]\n", prog );
    printf( "       %s --headless-selftest [--user-dir DIR]\n", prog );
    printf( "  --port              UDP port to listen on   (default: %u)\n", NET_DEFAULT_PORT );
    printf( "  --players           Max simultaneous players (default: %d)\n", NET_MAX_CLIENTS );
    printf( "  --user-dir          Server data directory   (default: ./server_user_dir/)\n" );
    printf( "  --headless-selftest Boot the engine with no window, generate a map,\n" );
    printf( "                      advance the calendar, save, then exit\n" );
    printf( "\nExample:\n  %s --port 7777 --players 4\n", prog );
}
```
and insert into the argument loop, immediately before the `--help` branch:
```cpp
        } else if( std::strcmp( argv[i], "--user-dir" ) == 0 && i + 1 < argc ) {
            user_dir = argv[++i];
            if( user_dir.empty() || user_dir.back() != '/' ) {
                user_dir += '/';
            }
        } else if( std::strcmp( argv[i], "--headless-selftest" ) == 0 ) {
            headless_selftest = true;
```
declaring above the loop:
```cpp
    std::string user_dir       = "./server_user_dir/";
    bool        headless_selftest = false;
```
and inserting right after the loop closes (before `std::signal( SIGINT, ... )`):
```cpp
    if( headless_selftest ) {
        printf( "=== Cataclysm-DDA headless engine selftest ===\n" );
        return server_headless::run_selftest( user_dir );
    }
```

- [ ] **Step 5: Configure the curses+tests build directory.** From the repo root in the MSYS2 UCRT64 shell:
```bash
cmake -S . -B build-coop -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DNET=ON -DCURSES=ON -DTILES=OFF -DTESTS=ON -DMSYS2=ON \
  -DDYNAMIC_LINKING=OFF -DCMAKE_CXX_FLAGS="-Wno-maybe-uninitialized"
```
If configure fails complaining about `msgfmt`/`GETTEXT_MSGFMT_EXECUTABLE`, install it with `pacman -S mingw-w64-ucrt-x86_64-gettext` and re-run the same command.

- [ ] **Step 6: Configure the tiles build directory (warning baseline for the third target).**
```bash
cmake -S . -B build-coop-tiles -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DNET=ON -DCURSES=OFF -DTILES=ON -DSOUND=OFF -DTESTS=OFF -DMSYS2=ON \
  -DDYNAMIC_LINKING=OFF -DCMAKE_CXX_FLAGS="-Wno-maybe-uninitialized"
```

- [ ] **Step 7: Build the three targets and record the warning baseline.**
```bash
cmake --build build-coop --target cataclysm cataclysm-server 2>&1 | tee build-coop-baseline.log
cmake --build build-coop-tiles --target cataclysm-tiles 2>&1 | tee build-tiles-baseline.log
grep -c warning: build-coop-baseline.log build-tiles-baseline.log
```
Every later task must keep those two `warning:` counts at or below these numbers.

- [ ] **Step 8: Run the gate.** From the repo root (the working directory must be the repo root so `data/` resolves):
```bash
./build-coop/src/cataclysm-server.exe --headless-selftest
echo "exit code: $?"
```
**PASSES** if and only if stdout contains, in order, the lines
`[selftest] step 1/5 OK terrain_types=<N>` with N greater than 1,
`[selftest] step 2/5 OK sampled_non_null_tiles=<M>` with M greater than 0,
`[selftest] step 3/5 OK`,
`[selftest] step 4/5 OK turn_before=<a> turn_after=<b>` with b - a == 3600,
`[selftest] step 5/5 OK`,
`[selftest] RESULT: PASS`,
the exit code is 0, and no terminal window/curses screen is drawn (output stays plain scrollback).

**DOES NOT PASS** if the process exits non-zero, prints any `[selftest] FAIL`, aborts/crashes, hangs waiting for input, or clears the terminal. In that case **STOP the plan**: Enfoque A del spec queda invalidado tal como está diseñado, no ejecutes ninguna tarea posterior, y reportá al usuario el `[selftest] FAIL step N` exacto más el mensaje de excepción para reconsiderar el enfoque (spec, sección "Riesgos técnicos", Riesgo 1).

- [ ] **Step 9: Commit**
```bash
git add src/server_headless.h src/server_headless.cpp src/server_main.cpp src/CMakeLists.txt
git commit -m "server: link full engine and add --headless-selftest gate

Validates spec Riesgo 1: game/map/overmapbuffer can be instantiated,
generate a map, load submaps, advance the calendar and save with no
ncurses/SDL window, by reusing the engine's existing test_mode guard.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 2: Avatar context switch — `current_avatar` / `swap_avatar` (Riesgo 2)

**Files:**
- Create: `src/current_avatar.h`
- Create: `src/current_avatar.cpp`
- Modify: `src/game.h:173-196` (friend list), `src/game.h:1144-1163` (data members)
- Modify: `src/game.cpp:450-471` (constructor), `src/game.cpp:11482-11496` (the three accessors)
- Test: `tests/swap_avatar_test.cpp`

**Interfaces:**
- Consumes: nothing from Task 1 (independent, but sequenced after the gate).
- Produces:
  - `class current_avatar` with `avatar &get_avatar_ref()`
  - `class swap_avatar` with `explicit swap_avatar( avatar &new_avatar )` (RAII, restores on destruction)
  - `get_avatar()`, `get_player_character()` and `get_player_view()` now resolve through `g->current_avatar`.

- [ ] **Step 1: Write the failing test `tests/swap_avatar_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <string>

#include "avatar.h"
#include "character.h"
#include "current_avatar.h"
#include "game.h"

TEST_CASE( "swap_avatar rebinds the current character accessors", "[coop][avatar]" )
{
    avatar &original = get_avatar();
    avatar other;
    other.name = "Context Switch Dummy";

    REQUIRE( &get_avatar() == &original );
    {
        swap_avatar sw( other );
        CHECK( &get_avatar() == &other );
        CHECK( &get_player_character() == static_cast<Character *>( &other ) );
        CHECK( get_player_character().name == std::string( "Context Switch Dummy" ) );
    }
    CHECK( &get_avatar() == &original );
    CHECK( &get_player_character() == static_cast<Character *>( &original ) );
}

TEST_CASE( "swap_avatar nests and unwinds in order", "[coop][avatar]" )
{
    avatar &original = get_avatar();
    avatar first;
    avatar second;

    {
        swap_avatar outer( first );
        REQUIRE( &get_avatar() == &first );
        {
            swap_avatar inner( second );
            CHECK( &get_avatar() == &second );
        }
        CHECK( &get_avatar() == &first );
    }
    CHECK( &get_avatar() == &original );
}
```

- [ ] **Step 2: Run the test to confirm it fails to compile** (no `current_avatar.h` yet):
```bash
cmake --build build-coop --target cata_test
```
Expected: a compile error `current_avatar.h: No such file or directory`.

- [ ] **Step 3: Create `src/current_avatar.h`** with exactly this content:
```cpp
#pragma once
#ifndef CATA_SRC_CURRENT_AVATAR_H
#define CATA_SRC_CURRENT_AVATAR_H

class avatar;

// The purpose of this class is to contain a reference to the character that
// currently counts as "the player" for get_avatar()/get_player_character()/
// get_player_view(). In single player it is always game::u. On the dedicated
// server it is temporarily rebound to the authoritative character of whichever
// client's action is being processed. Its only intended use is to be kept by
// the game object. Mirrors ::current_map in current_map.h.
class current_avatar
{
        friend class game;
        friend class swap_avatar;

    protected:
        void set( avatar *new_avatar ) {
            current = new_avatar;
        }

    public:
        avatar &get_avatar_ref();
    protected:
        avatar *current = nullptr;
};

// The purpose of this class is to swap out the current avatar for the duration
// of this object's lifetime, so that unmodified engine code that calls
// get_avatar()/get_player_character() operates on another character.
// Mirrors ::swap_map in current_map.h.
class swap_avatar
{
    public:
        explicit swap_avatar( avatar &new_avatar );
        ~swap_avatar();

        swap_avatar( const swap_avatar & ) = delete;
        swap_avatar &operator=( const swap_avatar & ) = delete;

    private:
        avatar *previous;
};

#endif // CATA_SRC_CURRENT_AVATAR_H
```

- [ ] **Step 4: Create `src/current_avatar.cpp`** with exactly this content:
```cpp
#include "current_avatar.h"

#include <memory>

#include "avatar.h"
#include "game.h"

avatar &current_avatar::get_avatar_ref()
{
    return *current;
}

swap_avatar::swap_avatar( avatar &new_avatar )
{
    previous = g->current_avatar.current;
    g->current_avatar.set( &new_avatar );
}

swap_avatar::~swap_avatar()
{
    g->current_avatar.set( previous );
}
```

- [ ] **Step 5: Declare the members in `src/game.h`.** In the friend list at `src/game.h:173-196`, add `        friend class swap_avatar;` immediately after the existing `        friend class swap_map;` line. Then in the data block at `src/game.h:1144-1163`, add `        pimpl<::current_avatar> current_avatar_ptr; // NOLINT(cata-serialize)` immediately after the existing `        pimpl<::current_map> current_map_ptr; // NOLINT(cata-serialize)` line, and add `        ::current_avatar &current_avatar; // NOLINT(cata-serialize)` immediately after the existing sibling line `        ::current_map &current_map; // NOLINT(cata-serialize)`. Finally add the forward declaration `class current_avatar;` immediately after the existing `class current_map;` at `src/game.h:73`.

- [ ] **Step 6: Wire the constructor in `src/game.cpp`.** Add `#include "current_avatar.h"` immediately after the existing `#include "current_map.h"` at `src/game.cpp:83`. In the `game::game()` initializer list (`src/game.cpp:450-467`), add `    current_avatar( *current_avatar_ptr ),` immediately after the existing `    current_map( *current_map_ptr ),` line. In the constructor body, add `    current_avatar.set( &u );` immediately after the existing `    current_map.set( &m );` line.

- [ ] **Step 7: Route the three accessors through the indirection.** Replace `src/game.cpp:11482-11496` (the three functions currently returning `g->u`) with:
```cpp
Character &get_player_character()
{
    return g->current_avatar.get_avatar_ref();
}

viewer &get_player_view()
{
    return g->current_avatar.get_avatar_ref();
}

avatar &get_avatar()
{
    return g->current_avatar.get_avatar_ref();
}
```

- [ ] **Step 8: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test cataclysm cataclysm-server
./build-coop/tests/cata_test.exe "[coop][avatar]"
```
Expected: `All tests passed (10 assertions in 2 test cases)`.

- [ ] **Step 9: Verify no new warnings.**
```bash
cmake --build build-coop --target cataclysm cataclysm-server 2>&1 | grep -c warning:
```
Expected: a count not higher than the Task 1 Step 7 baseline for `build-coop-baseline.log`.

- [ ] **Step 10: Commit**
```bash
git add src/current_avatar.h src/current_avatar.cpp src/game.h src/game.cpp tests/swap_avatar_test.cpp
git commit -m "engine: add current_avatar/swap_avatar context switch

Mirrors current_map/swap_map. get_avatar(), get_player_character() and
get_player_view() now resolve through g->current_avatar, which defaults to
g->u, so single player behaviour is unchanged while the server can rebind
'the player' to one client's authoritative character per action.

Addresses spec Riesgo 2 without touching the thousands of existing
get_avatar()/get_player_character() call sites.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 3: Protocol extension — `PLAYER_ACTION`, `MAP_DELTA`, `ENTITY_UPDATE`, `WORLD_SNAPSHOT`

**Files:**
- Modify: `src/net_protocol.h` (append only; existing constants, enum values and structs untouched)
- Test: `tests/net_protocol_test.cpp`

**Interfaces:**
- Consumes: nothing.
- Produces: `NetMsgType::PLAYER_ACTION = 20`, `MAP_DELTA = 21`, `ENTITY_UPDATE = 22`, `WORLD_SNAPSHOT = 23`; `enum class NetActionType`; structs `NetPlayerAction`, `NetMapTile`, `NetMapDelta`, `NetEntityRecord`, `NetEntityUpdate`, `NetWorldSnapshot`; helpers `net_map_delta_size( uint16_t )`, `net_entity_update_size( uint16_t )`; constants `NET_MAP_DELTA_MAX_TILES = 256`, `NET_ENTITY_UPDATE_MAX = 32`, `NET_VIEW_RADIUS = 24`.

- [ ] **Step 1: Write the failing test `tests/net_protocol_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <cstddef>
#include <cstdint>

#include "net_protocol.h"

TEST_CASE( "existing protocol messages keep their wire layout", "[coop][net]" )
{
    CHECK( static_cast<uint8_t>( NetMsgType::HANDSHAKE ) == 0 );
    CHECK( static_cast<uint8_t>( NetMsgType::HANDSHAKE_ACK ) == 1 );
    CHECK( static_cast<uint8_t>( NetMsgType::PING ) == 2 );
    CHECK( static_cast<uint8_t>( NetMsgType::PONG ) == 3 );
    CHECK( static_cast<uint8_t>( NetMsgType::DISCONNECT ) == 4 );
    CHECK( static_cast<uint8_t>( NetMsgType::PLAYER_STATE ) == 10 );

    CHECK( sizeof( NetHeader ) == 5 );
    CHECK( sizeof( NetHandshake ) == 41 );
    CHECK( sizeof( NetHandshakeAck ) == 74 );
    CHECK( sizeof( NetPing ) == 13 );
    CHECK( sizeof( NetPong ) == 17 );
    CHECK( sizeof( NetPlayerState ) == 62 );
}

TEST_CASE( "authoritative world messages are added without colliding", "[coop][net]" )
{
    CHECK( static_cast<uint8_t>( NetMsgType::PLAYER_ACTION ) == 20 );
    CHECK( static_cast<uint8_t>( NetMsgType::MAP_DELTA ) == 21 );
    CHECK( static_cast<uint8_t>( NetMsgType::ENTITY_UPDATE ) == 22 );
    CHECK( static_cast<uint8_t>( NetMsgType::WORLD_SNAPSHOT ) == 23 );

    CHECK( sizeof( NetPlayerAction ) == 13 );
    CHECK( sizeof( NetMapTile ) == 16 );
    CHECK( sizeof( NetEntityRecord ) == 58 );
    CHECK( sizeof( NetWorldSnapshot ) == 101 );

    CHECK( net_map_delta_size( 0 ) == offsetof( NetMapDelta, tiles ) );
    CHECK( net_map_delta_size( 1 ) == offsetof( NetMapDelta, tiles ) + sizeof( NetMapTile ) );
    CHECK( net_map_delta_size( NET_MAP_DELTA_MAX_TILES ) == sizeof( NetMapDelta ) );

    CHECK( net_entity_update_size( 0 ) == offsetof( NetEntityUpdate, entities ) );
    CHECK( net_entity_update_size( NET_ENTITY_UPDATE_MAX ) == sizeof( NetEntityUpdate ) );

    CHECK( NET_MAP_DELTA_MAX_TILES == 256 );
    CHECK( NET_ENTITY_UPDATE_MAX == 32 );
    CHECK( NET_VIEW_RADIUS == 24 );
    CHECK( NET_PROTOCOL_VERSION == 2 );
}
```

- [ ] **Step 2: Run to confirm failure.**
```bash
cmake --build build-coop --target cata_test
```
Expected: compile errors such as `'PLAYER_ACTION' is not a member of 'NetMsgType'`.

- [ ] **Step 3: Extend `src/net_protocol.h`.** Change the include block at the top from `#include <cstdint>` / `#include <cstring>` to:
```cpp
#include <cstddef>
#include <cstdint>
#include <cstring>
```
Change `constexpr uint32_t NET_PROTOCOL_VERSION   = 1;` to:
```cpp
// Bumped to 2 when the authoritative-world messages (20..23) were added.
// Existing message layouts are unchanged; the server has never validated this
// field, so old peers keep working exactly as before.
constexpr uint32_t NET_PROTOCOL_VERSION   = 2;
```
Add after `constexpr int NET_MAX_CLIENTS = 8;`:
```cpp
// Max tiles carried by a single MAP_DELTA packet. Bigger areas are streamed as
// several consecutive MAP_DELTA packets on the reliable channel.
constexpr uint16_t NET_MAP_DELTA_MAX_TILES = 256;
// Max entity records carried by a single ENTITY_UPDATE packet.
constexpr uint16_t NET_ENTITY_UPDATE_MAX   = 32;
// Half-width, in map squares, of the terrain window the server streams to each
// client around that client's authoritative character.
constexpr int      NET_VIEW_RADIUS         = 24;
```
Add the four new enumerators to `NetMsgType`, after the existing `PLAYER_STATE = 10,` line:
```cpp
    PLAYER_ACTION  = 20,  // Subsystem 1: client -> server, reliable
    MAP_DELTA      = 21,  // Subsystem 1: server -> client, reliable
    ENTITY_UPDATE  = 22,  // Subsystem 1: server -> client, unreliable
    WORLD_SNAPSHOT = 23,  // Subsystem 1: server -> client, reliable, on (re)connect
```
Then, inside the existing `#pragma pack(push, 1)` region and immediately before `#pragma pack(pop)`, append:
```cpp
enum class NetActionType : uint8_t {
    MOVE = 0,   // dx/dy/dz is a one-step relative move
};

struct NetPlayerAction {
    NetHeader     header;
    uint32_t      player_id;
    NetActionType action;
    int8_t        dx;
    int8_t        dy;
    int8_t        dz;
};

struct NetMapTile {
    int32_t  abs_x;
    int32_t  abs_y;
    int32_t  abs_z;
    uint32_t ter_id;   // int_id<ter_t>::to_i() on the server
};

struct NetMapDelta {
    NetHeader  header;
    uint32_t   player_id;
    uint16_t   tile_count;
    NetMapTile tiles[NET_MAP_DELTA_MAX_TILES];
};

struct NetEntityRecord {
    uint32_t entity_id;
    char     name[32];
    int32_t  abs_x;
    int32_t  abs_y;
    int32_t  abs_z;
    int32_t  hp;
    int32_t  hp_max;
    uint8_t  is_alive;
    uint8_t  kind;     // 0 == player character
};

struct NetEntityUpdate {
    NetHeader       header;
    uint32_t        player_id;
    uint16_t        entity_count;
    NetEntityRecord entities[NET_ENTITY_UPDATE_MAX];
};

struct NetWorldSnapshot {
    NetHeader header;
    uint32_t  player_id;
    char      world_name[64];
    uint32_t  ter_type_count;      // ter_t::count() on the server
    int32_t   ter_table_hash;      // djb2 over the concatenated terrain string ids
    int32_t   spawn_abs_x;
    int32_t   spawn_abs_y;
    int32_t   spawn_abs_z;
    uint32_t  calendar_turn;       // to_turn<int>( calendar::turn )
    uint32_t  initial_tile_count;  // tiles that follow in MAP_DELTA packets
};
```
Finally, after the closing `#pragma pack(pop)`, append:
```cpp
// Only the used prefix of a MAP_DELTA / ENTITY_UPDATE is put on the wire.
inline size_t net_map_delta_size( uint16_t tile_count )
{
    return offsetof( NetMapDelta, tiles ) +
           static_cast<size_t>( tile_count ) * sizeof( NetMapTile );
}

inline size_t net_entity_update_size( uint16_t entity_count )
{
    return offsetof( NetEntityUpdate, entities ) +
           static_cast<size_t>( entity_count ) * sizeof( NetEntityRecord );
}
```

- [ ] **Step 4: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test cataclysm cataclysm-server
./build-coop/tests/cata_test.exe "[coop][net]"
```
Expected: `All tests passed (28 assertions in 2 test cases)`.

- [ ] **Step 5: Commit**
```bash
git add src/net_protocol.h tests/net_protocol_test.cpp
git commit -m "net: add PLAYER_ACTION/MAP_DELTA/ENTITY_UPDATE/WORLD_SNAPSHOT

Purely additive extension of net_protocol.h. Existing enum values and
struct layouts are pinned by tests/net_protocol_test.cpp so HANDSHAKE,
PING/PONG, DISCONNECT and PLAYER_STATE stay wire-compatible.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 4: Authoritative character registry (reconnection by name)

**Files:**
- Create: `src/server_characters.h`
- Create: `src/server_characters.cpp`
- Test: `tests/server_characters_test.cpp`

**Interfaces:**
- Consumes: `swap_avatar` from Task 2.
- Produces:
  - `struct server_character { uint32_t client_id; std::string player_name; std::unique_ptr<avatar> who; bool online; }`
  - `class server_character_registry` with `server_character *attach_client( uint32_t client_id, const std::string &player_name, const tripoint_abs_ms &spawn )`, `void detach_client( uint32_t client_id )`, `server_character *find_by_client( uint32_t client_id )`, `server_character *find_by_name( const std::string &player_name )`, `size_t size() const`, `void clear()`, `const std::vector<std::unique_ptr<server_character>> &all() const`.

Note: new `src/*.cpp` files are picked up automatically by the `file(GLOB CATACLYSM_DDA_SOURCES ...)` at `src/CMakeLists.txt:16-18`, so they land in `cataclysm-common` and are directly testable from `cata_test`. No CMake edit is needed for this task or for Tasks 5-8, 11.

- [ ] **Step 1: Write the failing test `tests/server_characters_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <string>

#include "avatar.h"
#include "coordinates.h"
#include "server_characters.h"

static const tripoint_abs_ms spawn_a( 2160, 2160, 0 );

TEST_CASE( "registry creates one authoritative character per player name", "[coop][server]" )
{
    server_character_registry reg;
    REQUIRE( reg.size() == 0 );

    server_character *alpha = reg.attach_client( 1, "Alpha", spawn_a );
    REQUIRE( alpha != nullptr );
    REQUIRE( alpha->who != nullptr );
    CHECK( alpha->player_name == std::string( "Alpha" ) );
    CHECK( alpha->who->name == std::string( "Alpha" ) );
    CHECK( alpha->client_id == 1 );
    CHECK( alpha->online );
    CHECK( reg.size() == 1 );

    server_character *beta = reg.attach_client( 2, "Beta", spawn_a );
    REQUIRE( beta != nullptr );
    CHECK( reg.size() == 2 );
    CHECK( beta->who.get() != alpha->who.get() );

    reg.clear();
    CHECK( reg.size() == 0 );
}

TEST_CASE( "reconnecting by name recovers the same character", "[coop][server]" )
{
    server_character_registry reg;
    server_character *first = reg.attach_client( 7, "Alpha", spawn_a );
    REQUIRE( first != nullptr );
    avatar *const original_avatar = first->who.get();

    reg.detach_client( 7 );
    CHECK( reg.size() == 1 );
    CHECK( reg.find_by_client( 7 ) == nullptr );
    server_character *offline = reg.find_by_name( "Alpha" );
    REQUIRE( offline != nullptr );
    CHECK_FALSE( offline->online );
    CHECK( offline->client_id == 0 );

    server_character *again = reg.attach_client( 99, "Alpha", spawn_a );
    REQUIRE( again != nullptr );
    CHECK( reg.size() == 1 );
    CHECK( again->who.get() == original_avatar );
    CHECK( again->client_id == 99 );
    CHECK( again->online );

    reg.clear();
}

TEST_CASE( "registry lookups by client id and by name agree", "[coop][server]" )
{
    server_character_registry reg;
    reg.attach_client( 3, "Gamma", spawn_a );
    CHECK( reg.find_by_client( 3 ) == reg.find_by_name( "Gamma" ) );
    CHECK( reg.find_by_client( 4 ) == nullptr );
    CHECK( reg.find_by_name( "Nobody" ) == nullptr );
    reg.clear();
}
```

- [ ] **Step 2: Run to confirm failure.**
```bash
cmake --build build-coop --target cata_test
```
Expected: `server_characters.h: No such file or directory`.

- [ ] **Step 3: Create `src/server_characters.h`** with exactly this content:
```cpp
#pragma once
#ifndef CATA_SRC_SERVER_CHARACTERS_H
#define CATA_SRC_SERVER_CHARACTERS_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "coords_fwd.h"

class avatar;

// One authoritative character owned by the dedicated server. It stays in the
// world when its client disconnects (online == false, client_id == 0) so that
// reconnecting with the same player name recovers it instead of creating a
// duplicate. Spec: "Manejo de errores y casos borde / Reconexion".
struct server_character {
    uint32_t                client_id = 0;
    std::string             player_name;
    std::unique_ptr<avatar> who;
    bool                    online = false;
};

class server_character_registry
{
    public:
        // Binds client_id to the character named player_name, creating it at
        // `spawn` the first time that name is seen. Never returns nullptr
        // unless character creation itself threw.
        server_character *attach_client( uint32_t client_id, const std::string &player_name,
                                         const tripoint_abs_ms &spawn );
        // Puts the character of client_id "on pause": still in the world, not
        // controlled by anyone.
        void detach_client( uint32_t client_id );

        server_character *find_by_client( uint32_t client_id );
        server_character *find_by_name( const std::string &player_name );

        size_t size() const;
        void clear();
        const std::vector<std::unique_ptr<server_character>> &all() const;

    private:
        std::vector<std::unique_ptr<server_character>> characters_;
};

#endif // CATA_SRC_SERVER_CHARACTERS_H
```

- [ ] **Step 4: Create `src/server_characters.cpp`** with exactly this content:
```cpp
#include "server_characters.h"

#include <algorithm>
#include <memory>
#include <string>

#include "avatar.h"
#include "coordinates.h"
#include "current_avatar.h"
#include "enums.h"
#include "game.h"

server_character *server_character_registry::attach_client( uint32_t client_id,
        const std::string &player_name, const tripoint_abs_ms &spawn )
{
    if( server_character *existing = find_by_name( player_name ) ) {
        existing->client_id = client_id;
        existing->online = true;
        return existing;
    }

    auto entry = std::make_unique<server_character>();
    entry->client_id = client_id;
    entry->player_name = player_name;
    entry->online = true;
    entry->who = std::make_unique<avatar>();
    {
        // avatar::create() and everything it calls reach for get_avatar() /
        // get_player_character(); bind them to the new character first.
        swap_avatar sw( *entry->who );
        entry->who->create( character_type::NOW );
        entry->who->setID( g->assign_npc_id(), false );
        entry->who->name = player_name;
        entry->who->move_to( spawn );
    }
    characters_.push_back( std::move( entry ) );
    return characters_.back().get();
}

void server_character_registry::detach_client( uint32_t client_id )
{
    if( server_character *entry = find_by_client( client_id ) ) {
        entry->client_id = 0;
        entry->online = false;
    }
}

server_character *server_character_registry::find_by_client( uint32_t client_id )
{
    if( client_id == 0 ) {
        return nullptr;
    }
    for( const std::unique_ptr<server_character> &entry : characters_ ) {
        if( entry->online && entry->client_id == client_id ) {
            return entry.get();
        }
    }
    return nullptr;
}

server_character *server_character_registry::find_by_name( const std::string &player_name )
{
    for( const std::unique_ptr<server_character> &entry : characters_ ) {
        if( entry->player_name == player_name ) {
            return entry.get();
        }
    }
    return nullptr;
}

size_t server_character_registry::size() const
{
    return characters_.size();
}

void server_character_registry::clear()
{
    characters_.clear();
}

const std::vector<std::unique_ptr<server_character>> &server_character_registry::all() const
{
    return characters_;
}
```

- [ ] **Step 5: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test
./build-coop/tests/cata_test.exe "[coop][server]"
```
Expected: `All tests passed (21 assertions in 3 test cases)`. This is spec test case 4 (reconexión) at the unit level; the end-to-end version is Task 14.

- [ ] **Step 6: Commit**
```bash
git add src/server_characters.h src/server_characters.cpp tests/server_characters_test.cpp
git commit -m "server: authoritative character registry keyed by player name

Replaces the single-avatar assumption on the server side with one owned
avatar per connected client. Disconnecting pauses a character instead of
deleting it, so reconnecting with the same name recovers it.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 5: `server_world` — one shared world, one save owner

**Files:**
- Create: `src/server_world.h`
- Create: `src/server_world.cpp`
- Modify: `src/server_main.cpp` (boot the world on startup, save on shutdown, `--world` flag)
- Test: `tests/server_world_test.cpp`

**Interfaces:**
- Consumes: `server_headless::boot/shutdown` (Task 1), `server_character_registry` (Task 4).
- Produces:
  - `class server_world` with `bool boot( const std::string &world_name, const std::string &user_dir, std::string &err )`, `void save()`, `void shutdown()`, `bool is_booted() const`, `const std::string &world_name() const`, `tripoint_abs_ms default_spawn() const`, `void center_bubble_on( const tripoint_abs_ms &pos )`, `server_character_registry &characters()`
  - `server_world &get_server_world()`

- [ ] **Step 1: Write the failing test `tests/server_world_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <string>

#include "coordinates.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "server_world.h"
#include "type_id.h"

TEST_CASE( "server_world exposes a spawn inside the loaded reality bubble", "[coop][server]" )
{
    // cata_test has already booted the engine, so we drive the parts of
    // server_world that do not re-boot it.
    server_world &world = get_server_world();
    const tripoint_abs_ms spawn = world.default_spawn();
    world.center_bubble_on( spawn );

    map &here = get_map();
    CHECK( here.inbounds( spawn ) );
    CHECK( here.get_bub( spawn ).z() == spawn.z() );
}

TEST_CASE( "server_world recentres the reality bubble on demand", "[coop][server]" )
{
    server_world &world = get_server_world();
    const tripoint_abs_ms first = world.default_spawn();
    const tripoint_abs_ms far_away = first + point_rel_ms( MAPSIZE_X * 2, 0 );

    world.center_bubble_on( far_away );
    map &here = get_map();
    CHECK( here.inbounds( far_away ) );

    world.center_bubble_on( first );
    CHECK( get_map().inbounds( first ) );
}

TEST_CASE( "server_world owns a character registry", "[coop][server]" )
{
    server_world &world = get_server_world();
    world.characters().clear();
    REQUIRE( world.characters().size() == 0 );
    world.center_bubble_on( world.default_spawn() );
    world.characters().attach_client( 1, "WorldTestAlpha", world.default_spawn() );
    CHECK( world.characters().size() == 1 );
    world.characters().clear();
}
```

- [ ] **Step 2: Run to confirm failure.**
```bash
cmake --build build-coop --target cata_test
```
Expected: `server_world.h: No such file or directory`.

- [ ] **Step 3: Create `src/server_world.h`** with exactly this content:
```cpp
#pragma once
#ifndef CATA_SRC_SERVER_WORLD_H
#define CATA_SRC_SERVER_WORLD_H

#include <string>

#include "coords_fwd.h"
#include "server_characters.h"

// The one shared world the dedicated server owns: a single map, a single
// overmapbuffer/mapbuffer, a single calendar and a single save on disk.
// Spec: "Es el unico proceso que lee/escribe el save del mundo compartido."
class server_world
{
    public:
        bool boot( const std::string &world_name, const std::string &user_dir, std::string &err );
        // Writes the reality bubble, the overmaps and the mapbuffer to disk.
        void save();
        void shutdown();

        bool is_booted() const;
        const std::string &world_name() const;

        // Centre of overmap (0,0). Every character spawns here so that a client
        // can mirror the region with a single empty local overmap.
        tripoint_abs_ms default_spawn() const;

        // Moves the reality bubble so that `pos` is inside it. Subsystem 1 has a
        // single bubble shared by all players; it is recentred on the acting
        // character before each action. Multi-bubble simulation is subsystem 2.
        void center_bubble_on( const tripoint_abs_ms &pos );

        server_character_registry &characters();

        // Binds a network client to its authoritative character, creating it at
        // default_spawn() the first time this player name is seen.
        server_character *attach_client( uint32_t client_id, const std::string &player_name );
        void detach_client( uint32_t client_id );

        // Applies one relative step for the given client's character on the real
        // shared map, with get_avatar()/get_player_character() rebound to that
        // character for the duration of the call. Returns whatever
        // avatar_action::move() returned; false if the client is unknown.
        bool apply_move( uint32_t client_id, int dx, int dy, int dz );

    private:
        bool        booted_ = false;
        std::string world_name_;
        server_character_registry characters_;
};

server_world &get_server_world();

#endif // CATA_SRC_SERVER_WORLD_H
```

- [ ] **Step 4: Create `src/server_world.cpp`** with exactly this content:
```cpp
#include "server_world.h"

#include <cstdio>
#include <exception>
#include <string>

#include "avatar.h"
#include "avatar_action.h"
#include "coordinates.h"
#include "current_avatar.h"
#include "game.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "overmapbuffer.h"
#include "point.h"
#include "server_characters.h"
#include "server_headless.h"

// Centre of overmap (0,0): 180x180 OMT == 360x360 submaps == 4320x4320 map squares.
static constexpr int SERVER_SPAWN_MS = 180 * SEEX;

bool server_world::boot( const std::string &world_name, const std::string &user_dir,
                         std::string &err )
{
    if( booted_ ) {
        err = "server_world already booted";
        return false;
    }
    if( !server_headless::boot( world_name, user_dir, err ) ) {
        return false;
    }
    world_name_ = world_name;
    booted_ = true;
    center_bubble_on( default_spawn() );
    return true;
}

void server_world::save()
{
    if( !booted_ ) {
        return;
    }
    try {
        get_map().save();
        overmap_buffer.save();
        MAPBUFFER.save();
        printf( "[server] World '%s' saved\n", world_name_.c_str() );
    } catch( const std::exception &e ) {
        fprintf( stderr, "[server] Failed to save world: %s\n", e.what() );
    }
}

void server_world::shutdown()
{
    if( !booted_ ) {
        return;
    }
    characters_.clear();
    server_headless::shutdown();
    booted_ = false;
}

bool server_world::is_booted() const
{
    return booted_;
}

const std::string &server_world::world_name() const
{
    return world_name_;
}

tripoint_abs_ms server_world::default_spawn() const
{
    return tripoint_abs_ms( SERVER_SPAWN_MS, SERVER_SPAWN_MS, 0 );
}

void server_world::center_bubble_on( const tripoint_abs_ms &pos )
{
    map &here = get_map();
    if( here.inbounds( pos ) ) {
        return;
    }
    tripoint_abs_sm lev = project_to<coords::sm>( pos );
    lev -= point( HALF_MAPSIZE, HALF_MAPSIZE );
    g->load_map( lev, false );
}

server_character_registry &server_world::characters()
{
    return characters_;
}

server_character *server_world::attach_client( uint32_t client_id, const std::string &player_name )
{
    center_bubble_on( default_spawn() );
    return characters_.attach_client( client_id, player_name, default_spawn() );
}

void server_world::detach_client( uint32_t client_id )
{
    characters_.detach_client( client_id );
}

bool server_world::apply_move( uint32_t client_id, int dx, int dy, int dz )
{
    server_character *sc = characters_.find_by_client( client_id );
    if( sc == nullptr || sc->who == nullptr ) {
        return false;
    }
    center_bubble_on( sc->who->pos_abs() );
    map &here = get_map();
    swap_avatar sw( *sc->who );
    return avatar_action::move( *sc->who, here, tripoint_rel_ms( dx, dy, dz ) );
}

server_world &get_server_world()
{
    static server_world instance;
    return instance;
}
```
Note: this consolidated `server_world.cpp` already contains the `attach_client`/`detach_client`/`apply_move` bodies described separately below in Task 6 — write the file once, here, with everything above. Task 6 only adds the test file and verifies these three methods; do not write `server_world.cpp` a second time.

- [ ] **Step 5: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test
./build-coop/tests/cata_test.exe "[coop][server]"
```
Expected: `All tests passed` across the test cases from Task 4 plus the 3 new ones in this task.

- [ ] **Step 6: Boot the world from `src/server_main.cpp`.** Add `#include "server_world.h"` right after the `#include "server_headless.h"` added in Task 1. Add a `--world` flag in the argument loop, immediately before the `--user-dir` branch:
```cpp
        } else if( std::strcmp( argv[i], "--world" ) == 0 && i + 1 < argc ) {
            world_name = argv[++i];
```
declaring `    std::string world_name = "CoopWorld";` next to `user_dir`, and add the corresponding usage line inside `print_usage`:
```cpp
    printf( "  --world             Shared world name       (default: CoopWorld)\n" );
```
Then, immediately after the `printf( "Protocol version: %u\n", NET_PROTOCOL_VERSION );` line, insert:
```cpp
    std::string boot_err;
    if( !get_server_world().boot( world_name, user_dir, boot_err ) ) {
        fprintf( stderr, "Failed to boot shared world '%s': %s\n",
                 world_name.c_str(), boot_err.c_str() );
        return 1;
    }
    printf( "Shared world '%s' ready (user dir: %s)\n", world_name.c_str(), user_dir.c_str() );
```
and replace the shutdown tail (`printf( "\nShutting down...\n" ); server.stop(); return 0;`) with:
```cpp
    printf( "\nShutting down...\n" );
    server.stop();
    get_server_world().save();
    get_server_world().shutdown();
    return 0;
```

- [ ] **Step 7: Verify the server boots and saves the shared world.**
```bash
cmake --build build-coop --target cataclysm-server
./build-coop/src/cataclysm-server.exe --port 7777 --world CoopWorld
```
Expected stdout, before you press Ctrl+C: `Shared world 'CoopWorld' ready (user dir: ./server_user_dir/)` followed by `[server] Listening on port 7777  (max 8 players)` and `Server ready — press Ctrl+C to stop`. Press Ctrl+C; expected: `Shutting down...`, `[server] Stopped`, `[server] World 'CoopWorld' saved`. Then confirm the save exists:
```bash
ls server_user_dir/save/CoopWorld/
```
Expected: the directory exists and contains at least `o.0.0` and one `maps/` subdirectory.

- [ ] **Step 8: Commit**
```bash
git add src/server_world.h src/server_world.cpp src/server_main.cpp tests/server_world_test.cpp
git commit -m "server: own a single shared world with a single save

cataclysm-server now boots one real map/overmapbuffer/calendar at startup
and writes it back on shutdown. Adds --world and --user-dir.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 6: Apply a client's move on the authoritative map

**Files:**
- Test: `tests/server_world_action_test.cpp`

**Note:** `server_world::attach_client`, `server_world::detach_client` and `server_world::apply_move` were already declared and implemented in Task 5's `server_world.h`/`server_world.cpp` above, because the three methods share a single header/source pair with the rest of `server_world` and splitting them across two edits to the same files would leave Task 5 non-compiling on its own. This task's only remaining work is to write and pass the dedicated test for `apply_move`'s behavior (movement, avatar-binding hygiene, unknown client).

**Interfaces:**
- Consumes: `swap_avatar` (Task 2), `server_character_registry::attach_client` (Task 4), `server_world::center_bubble_on`, `attach_client`, `apply_move` (Task 5).
- Produces: nothing new — this task only adds test coverage for symbols Task 5 already produced.

- [ ] **Step 1: Write the test `tests/server_world_action_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <string>

#include "avatar.h"
#include "coordinates.h"
#include "map.h"
#include "mapdata.h"
#include "server_characters.h"
#include "server_world.h"
#include "type_id.h"

static const ter_str_id ter_t_floor( "t_floor" );

TEST_CASE( "apply_move walks the authoritative character on the shared map",
           "[coop][server][action]" )
{
    server_world &world = get_server_world();
    world.characters().clear();

    const tripoint_abs_ms spawn = world.default_spawn();
    world.center_bubble_on( spawn );
    map &here = get_map();
    // Guarantee the two tiles involved are walkable so the move cannot be
    // rejected by terrain.
    here.ter_set( here.get_bub( spawn ), ter_t_floor.id() );
    here.ter_set( here.get_bub( spawn + point_rel_ms( 1, 0 ) ), ter_t_floor.id() );

    server_character *sc = world.attach_client( 11, "MoveTestAlpha" );
    REQUIRE( sc != nullptr );
    REQUIRE( sc->who != nullptr );
    sc->who->move_to( spawn );
    sc->who->set_moves( 1000 );
    REQUIRE( sc->who->pos_abs() == spawn );

    const bool handled = world.apply_move( 11, 1, 0, 0 );
    CHECK( handled );
    CHECK( sc->who->pos_abs() == spawn + point_rel_ms( 1, 0 ) );

    world.characters().clear();
}

TEST_CASE( "apply_move leaves get_avatar bound to the original avatar afterwards",
           "[coop][server][action]" )
{
    server_world &world = get_server_world();
    world.characters().clear();
    avatar &before = get_avatar();

    const tripoint_abs_ms spawn = world.default_spawn();
    world.center_bubble_on( spawn );
    server_character *sc = world.attach_client( 12, "MoveTestBeta" );
    REQUIRE( sc != nullptr );
    sc->who->move_to( spawn );
    sc->who->set_moves( 1000 );

    world.apply_move( 12, 1, 0, 0 );
    CHECK( &get_avatar() == &before );

    world.characters().clear();
}

TEST_CASE( "apply_move on an unknown client is a no-op", "[coop][server][action]" )
{
    server_world &world = get_server_world();
    world.characters().clear();
    CHECK_FALSE( world.apply_move( 4242, 1, 0, 0 ) );
}
```

- [ ] **Step 2: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test
./build-coop/tests/cata_test.exe "[coop][server][action]"
```
Expected: `All tests passed (9 assertions in 3 test cases)`.

- [ ] **Step 3: Commit**
```bash
git add tests/server_world_action_test.cpp
git commit -m "server: test coverage for applying client moves on the shared map

server_world::apply_move recentres the shared reality bubble on the acting
character, rebinds get_avatar()/get_player_character() to it via
swap_avatar, and runs the unmodified avatar_action::move().

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 7: Per-client terrain delta tracker

**Files:**
- Create: `src/server_map_view.h`
- Create: `src/server_map_view.cpp`
- Test: `tests/server_map_view_test.cpp`

**Interfaces:**
- Consumes: `NetMapTile`, `NET_VIEW_RADIUS` (Task 3).
- Produces: `class server_map_view` with `std::vector<NetMapTile> collect_deltas( const map &here, const tripoint_abs_ms &centre, int radius )`, `void reset()`, `size_t cached_tile_count() const`.

- [ ] **Step 1: Write the failing test `tests/server_map_view_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <vector>

#include "coordinates.h"
#include "map.h"
#include "mapdata.h"
#include "net_protocol.h"
#include "server_map_view.h"
#include "server_world.h"
#include "type_id.h"

static const ter_str_id ter_t_floor( "t_floor" );
static const ter_str_id ter_t_dirt( "t_dirt" );

TEST_CASE( "first collect reports the whole window, second reports nothing",
           "[coop][server][mapview]" )
{
    server_world &world = get_server_world();
    const tripoint_abs_ms centre = world.default_spawn();
    world.center_bubble_on( centre );
    map &here = get_map();

    server_map_view view;
    const std::vector<NetMapTile> first = view.collect_deltas( here, centre, 3 );
    CHECK( first.size() == 7 * 7 );
    CHECK( view.cached_tile_count() == 7 * 7 );

    const std::vector<NetMapTile> second = view.collect_deltas( here, centre, 3 );
    CHECK( second.empty() );
}

TEST_CASE( "changing one tile produces exactly one delta", "[coop][server][mapview]" )
{
    server_world &world = get_server_world();
    const tripoint_abs_ms centre = world.default_spawn();
    world.center_bubble_on( centre );
    map &here = get_map();

    const tripoint_abs_ms target = centre + point_rel_ms( 1, 1 );
    here.ter_set( here.get_bub( target ), ter_t_floor.id() );

    server_map_view view;
    view.collect_deltas( here, centre, 3 );
    REQUIRE( view.collect_deltas( here, centre, 3 ).empty() );

    here.ter_set( here.get_bub( target ), ter_t_dirt.id() );
    const std::vector<NetMapTile> delta = view.collect_deltas( here, centre, 3 );
    REQUIRE( delta.size() == 1 );
    CHECK( delta[0].abs_x == target.x() );
    CHECK( delta[0].abs_y == target.y() );
    CHECK( delta[0].abs_z == target.z() );
    CHECK( delta[0].ter_id == static_cast<uint32_t>( ter_t_dirt.id().to_i() ) );
}

TEST_CASE( "reset makes the next collect report the full window again",
           "[coop][server][mapview]" )
{
    server_world &world = get_server_world();
    const tripoint_abs_ms centre = world.default_spawn();
    world.center_bubble_on( centre );
    map &here = get_map();

    server_map_view view;
    view.collect_deltas( here, centre, 2 );
    REQUIRE( view.collect_deltas( here, centre, 2 ).empty() );

    view.reset();
    CHECK( view.cached_tile_count() == 0 );
    CHECK( view.collect_deltas( here, centre, 2 ).size() == 5 * 5 );
}
```

- [ ] **Step 2: Run to confirm failure.**
```bash
cmake --build build-coop --target cata_test
```
Expected: `server_map_view.h: No such file or directory`.

- [ ] **Step 3: Create `src/server_map_view.h`** with exactly this content:
```cpp
#pragma once
#ifndef CATA_SRC_SERVER_MAP_VIEW_H
#define CATA_SRC_SERVER_MAP_VIEW_H

#include <cstdint>
#include <map>
#include <vector>

#include "coordinates.h"
#include "net_protocol.h"

class map;

// Tracks what terrain one client has already been told about, so the server can
// emit MAP_DELTA packets containing only what actually changed inside that
// client's view window.
class server_map_view
{
    public:
        // Walks the (2*radius+1)^2 square centred on `centre` and returns every
        // tile whose terrain differs from what this view last reported.
        // Tiles outside the reality bubble are skipped.
        std::vector<NetMapTile> collect_deltas( const map &here, const tripoint_abs_ms &centre,
                                                int radius );
        // Forget everything: the next collect_deltas() reports the full window.
        void reset();
        size_t cached_tile_count() const;

    private:
        std::map<tripoint_abs_ms, uint32_t> known_;
};

#endif // CATA_SRC_SERVER_MAP_VIEW_H
```

- [ ] **Step 4: Create `src/server_map_view.cpp`** with exactly this content:
```cpp
#include "server_map_view.h"

#include <cstdint>
#include <vector>

#include "map.h"
#include "point.h"
#include "type_id.h"

std::vector<NetMapTile> server_map_view::collect_deltas( const map &here,
        const tripoint_abs_ms &centre, int radius )
{
    std::vector<NetMapTile> out;
    for( int dy = -radius; dy <= radius; ++dy ) {
        for( int dx = -radius; dx <= radius; ++dx ) {
            const tripoint_abs_ms abs = centre + point_rel_ms( dx, dy );
            if( !here.inbounds( abs ) ) {
                continue;
            }
            const uint32_t current =
                static_cast<uint32_t>( here.ter( here.get_bub( abs ) ).to_i() );
            const auto it = known_.find( abs );
            if( it != known_.end() && it->second == current ) {
                continue;
            }
            known_[abs] = current;
            NetMapTile tile{};
            tile.abs_x = abs.x();
            tile.abs_y = abs.y();
            tile.abs_z = abs.z();
            tile.ter_id = current;
            out.push_back( tile );
        }
    }
    return out;
}

void server_map_view::reset()
{
    known_.clear();
}

size_t server_map_view::cached_tile_count() const
{
    return known_.size();
}
```

- [ ] **Step 5: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test
./build-coop/tests/cata_test.exe "[coop][server][mapview]"
```
Expected: `All tests passed (12 assertions in 3 test cases)`.

- [ ] **Step 6: Commit**
```bash
git add src/server_map_view.h src/server_map_view.cpp tests/server_map_view_test.cpp
git commit -m "server: per-client terrain delta tracker

server_map_view diffs the terrain window around a client's character against
what that client was last told, producing the payload for MAP_DELTA.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 8: Packet encoders (`server_net_encode`)

**Files:**
- Create: `src/server_net_encode.h`
- Create: `src/server_net_encode.cpp`
- Test: `tests/server_net_encode_test.cpp`

**Interfaces:**
- Consumes: `NetWorldSnapshot`, `NetMapDelta`, `NetEntityUpdate`, `NetMapTile`, `NetEntityRecord`, `net_map_delta_size`, `net_entity_update_size` (Task 3).
- Produces:
  - `int32_t server_net_encode::terrain_table_hash()`
  - `void server_net_encode::fill_world_snapshot( NetWorldSnapshot &out, uint32_t sequence, uint32_t player_id, const std::string &world_name, const tripoint_abs_ms &spawn, uint32_t initial_tile_count )`
  - `size_t server_net_encode::fill_map_delta( NetMapDelta &out, uint32_t sequence, uint32_t player_id, const std::vector<NetMapTile> &tiles, size_t first )`
  - `size_t server_net_encode::fill_entity_update( NetEntityUpdate &out, uint32_t sequence, uint32_t player_id, const std::vector<NetEntityRecord> &entities, size_t first )`

`terrain_table_hash()` lives in `cataclysm-common`, so both the server and the client call the exact same function.

- [ ] **Step 1: Write the failing test `tests/server_net_encode_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#include <cstring>
#include <string>
#include <vector>

#include "coordinates.h"
#include "mapdata.h"
#include "net_protocol.h"
#include "server_net_encode.h"

TEST_CASE( "terrain table hash is stable within a process", "[coop][net][encode]" )
{
    const int32_t a = server_net_encode::terrain_table_hash();
    const int32_t b = server_net_encode::terrain_table_hash();
    CHECK( a == b );
    CHECK( ter_t::count() > 1 );
}

TEST_CASE( "world snapshot carries identity, spawn and terrain table",
           "[coop][net][encode]" )
{
    NetWorldSnapshot snap{};
    server_net_encode::fill_world_snapshot( snap, 5, 3, "CoopWorld",
                                            tripoint_abs_ms( 10, 20, -1 ), 2401 );
    CHECK( snap.header.type == NetMsgType::WORLD_SNAPSHOT );
    CHECK( snap.header.sequence == 5 );
    CHECK( snap.player_id == 3 );
    CHECK( std::string( snap.world_name ) == std::string( "CoopWorld" ) );
    CHECK( snap.ter_type_count == static_cast<uint32_t>( ter_t::count() ) );
    CHECK( snap.ter_table_hash == server_net_encode::terrain_table_hash() );
    CHECK( snap.spawn_abs_x == 10 );
    CHECK( snap.spawn_abs_y == 20 );
    CHECK( snap.spawn_abs_z == -1 );
    CHECK( snap.initial_tile_count == 2401 );
}

TEST_CASE( "map delta packs at most NET_MAP_DELTA_MAX_TILES per packet",
           "[coop][net][encode]" )
{
    std::vector<NetMapTile> tiles;
    for( int i = 0; i < 600; ++i ) {
        NetMapTile t{};
        t.abs_x = i;
        t.abs_y = 0;
        t.abs_z = 0;
        t.ter_id = static_cast<uint32_t>( i );
        tiles.push_back( t );
    }

    NetMapDelta pkt{};
    size_t next = server_net_encode::fill_map_delta( pkt, 1, 42, tiles, 0 );
    CHECK( pkt.header.type == NetMsgType::MAP_DELTA );
    CHECK( pkt.player_id == 42 );
    CHECK( pkt.tile_count == NET_MAP_DELTA_MAX_TILES );
    CHECK( next == NET_MAP_DELTA_MAX_TILES );
    CHECK( pkt.tiles[0].abs_x == 0 );
    CHECK( pkt.tiles[255].abs_x == 255 );
    CHECK( net_map_delta_size( pkt.tile_count ) == sizeof( NetMapDelta ) );

    next = server_net_encode::fill_map_delta( pkt, 2, 42, tiles, next );
    CHECK( pkt.tile_count == NET_MAP_DELTA_MAX_TILES );
    CHECK( next == 512 );

    next = server_net_encode::fill_map_delta( pkt, 3, 42, tiles, next );
    CHECK( pkt.tile_count == 88 );
    CHECK( next == 600 );
    CHECK( pkt.tiles[87].abs_x == 599 );
}

TEST_CASE( "entity update packs records and truncates names",
           "[coop][net][encode]" )
{
    std::vector<NetEntityRecord> entities;
    NetEntityRecord rec{};
    rec.entity_id = 9;
    std::strncpy( rec.name, "Alpha", 31 );
    rec.abs_x = 1;
    rec.abs_y = 2;
    rec.abs_z = 3;
    rec.hp = 40;
    rec.hp_max = 60;
    rec.is_alive = 1;
    rec.kind = 0;
    entities.push_back( rec );

    NetEntityUpdate pkt{};
    const size_t next = server_net_encode::fill_entity_update( pkt, 8, 42, entities, 0 );
    CHECK( pkt.header.type == NetMsgType::ENTITY_UPDATE );
    CHECK( pkt.header.sequence == 8 );
    CHECK( pkt.player_id == 42 );
    CHECK( pkt.entity_count == 1 );
    CHECK( next == 1 );
    CHECK( std::string( pkt.entities[0].name ) == std::string( "Alpha" ) );
    CHECK( pkt.entities[0].hp_max == 60 );
    CHECK( net_entity_update_size( pkt.entity_count ) ==
           offsetof( NetEntityUpdate, entities ) + sizeof( NetEntityRecord ) );
}
```

- [ ] **Step 2: Run to confirm failure.**
```bash
cmake --build build-coop --target cata_test
```
Expected: `server_net_encode.h: No such file or directory`.

- [ ] **Step 3: Create `src/server_net_encode.h`** with exactly this content:
```cpp
#pragma once
#ifndef CATA_SRC_SERVER_NET_ENCODE_H
#define CATA_SRC_SERVER_NET_ENCODE_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "coords_fwd.h"
#include "net_protocol.h"

// Pure packet builders shared by the dedicated server and, for the terrain
// table hash, by the client that has to validate it.
namespace server_net_encode
{

// djb2 over every terrain string id in int_id order. MAP_DELTA sends numeric
// terrain ids, which are only meaningful if both sides loaded the same JSON in
// the same order; the client compares this hash before trusting any delta.
int32_t terrain_table_hash();

void fill_world_snapshot( NetWorldSnapshot &out, uint32_t sequence, uint32_t player_id,
                          const std::string &world_name, const tripoint_abs_ms &spawn,
                          uint32_t initial_tile_count );

// Packs tiles[first .. ] into `out`, at most NET_MAP_DELTA_MAX_TILES of them.
// Returns the index of the first tile NOT packed; caller loops until it equals
// tiles.size() and sends net_map_delta_size( out.tile_count ) bytes each time.
size_t fill_map_delta( NetMapDelta &out, uint32_t sequence, uint32_t player_id,
                       const std::vector<NetMapTile> &tiles, size_t first );

// Same contract as fill_map_delta, with NET_ENTITY_UPDATE_MAX and
// net_entity_update_size().
size_t fill_entity_update( NetEntityUpdate &out, uint32_t sequence, uint32_t player_id,
                           const std::vector<NetEntityRecord> &entities, size_t first );

} // namespace server_net_encode

#endif // CATA_SRC_SERVER_NET_ENCODE_H
```

- [ ] **Step 4: Create `src/server_net_encode.cpp`** with exactly this content:
```cpp
#include "server_net_encode.h"

#include <cstring>
#include <string>
#include <vector>

#include "calendar.h"
#include "coordinates.h"
#include "mapdata.h"
#include "rng.h"
#include "type_id.h"

int32_t server_net_encode::terrain_table_hash()
{
    std::string all;
    const size_t total = ter_t::count();
    for( size_t i = 0; i < total; ++i ) {
        all += ter_id( static_cast<int>( i ) ).id().str();
        all += '|';
    }
    return static_cast<int32_t>(
               djb2_hash( reinterpret_cast<const unsigned char *>( all.c_str() ) ) );
}

void server_net_encode::fill_world_snapshot( NetWorldSnapshot &out, uint32_t sequence,
        uint32_t player_id, const std::string &world_name, const tripoint_abs_ms &spawn,
        uint32_t initial_tile_count )
{
    out = NetWorldSnapshot{};
    out.header.type = NetMsgType::WORLD_SNAPSHOT;
    out.header.sequence = sequence;
    out.player_id = player_id;
    std::strncpy( out.world_name, world_name.c_str(), 63 );
    out.ter_type_count = static_cast<uint32_t>( ter_t::count() );
    out.ter_table_hash = terrain_table_hash();
    out.spawn_abs_x = spawn.x();
    out.spawn_abs_y = spawn.y();
    out.spawn_abs_z = spawn.z();
    out.calendar_turn = static_cast<uint32_t>( to_turn<int>( calendar::turn ) );
    out.initial_tile_count = initial_tile_count;
}

size_t server_net_encode::fill_map_delta( NetMapDelta &out, uint32_t sequence,
        uint32_t player_id, const std::vector<NetMapTile> &tiles, size_t first )
{
    out.header.type = NetMsgType::MAP_DELTA;
    out.header.sequence = sequence;
    out.player_id = player_id;
    uint16_t packed = 0;
    while( first < tiles.size() && packed < NET_MAP_DELTA_MAX_TILES ) {
        out.tiles[packed] = tiles[first];
        ++packed;
        ++first;
    }
    out.tile_count = packed;
    return first;
}

size_t server_net_encode::fill_entity_update( NetEntityUpdate &out, uint32_t sequence,
        uint32_t player_id, const std::vector<NetEntityRecord> &entities, size_t first )
{
    out.header.type = NetMsgType::ENTITY_UPDATE;
    out.header.sequence = sequence;
    out.player_id = player_id;
    uint16_t packed = 0;
    while( first < entities.size() && packed < NET_ENTITY_UPDATE_MAX ) {
        out.entities[packed] = entities[first];
        ++packed;
        ++first;
    }
    out.entity_count = packed;
    return first;
}
```

- [ ] **Step 5: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test
./build-coop/tests/cata_test.exe "[coop][net][encode]"
```
Expected: `All tests passed (28 assertions in 4 test cases)`.

- [ ] **Step 6: Commit**
```bash
git add src/server_net_encode.h src/server_net_encode.cpp tests/server_net_encode_test.cpp
git commit -m "net: packet builders for snapshot/map delta/entity update

Includes a terrain table hash so the client can refuse numeric terrain ids
coming from a server that loaded a different JSON set.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 9: `NetServer::on_authenticated` hook

**Files:**
- Modify: `src/net_server.h:20-55`
- Modify: `src/net_server.cpp:98-117`
- Modify: `src/server_main.cpp` (register the hook, print a line)

**Interfaces:**
- Consumes: nothing.
- Produces: `using AuthCb = std::function<void( const NetClientInfo & )>;` and `void NetServer::on_authenticated( AuthCb cb )`, fired **after** `HANDSHAKE_ACK` has been queued, so anything the callback sends on the reliable channel arrives after the ack.

- [ ] **Step 1: Add the callback to `src/net_server.h`.** Add to the `public:` typedef block, after `using MessageCb = ...;`:
```cpp
    using AuthCb       = std::function<void( const NetClientInfo & )>;
```
Add after `void on_message( MessageCb cb ) { on_message_ = std::move( cb ); }`:
```cpp
    // Fired right after HANDSHAKE_ACK has been queued for a client, so anything
    // sent from the callback on the reliable channel is ordered after the ack.
    void on_authenticated( AuthCb cb ) { on_authenticated_ = std::move( cb ); }
```
Add to the private member list, after `    MessageCb    on_message_;`:
```cpp
    AuthCb       on_authenticated_;
```

- [ ] **Step 2: Fire it in `src/net_server.cpp`.** In the `HANDSHAKE` branch of `handle_event`, replace the two lines
```cpp
                    send_to( cid, &ack, sizeof( ack ), true );
                    printf( "[server] Client %u authenticated as '%.32s'\n",
                            cid, hs->player_name );
```
with
```cpp
                    send_to( cid, &ack, sizeof( ack ), true );
                    printf( "[server] Client %u authenticated as '%.32s'\n",
                            cid, hs->player_name );
                    if( on_authenticated_ && it != clients_.end() ) {
                        on_authenticated_( *it );
                    }
```

- [ ] **Step 3: Register a placeholder hook in `src/server_main.cpp`,** immediately after the existing `server.on_disconnect( ... );` block:
```cpp
    server.on_authenticated( []( const NetClientInfo &c ) {
        printf( "[event] Client %u authenticated as '%.32s'\n", c.id, c.player_name );
    } );
```

- [ ] **Step 4: Verify manually with two processes.** Terminal A:
```bash
./build-coop/src/cataclysm-server.exe --port 7777 --world CoopWorld
```
Terminal B:
```bash
./build-coop/src/cataclysm.exe --connect 127.0.0.1:7777 --name Alpha
```
(start a game from the main menu so `CoopSession::tick()` runs). Expected in terminal A, in this order: `[server] Client 1 connected from 127.0.0.1`, `[event] New player slot 1 from 127.0.0.1  (total: waiting for handshake)`, `[server] Client 1 authenticated as 'Alpha'`, `[event] Client 1 authenticated as 'Alpha'`. Quit the client; expected `[server] Client 1 disconnected` and `[event] Player 1 left the game`.

- [ ] **Step 5: Commit**
```bash
git add src/net_server.h src/net_server.cpp src/server_main.cpp
git commit -m "net: add NetServer::on_authenticated hook

Fires after HANDSHAKE_ACK is queued so world-level code can bind the client
to its authoritative character and push a WORLD_SNAPSHOT in ack order.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 10: Server wiring — snapshot on auth, actions in, deltas out

**Files:**
- Modify: `src/server_main.cpp` (the callback bodies and the main loop)

**Interfaces:**
- Consumes: `server_world::attach_client/detach_client/apply_move/characters/default_spawn/world_name` (Tasks 5-6), `server_map_view::collect_deltas/reset` (Task 7), `server_net_encode::fill_*` (Task 8), `NetServer::on_authenticated` (Task 9).
- Produces: a running authoritative loop. No new headers.

- [ ] **Step 1: Add the includes and per-client view state to `src/server_main.cpp`.** Add after the existing `#include "server_world.h"`:
```cpp
#include "avatar.h"
#include "coordinates.h"
#include "server_characters.h"
#include "server_map_view.h"
#include "server_net_encode.h"
#include <map>
#include <memory>
#include <vector>
```
and add above `int main(...)`:
```cpp
struct server_client_state {
    server_map_view view;
    uint32_t        sequence = 0;
    uint16_t        last_entity_count = 0;
    bool            snapshot_sent = false;
};

static std::map<uint32_t, server_client_state> g_client_state;

// Streams `tiles` to one client as consecutive MAP_DELTA packets on the
// reliable channel.
static void send_map_deltas( NetServer &server, uint32_t client_id,
                             server_client_state &state,
                             const std::vector<NetMapTile> &tiles ) {
    size_t next = 0;
    NetMapDelta pkt{};
    while( next < tiles.size() ) {
        next = server_net_encode::fill_map_delta( pkt, ++state.sequence, client_id, tiles, next );
        server.send_to( client_id, &pkt, net_map_delta_size( pkt.tile_count ), true );
    }
}

// Builds one record per authoritative character currently in the world.
static std::vector<NetEntityRecord> collect_entity_records() {
    std::vector<NetEntityRecord> out;
    for( const std::unique_ptr<server_character> &sc : get_server_world().characters().all() ) {
        if( !sc->who ) {
            continue;
        }
        const tripoint_abs_ms pos = sc->who->pos_abs();
        NetEntityRecord rec{};
        rec.entity_id = sc->client_id;
        std::strncpy( rec.name, sc->player_name.c_str(), 31 );
        rec.abs_x = pos.x();
        rec.abs_y = pos.y();
        rec.abs_z = pos.z();
        rec.hp = sc->who->get_hp();
        rec.hp_max = sc->who->get_hp_max();
        rec.is_alive = sc->who->is_dead_state() ? 0 : 1;
        rec.kind = 0;
        out.push_back( rec );
    }
    return out;
}
```

- [ ] **Step 2: Replace the `on_authenticated` callback** registered in Task 9 with:
```cpp
    server.on_authenticated( [&server]( const NetClientInfo &c ) {
        const std::string name( c.player_name,
                                strnlen( c.player_name, sizeof( c.player_name ) ) );
        server_world &world = get_server_world();
        server_character *sc = world.attach_client( c.id, name );
        if( sc == nullptr || sc->who == nullptr ) {
            fprintf( stderr, "[server] Could not attach client %u ('%s')\n", c.id, name.c_str() );
            return;
        }
        const tripoint_abs_ms pos = sc->who->pos_abs();
        world.center_bubble_on( pos );

        server_client_state &state = g_client_state[c.id];
        state.view.reset();
        const std::vector<NetMapTile> tiles =
            state.view.collect_deltas( get_map(), pos, NET_VIEW_RADIUS );

        NetWorldSnapshot snap{};
        server_net_encode::fill_world_snapshot( snap, ++state.sequence, c.id,
                                                world.world_name(), pos,
                                                static_cast<uint32_t>( tiles.size() ) );
        server.send_to( c.id, &snap, sizeof( snap ), true );
        send_map_deltas( server, c.id, state, tiles );
        state.snapshot_sent = true;
        printf( "[server] Client %u ('%s') controls character at %d,%d,%d — snapshot %zu tiles\n",
                c.id, name.c_str(), pos.x(), pos.y(), pos.z(), tiles.size() );
    } );
```
(add `#include <cstring>` and `#include <string>` to the include block if not already present).

- [ ] **Step 3: Replace the `on_disconnect` callback** with:
```cpp
    server.on_disconnect( []( uint32_t id ) {
        get_server_world().detach_client( id );
        g_client_state.erase( id );
        printf( "[event] Player %u left the game (character paused in the world)\n", id );
    } );
```

- [ ] **Step 4: Replace the `on_message` callback** with:
```cpp
    server.on_message( [&server]( uint32_t id, const uint8_t *data, size_t len ) {
        if( len < sizeof( NetHeader ) ) {
            return;
        }
        const auto *hdr = reinterpret_cast<const NetHeader *>( data );
        if( hdr->type == NetMsgType::PLAYER_STATE && len >= sizeof( NetPlayerState ) ) {
            // Legacy Phase 2 relay: still supported, still unreliable.
            server.broadcast_except( id, data, len, false );
            return;
        }
        if( hdr->type == NetMsgType::PLAYER_ACTION && len >= sizeof( NetPlayerAction ) ) {
            const auto *act = reinterpret_cast<const NetPlayerAction *>( data );
            if( act->action != NetActionType::MOVE ) {
                return;
            }
            const bool handled = get_server_world().apply_move( id, act->dx, act->dy, act->dz );
            printf( "[server] Client %u action MOVE(%d,%d,%d) -> %s\n", id,
                    static_cast<int>( act->dx ), static_cast<int>( act->dy ),
                    static_cast<int>( act->dz ), handled ? "applied" : "rejected" );
        }
    } );
```

- [ ] **Step 5: Replace the main loop** (`while( g_running ) { server.poll( 10 ); std::this_thread::sleep_for( 5ms ); }`) with:
```cpp
    using namespace std::chrono_literals;
    while( g_running ) {
        server.poll( 10 );

        server_world &world = get_server_world();
        const std::vector<NetEntityRecord> entities = collect_entity_records();
        for( const std::unique_ptr<server_character> &sc : world.characters().all() ) {
            if( !sc->online || !sc->who ) {
                continue;
            }
            auto state_it = g_client_state.find( sc->client_id );
            if( state_it == g_client_state.end() || !state_it->second.snapshot_sent ) {
                continue;
            }
            server_client_state &state = state_it->second;

            const tripoint_abs_ms pos = sc->who->pos_abs();
            world.center_bubble_on( pos );
            const std::vector<NetMapTile> tiles =
                state.view.collect_deltas( get_map(), pos, NET_VIEW_RADIUS );
            if( !tiles.empty() ) {
                send_map_deltas( server, sc->client_id, state, tiles );
            }

            // Reliable only when an entity appeared or disappeared.
            const bool roster_changed =
                state.last_entity_count != static_cast<uint16_t>( entities.size() );
            size_t next = 0;
            NetEntityUpdate upd{};
            do {
                next = server_net_encode::fill_entity_update( upd, ++state.sequence,
                        sc->client_id, entities, next );
                server.send_to( sc->client_id, &upd,
                                net_entity_update_size( upd.entity_count ), roster_changed );
            } while( next < entities.size() );
            state.last_entity_count = static_cast<uint16_t>( entities.size() );
        }

        std::this_thread::sleep_for( 5ms );
    }
```

- [ ] **Step 6: Build and verify the server side end to end.**
```bash
cmake --build build-coop --target cataclysm-server cataclysm
./build-coop/src/cataclysm-server.exe --port 7777 --world CoopWorld
```
In a second terminal run `./build-coop/src/cataclysm.exe --connect 127.0.0.1:7777 --name Alpha` and start a game. Expected in the server terminal: `[server] Client 1 ('Alpha') controls character at 2160,2160,0 — snapshot 2401 tiles`. The client cannot render this yet (Tasks 11-13); this step only proves the server side emits the snapshot without crashing.

- [ ] **Step 7: Commit**
```bash
git add src/server_main.cpp
git commit -m "server: wire snapshot/action/delta loop on the shared world

on_authenticated binds a client to its authoritative character and streams
WORLD_SNAPSHOT + the initial MAP_DELTA burst. PLAYER_ACTION MOVE is applied
on the real map, and each tick emits per-client terrain deltas plus an
ENTITY_UPDATE (reliable only when the entity roster changes).

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 11: Client applies server terrain and entities

**Files:**
- Modify: `src/net_coop.h`
- Modify: `src/net_coop.cpp`
- Test: `tests/coop_remote_apply_test.cpp`

**Interfaces:**
- Consumes: `NetMapTile`, `NetMapDelta`, `NetWorldSnapshot`, `NetEntityUpdate` (Task 3), `server_net_encode::terrain_table_hash()` (Task 8).
- Produces:
  - free functions `int coop_apply_map_tiles( map &here, const NetMapTile *tiles, uint16_t count )` and `bool coop_terrain_tables_match( const NetWorldSnapshot &snap )`
  - `CoopSession::is_remote_world() const`, `CoopSession::send_move_action( int dx, int dy, int dz )`, and internal handling of the three server-to-client messages in `CoopSession::on_message`.

- [ ] **Step 1: Write the failing test `tests/coop_remote_apply_test.cpp`** with exactly this content:
```cpp
#include "cata_catch.h"

#if defined(NET_ENABLED)

#include <cstring>
#include <vector>

#include "coordinates.h"
#include "map.h"
#include "mapdata.h"
#include "net_coop.h"
#include "net_protocol.h"
#include "server_net_encode.h"
#include "server_world.h"
#include "type_id.h"

static const ter_str_id ter_t_floor( "t_floor" );
static const ter_str_id ter_t_dirt( "t_dirt" );

TEST_CASE( "client writes server terrain into its local render cache",
           "[coop][client]" )
{
    server_world &world = get_server_world();
    const tripoint_abs_ms centre = world.default_spawn();
    world.center_bubble_on( centre );
    map &here = get_map();

    const tripoint_abs_ms target = centre + point_rel_ms( 2, 2 );
    here.ter_set( here.get_bub( target ), ter_t_floor.id() );
    REQUIRE( here.ter( here.get_bub( target ) ) == ter_t_floor.id() );

    NetMapTile tile{};
    tile.abs_x = target.x();
    tile.abs_y = target.y();
    tile.abs_z = target.z();
    tile.ter_id = static_cast<uint32_t>( ter_t_dirt.id().to_i() );

    const int written = coop_apply_map_tiles( here, &tile, 1 );
    CHECK( written == 1 );
    CHECK( here.ter( here.get_bub( target ) ) == ter_t_dirt.id() );
}

TEST_CASE( "tiles outside the local reality bubble are skipped, not crashed on",
           "[coop][client]" )
{
    server_world &world = get_server_world();
    const tripoint_abs_ms centre = world.default_spawn();
    world.center_bubble_on( centre );
    map &here = get_map();

    NetMapTile tile{};
    tile.abs_x = centre.x() + 100000;
    tile.abs_y = centre.y();
    tile.abs_z = centre.z();
    tile.ter_id = static_cast<uint32_t>( ter_t_dirt.id().to_i() );

    CHECK( coop_apply_map_tiles( here, &tile, 1 ) == 0 );
}

TEST_CASE( "terrain table mismatch is detected", "[coop][client]" )
{
    NetWorldSnapshot snap{};
    server_net_encode::fill_world_snapshot( snap, 1, 1, "CoopWorld",
                                            tripoint_abs_ms( 0, 0, 0 ), 0 );
    CHECK( coop_terrain_tables_match( snap ) );

    snap.ter_table_hash += 1;
    CHECK_FALSE( coop_terrain_tables_match( snap ) );

    server_net_encode::fill_world_snapshot( snap, 1, 1, "CoopWorld",
                                            tripoint_abs_ms( 0, 0, 0 ), 0 );
    snap.ter_type_count += 1;
    CHECK_FALSE( coop_terrain_tables_match( snap ) );
}

#endif // NET_ENABLED
```

- [ ] **Step 2: Run to confirm failure.**
```bash
cmake --build build-coop --target cata_test
```
Expected: `'coop_apply_map_tiles' was not declared in this scope`.

- [ ] **Step 3: Extend `src/net_coop.h`.** Add `class map;` next to the existing `class NetClient;` forward declaration. Add after the `CoopRemotePlayer` struct:
```cpp
// Writes server-authoritative terrain into the client's local map, which in
// multiplayer is nothing but a render cache. Tiles outside the local reality
// bubble are skipped. Returns how many tiles were actually written.
int coop_apply_map_tiles( map &here, const NetMapTile *tiles, uint16_t count );

// MAP_DELTA carries numeric terrain ids, which only mean the same thing on both
// sides if both loaded the same JSON in the same order.
bool coop_terrain_tables_match( const NetWorldSnapshot &snap );
```
Add to the `public:` section of `CoopSession`, after `bool is_configured() const { ... }`:
```cpp
    // True once a WORLD_SNAPSHOT has been accepted: the local map is a render
    // cache of the server's world and local simulation must not drive it.
    bool is_remote_world() const { return remote_world_; }

    // Sends one relative step to the server. Returns false when not connected.
    bool send_move_action( int dx, int dy, int dz );
```
Add to the `private:` section, after `void register_draw_callback();`:
```cpp
    void apply_world_snapshot( const NetWorldSnapshot &snap );
    void apply_map_delta( const NetMapDelta &delta );
    void apply_entity_update( const NetEntityUpdate &upd );

    bool     remote_world_        = false;
    uint32_t snapshot_tiles_want_ = 0;
    uint32_t snapshot_tiles_got_  = 0;
    int32_t  spawn_abs_[3]        = {0, 0, 0};
    uint32_t server_calendar_turn_ = 0;
    char     server_world_name_[64] = {};
```

- [ ] **Step 4: Implement in `src/net_coop.cpp`.** Add these includes to the existing block: `#include "mapdata.h"`, `#include "server_net_encode.h"`, `#include "type_id.h"`. Then add the two free functions right after the `SYNC_INTERVAL` constant:
```cpp
int coop_apply_map_tiles( map &here, const NetMapTile *tiles, uint16_t count )
{
    int written = 0;
    for( uint16_t i = 0; i < count; ++i ) {
        const tripoint_abs_ms abs( tiles[i].abs_x, tiles[i].abs_y, tiles[i].abs_z );
        if( !here.inbounds( abs ) ) {
            continue;
        }
        here.ter_set( here.get_bub( abs ), ter_id( static_cast<int>( tiles[i].ter_id ) ) );
        ++written;
    }
    return written;
}

bool coop_terrain_tables_match( const NetWorldSnapshot &snap )
{
    return snap.ter_type_count == static_cast<uint32_t>( ter_t::count() ) &&
           snap.ter_table_hash == server_net_encode::terrain_table_hash();
}
```
Add `send_move_action` and the three apply methods:
```cpp
bool CoopSession::send_move_action( int dx, int dy, int dz )
{
    if( !client_ || !client_->is_connected() ) {
        return false;
    }
    NetPlayerAction act{};
    act.header.type = NetMsgType::PLAYER_ACTION;
    act.header.sequence = ++tick_count_;
    act.player_id = client_->player_id();
    act.action = NetActionType::MOVE;
    act.dx = static_cast<int8_t>( dx );
    act.dy = static_cast<int8_t>( dy );
    act.dz = static_cast<int8_t>( dz );
    client_->send_raw_public( &act, sizeof( act ), true );
    return true;
}

void CoopSession::apply_world_snapshot( const NetWorldSnapshot &snap )
{
    if( !coop_terrain_tables_match( snap ) ) {
        fprintf( stderr,
                 "[coop] Terrain tables differ from the server (server %u types hash %d, "
                 "local %zu types hash %d). Refusing shared-world mode.\n",
                 snap.ter_type_count, snap.ter_table_hash, ter_t::count(),
                 server_net_encode::terrain_table_hash() );
        remote_world_ = false;
        return;
    }
    std::memcpy( server_world_name_, snap.world_name, sizeof( server_world_name_ ) );
    server_world_name_[sizeof( server_world_name_ ) - 1] = '\0';
    spawn_abs_[0] = snap.spawn_abs_x;
    spawn_abs_[1] = snap.spawn_abs_y;
    spawn_abs_[2] = snap.spawn_abs_z;
    server_calendar_turn_ = snap.calendar_turn;
    snapshot_tiles_want_ = snap.initial_tile_count;
    snapshot_tiles_got_ = 0;
    remote_world_ = true;
    printf( "[coop] World snapshot: world='%s' spawn=%d,%d,%d turn=%u tiles=%u\n",
            server_world_name_, spawn_abs_[0], spawn_abs_[1], spawn_abs_[2],
            server_calendar_turn_, snapshot_tiles_want_ );
}

void CoopSession::apply_map_delta( const NetMapDelta &delta )
{
    if( !g ) {
        return;
    }
    const int written = coop_apply_map_tiles( get_map(), delta.tiles, delta.tile_count );
    if( snapshot_tiles_got_ < snapshot_tiles_want_ ) {
        snapshot_tiles_got_ += delta.tile_count;
    }
    ( void )written;
}

void CoopSession::apply_entity_update( const NetEntityUpdate &upd )
{
    remote_players_.clear();
    for( uint16_t i = 0; i < upd.entity_count; ++i ) {
        const NetEntityRecord &rec = upd.entities[i];
        if( client_ && rec.entity_id == client_->player_id() ) {
            // This is us: the server owns our position, so follow it.
            if( g ) {
                get_avatar().move_to( tripoint_abs_ms( rec.abs_x, rec.abs_y, rec.abs_z ) );
            }
            continue;
        }
        CoopRemotePlayer rp;
        rp.id = rec.entity_id;
        std::memcpy( rp.name, rec.name, 32 );
        rp.abs_x = rec.abs_x;
        rp.abs_y = rec.abs_y;
        rp.abs_z = rec.abs_z;
        rp.hp = rec.hp;
        rp.hp_max = rec.hp_max;
        rp.alive = rec.is_alive != 0;
        remote_players_.push_back( rp );
    }
}
```
Finally, in `CoopSession::on_message`, add these branches after the existing `PLAYER_STATE` branch:
```cpp
    if( hdr->type == NetMsgType::WORLD_SNAPSHOT && len >= sizeof( NetWorldSnapshot ) ) {
        apply_world_snapshot( *reinterpret_cast<const NetWorldSnapshot *>( data ) );
    } else if( hdr->type == NetMsgType::MAP_DELTA && len >= net_map_delta_size( 0 ) ) {
        const auto *delta = reinterpret_cast<const NetMapDelta *>( data );
        if( len >= net_map_delta_size( delta->tile_count ) ) {
            apply_map_delta( *delta );
        }
    } else if( hdr->type == NetMsgType::ENTITY_UPDATE && len >= net_entity_update_size( 0 ) ) {
        const auto *upd = reinterpret_cast<const NetEntityUpdate *>( data );
        if( len >= net_entity_update_size( upd->entity_count ) ) {
            apply_entity_update( *upd );
        }
    }
```

- [ ] **Step 5: Run the tests to verify they pass.**
```bash
cmake --build build-coop --target cata_test cataclysm cataclysm-server
./build-coop/tests/cata_test.exe "[coop][client]"
```
Expected: `All tests passed (7 assertions in 3 test cases)`.

- [ ] **Step 6: Commit**
```bash
git add src/net_coop.h src/net_coop.cpp tests/coop_remote_apply_test.cpp
git commit -m "client: consume WORLD_SNAPSHOT/MAP_DELTA/ENTITY_UPDATE

The local map becomes a render cache written from server deltas. Numeric
terrain ids are only trusted after the terrain table hash matches.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 12: Client sends movement instead of simulating it

**Files:**
- Modify: `src/handle_action.cpp:2409-2420` (the `ACTION_MOVE_*` case in `game::do_regular_action`, declared at `src/handle_action.cpp:2309`)

**Interfaces:**
- Consumes: `CoopSession::is_remote_world()`, `CoopSession::send_move_action()` (Task 11), `get_delta_from_movement_action` (already used at `src/handle_action.cpp:2427`).
- Produces: no new symbols. Single-player behaviour is unchanged because the new branch is compiled only under `NET_ENABLED` and taken only when `is_remote_world()` is true, which requires an accepted `WORLD_SNAPSHOT`.

- [ ] **Step 1: Add the include guard block to `src/handle_action.cpp`,** next to the other includes at the top of the file:
```cpp
#if defined(NET_ENABLED)
#include "net_coop.h"
#endif
```

- [ ] **Step 2: Intercept the movement case.** In `game::do_regular_action`, immediately after the eight `case ACTION_MOVE_*:` labels at `src/handle_action.cpp:2409-2417` and **before** the existing `if( player_character.maybe_get_value( "remote_controlling" ) && ...` line, insert:
```cpp
#if defined(NET_ENABLED)
            if( CoopSession::instance().is_remote_world() ) {
                // Shared-world mode: the server owns the map and our character.
                // Ship the intent and let ENTITY_UPDATE move us.
                const point_rel_ms coop_delta =
                    get_delta_from_movement_action( act, iso_rotate::yes );
                CoopSession::instance().send_move_action( coop_delta.x(), coop_delta.y(), 0 );
                break;
            }
#endif
```

- [ ] **Step 3: Build all three targets and confirm no new warnings.**
```bash
cmake --build build-coop --target cataclysm cataclysm-server cata_test 2>&1 | tee build-coop-task12.log
cmake --build build-coop-tiles --target cataclysm-tiles 2>&1 | tee build-tiles-task12.log
grep -c warning: build-coop-task12.log build-tiles-task12.log
```
Expected: counts not higher than the Task 1 Step 7 baselines.

- [ ] **Step 4: Verify the single-player path is untouched.**
```bash
./build-coop/src/cataclysm.exe
```
Start a new game from the main menu with no `--connect`, walk in all eight directions, open a door, and quit. Expected: identical behaviour to before this plan; `CoopSession::instance().is_remote_world()` is false because `configure()` was never called, so the new branch is never taken. This is spec test case 5.

- [ ] **Step 5: Commit**
```bash
git add src/handle_action.cpp
git commit -m "client: send movement as PLAYER_ACTION in shared-world mode

Single localized branch in game::do_regular_action, compiled only under
NET_ENABLED and taken only after a WORLD_SNAPSHOT was accepted, so the
single-player code path is bit-for-bit unchanged.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 13: Client stops generating its own world in multiplayer

**Files:**
- Modify: `src/net_coop.h` (declare `start_remote_game`)
- Modify: `src/net_coop.cpp` (implement it)
- Modify: `src/main.cpp:903-920` (branch before the main-menu loop)

**Interfaces:**
- Consumes: `CoopSession::is_configured()`, `is_remote_world()`, snapshot fields cached in Task 11.
- Produces: `bool CoopSession::start_remote_game()` — connects, waits for the `WORLD_SNAPSHOT`, then builds a throwaway local world with an **empty** overmap (no local mapgen) positioned on the server's spawn.

Constraint honoured: `server_world::default_spawn()` (Task 5) is the centre of overmap (0,0), so a single empty local overmap at `point_abs_om{}` covers the mirrored region.

- [ ] **Step 1: Declare the entry point in `src/net_coop.h`,** in the `public:` section after `void shutdown();`:
```cpp
    // Multiplayer entry point used instead of the single-player main menu.
    // Connects, waits for the server's WORLD_SNAPSHOT and then builds a local
    // world that generates nothing: the map is filled only by server deltas.
    // Returns false if the connection or the snapshot never arrived.
    bool start_remote_game();
```

- [ ] **Step 2: Implement it in `src/net_coop.cpp`.** Add these includes: `#include "calendar.h"`, `#include "enums.h"`, `#include "map_scale_constants.h"`, `#include "mod_manager.h"`, `#include "options.h"`, `#include "overmap.h"`, `#include "overmapbuffer.h"`, `#include "point.h"`, `#include "weather.h"`, `#include "worldfactory.h"`, `#include <chrono>`, `#include <thread>`, `#include <vector>`. Add the file-static `static const mod_id COOP_MOD_dda( "dda" );` next to `SYNC_INTERVAL`. Then append:
```cpp
bool CoopSession::start_remote_game()
{
    if( host_.empty() ) {
        return false;
    }
    if( !active_ ) {
        try_connect();
    }
    if( !client_ ) {
        return false;
    }

    // Wait up to 10 seconds for HANDSHAKE_ACK followed by WORLD_SNAPSHOT.
    using namespace std::chrono_literals;
    for( int i = 0; i < 1000 && !remote_world_; ++i ) {
        client_->poll( 0 );
        std::this_thread::sleep_for( 10ms );
    }
    if( !remote_world_ ) {
        fprintf( stderr, "[coop] No WORLD_SNAPSHOT from %s:%u — aborting shared-world mode\n",
                 host_.c_str(), port_ );
        return false;
    }

    // Local world used purely as a render cache. It is deleted and recreated
    // every session: the server owns the only real save of the shared world.
    const std::string cache_world = "Coop Cache";
    world_generator->set_active_world( nullptr );
    world_generator->init();
    if( world_generator->has_world( cache_world ) ) {
        world_generator->delete_world( cache_world, true );
    }
    const std::vector<mod_id> mods{ COOP_MOD_dda };
    WORLD *w = world_generator->make_new_world( cache_world, mods );
    if( w == nullptr ) {
        fprintf( stderr, "[coop] Could not create the local render-cache world\n" );
        return false;
    }
    world_generator->set_active_world( w );

    calendar::set_eternal_season( get_option<bool>( "ETERNAL_SEASON" ) );
    calendar::set_season_length( get_option<int>( "SEASON_LENGTH" ) );
    world_generator->get_mod_manager().check_mods_list( w );
    g->load_core_data();
    g->load_world_modfiles();

    g->new_game = true;
    g->start_calendar();
    calendar::turn = time_point::from_turn( static_cast<int>( server_calendar_turn_ ) );

    avatar &u = get_avatar();
    u = avatar();
    u.create( character_type::NOW );
    u.setID( g->assign_npc_id(), false );
    u.name = player_name_;

    get_map() = map();
    // Empty overmap: the client generates NO terrain of its own. Everything it
    // draws arrives as MAP_DELTA from the server.
    overmap_special_batch empty_specials( point_abs_om{} );
    overmap_buffer.create_custom_overmap( point_abs_om{}, empty_specials );

    const tripoint_abs_ms spawn( spawn_abs_[0], spawn_abs_[1], spawn_abs_[2] );
    tripoint_abs_sm lev = project_to<coords::sm>( spawn );
    lev -= point( HALF_MAPSIZE, HALF_MAPSIZE );
    g->load_map( lev, false );
    u.move_to( spawn );
    get_weather().update_weather();

    register_draw_callback();
    printf( "[coop] Shared world '%s' ready; local mapgen disabled\n", server_world_name_ );
    return true;
}
```

- [ ] **Step 3: Branch in `src/main.cpp`.** Immediately before the existing `    while( true ) {` main-menu loop (the one containing `main_menu menu;`), insert:
```cpp
#if defined(NET_ENABLED)
    if( CoopSession::instance().is_configured() ) {
        // Shared-world mode: no main menu, no local world generation.
        if( CoopSession::instance().start_remote_game() ) {
            shared_ptr_fast<ui_adaptor> ui = g->create_or_get_main_ui_adaptor();
            get_event_bus().send<event_type::game_begin>( getVersionString() );
            while( !do_turn() ) {}
        }
        CoopSession::instance().shutdown();
        exit_handler( -999 );
        return 0;
    }
#endif
```
Leave the existing `while( true ) { main_menu menu; ... }` block and everything after it exactly as it is: that is the untouched single-player path.

- [ ] **Step 4: Build all three targets.**
```bash
cmake --build build-coop --target cataclysm cataclysm-server cata_test 2>&1 | tee build-coop-task13.log
cmake --build build-coop-tiles --target cataclysm-tiles 2>&1 | tee build-tiles-task13.log
grep -c warning: build-coop-task13.log build-tiles-task13.log
```
Expected: counts not higher than the Task 1 Step 7 baselines.

- [ ] **Step 5: Verify a single client sees the server's world (spec test case 2).** Terminal A:
```bash
./build-coop/src/cataclysm-server.exe --port 7777 --world CoopWorld
```
Terminal B:
```bash
./build-coop/src/cataclysm.exe --connect 127.0.0.1:7777 --name Alpha
```
Expected: the client skips the main menu entirely, prints `[coop] World snapshot: world='CoopWorld' spawn=2160,2160,0 ...` and `[coop] Shared world 'CoopWorld' ready; local mapgen disabled`, then drops straight into the map view showing terrain (not solid rock). Press a movement key. Expected in terminal A: `[server] Client 1 action MOVE(1,0,0) -> applied`; expected in terminal B: the `@` moves one tile and the surrounding terrain keeps filling in.

- [ ] **Step 6: Commit**
```bash
git add src/net_coop.h src/net_coop.cpp src/main.cpp
git commit -m "client: shared-world mode replaces local world generation

With --connect the client skips the main menu, builds a throwaway local
world with an empty overmap and fills the map only from server deltas.
The single-player main-menu loop is untouched.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

### Task 14: Full verification matrix (spec "Testing / verificación")

**Files:**
- Create: `docs/superpowers/verification/2026-09-12-authoritative-world-verification.md`
- Test: the whole `[coop]` Catch2 tag plus the manual procedures below

**Interfaces:**
- Consumes: everything from Tasks 1-13.
- Produces: a filled-in verification record; no code.

- [ ] **Step 1: Run every automated coop test.**
```bash
cmake --build build-coop --target cata_test
./build-coop/tests/cata_test.exe "[coop]" --use-colour no
```
Expected: `All tests passed` covering the 18 test cases added by this plan.

- [ ] **Step 2: Spec test 1 — headless spike (re-run the gate).**
```bash
./build-coop/src/cataclysm-server.exe --headless-selftest --user-dir ./verify_user_dir/
echo "exit code: $?"
```
Expected: `[selftest] RESULT: PASS` and exit code 0.

- [ ] **Step 3: Spec test 2 — one client modifies the map and sees it.** Start the server with `./build-coop/src/cataclysm-server.exe --port 7777 --world VerifyWorld`, connect with `./build-coop/src/cataclysm.exe --connect 127.0.0.1:7777 --name Alpha`, walk into a closed door and open it. Expected: the server prints `[server] Client 1 action MOVE(...) -> applied`, and the client's door tile changes on screen without the client ever having run mapgen for it.

- [ ] **Step 4: Spec test 3 — two clients share one world.** Keep the server and Alpha running. In a third terminal:
```bash
./build-coop/src/cataclysm.exe --connect 127.0.0.1:7777 --name Beta
```
Expected: Beta spawns at the same `2160,2160,0` region, the terrain Beta receives matches what Alpha already modified (the door Alpha opened is open for Beta), and each client draws a cyan `@` at the other's position. Move Alpha; Beta's cyan `@` follows within a second.

- [ ] **Step 5: Spec test 4 — reconnection recovers the same character.** Quit Beta (`Esc` → quit). Expected on the server: `[event] Player 2 left the game (character paused in the world)`. Reconnect with the same name:
```bash
./build-coop/src/cataclysm.exe --connect 127.0.0.1:7777 --name Beta
```
Expected on the server: a new client id but **no** growth in the character count — the log line `[server] Client 3 ('Beta') controls character at X,Y,0` reports the position Beta had when it quit, not `2160,2160,0`.

- [ ] **Step 6: Spec test 5 — single-player regression.** Stop the server. Run `./build-coop/src/cataclysm.exe` with no arguments. Expected: the main menu appears as before, a new game can be created and played, movement/doors/saving all behave as they did before this plan, and no `[coop]` line is ever printed.

- [ ] **Step 7: Spec test 6 — clean compilation of the three targets.**
```bash
cmake --build build-coop --target cataclysm cataclysm-server 2>&1 | tee build-coop-final.log
cmake --build build-coop-tiles --target cataclysm-tiles 2>&1 | tee build-tiles-final.log
grep -c "error:" build-coop-final.log build-tiles-final.log
grep -c "warning:" build-coop-final.log build-tiles-final.log
```
Expected: zero errors, and warning counts not higher than the Task 1 Step 7 baselines.

- [ ] **Step 8: Record the results** in `docs/superpowers/verification/2026-09-12-authoritative-world-verification.md`, with one section per step above containing the exact command run and the exact observed output.

- [ ] **Step 9: Commit**
```bash
git add docs/superpowers/verification/2026-09-12-authoritative-world-verification.md
git commit -m "docs: verification record for the authoritative world subsystem

Covers the six test cases from the spec's Testing/verificacion section.

Co-Authored-By: Claude Opus 5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_018siDqDzHgM345ntwDpvBDW"
```

---

## Self-review

### Spec requirement → task mapping

| Spec requirement | Task(s) |
|---|---|
| Enfoque A: servidor headless reutilizando el motor completo | 1 (link `cataclysm-common`, boot via `test_mode` + the `tests/test_main.cpp` order) |
| **Riesgo 1** validado primero, con criterio pasa/no-pasa concreto | 1, steps 8-9 (explicit PASS/DOES-NOT-PASS wording, stop-the-plan instruction) |
| **Riesgo 2**: context switch en lugar de eliminar el singleton | 2 (`current_avatar`/`swap_avatar`), consumed by 4 and 6 |
| **Riesgo 3**: coste de mantener submaps de varios jugadores | 5 (`center_bubble_on` documents the single shared bubble), 14 step 4 (two clients running simultaneously) |
| `PLAYER_ACTION`, `MAP_DELTA`, `ENTITY_UPDATE`, `WORLD_SNAPSHOT` añadidos sin romper los existentes | 3 (additive enum values 20-23; existing layouts pinned by test) |
| `PLAYER_ACTION` en canal confiable, `PLAYER_STATE` sigue no confiable | 3 (comments), 10 step 4 (relay unchanged), 11 (`send_raw_public(..., true)`) |
| `ENTITY_UPDATE` no confiable salvo aparición/desaparición | 10 step 5 (`roster_changed` → reliable flag) |
| `WORLD_SNAPSHOT` solo al conectar/reconectar | 10 step 2 (`on_authenticated` only) |
| Servidor único dueño del save del mundo compartido | 5 (`server_world::save()` = `map::save` + `overmap_buffer.save` + `MAPBUFFER.save`; client cache world deleted every session in 13) |
| Clientes dejan de generar/simular su propio mapa | 13 (empty overmap, no main menu, map filled only by deltas), 12 (movement shipped, not simulated) |
| Reconexión por nombre recupera el mismo personaje | 4 (unit tested), 10 step 3 (`detach_client` pauses), 14 step 5 (end-to-end) |
| Regresión single-player sin tocar ese código path | 2 (default binding is `&u`), 12 step 4, 13 step 3 (branch added *before* the untouched menu loop), 14 step 6 |
| Compilación limpia en `cataclysm`, `cataclysm-tiles`, `cataclysm-server` | 1 steps 5-7 (baseline), 12 step 3, 13 step 4, 14 step 7 |
| Spec test 1 spike | 1 step 8, 14 step 2 |
| Spec test 2 un cliente modifica el mapa y lo ve | 13 step 5, 14 step 3 |
| Spec test 3 dos clientes, mismo mundo | 14 step 4 |
| Spec test 4 reconexión | 4 step 5, 14 step 5 |
| Spec test 5 regresión single-player | 12 step 4, 14 step 6 |
| Spec test 6 compilación | 14 step 7 |
| Fuera de alcance: NPCs, items en mapa, inventario | Nothing in this plan touches NPC AI, map items or inventory; `attach_client` deliberately skips `add_profession_items()`/`migrate_items_to_storage()` and the comment in `server_world.h` defers multi-bubble simulation to subsystem 2. |

### Consistency check

- Every existing symbol used is one verified in the tree: `test_mode` (`cached_options.h:44`), `g` (`game.h:43`), `game::load_static_data/load_core_data/load_world_modfiles/start_calendar/assign_npc_id/load_map/new_game/create_or_get_main_ui_adaptor` (all in public sections of `game.h`), `world_generator->init/has_world/get_world/make_new_world/set_active_world/delete_world/get_mod_manager` (`worldfactory.h:109-147`), `mod_manager::check_mods_list` (`mod_manager.h:142`), `PATH_INFO::init_base_path/init_user_dir/set_standard_filenames/config_dir/savedir` (`path_info.h:22-37`), `assure_dir_exist` (`filesystem.h`), `init_colors` (`color.h:347`), `get_options()`/`get_option<T>` (`options.h`), `map::load/save/ter/ter_set/get_abs_sub/get_abs/get_bub/inbounds` (`map.h:587-1037, 1864-1884`), `MAPBUFFER.save/submap_exists` (`mapbuffer.h:28-65,95`), `overmap_buffer.save/create_custom_overmap` (`overmapbuffer.h:212-220`), `overmap_special_batch` (`overmap.h:262-265`), `t_null` (`mapdata.h:871`), `ter_t::count()` (`mapdata.h:731`), `int_id::to_i/id` (`int_id.h:87,103`), `string_id::id/str` (`string_id.h:276`), `djb2_hash` (`rng.h:59`), `to_turn<int>` / `time_point::from_turn` / `calendar::turn` (`calendar.h:163,483,568,142`), `avatar::create/setID/name/move_to/get_hp/get_hp_max/is_dead_state/pos_abs/set_moves` (`avatar.h:117`, `character.h:1598+`, `creature.h:332,580,768,770`), `character_type::NOW` (`enums.h:472-478`), `avatar_action::move` (`avatar_action.h:30`), `get_delta_from_movement_action`/`iso_rotate::yes` (used at `handle_action.cpp:2427`), `MAPSIZE_X/MAPSIZE_Y/SEEX/HALF_MAPSIZE` (`map_scale_constants.h:11-20`), `project_to<coords::sm>` (pattern from `game.cpp:816`), `NetServer::send_to/broadcast_except` and `NetClient::send_raw_public/poll/player_id/is_connected` (`net_server.h`, `net_client.h`).
- Names defined early and reused later match exactly: `server_headless::boot/shutdown/run_selftest` (T1→T5); `swap_avatar` (T2→T4, T5/T6); `NetMapTile`/`NetMapDelta`/`NetEntityRecord`/`NetEntityUpdate`/`NetWorldSnapshot`/`NetPlayerAction`/`NetActionType::MOVE`/`net_map_delta_size`/`net_entity_update_size`/`NET_VIEW_RADIUS` (T3→T7, T8, T10, T11); `server_character_registry::attach_client(client_id, name, spawn)` (T4) is wrapped by `server_world::attach_client(client_id, name)` (T5, exercised by T6) — two different arities, both spelled out where used; `server_map_view::collect_deltas/reset` (T7→T10); `server_net_encode::terrain_table_hash/fill_world_snapshot/fill_map_delta/fill_entity_update` (T8→T10, T11); `NetServer::on_authenticated` (T9→T10); `coop_apply_map_tiles`/`coop_terrain_tables_match`/`CoopSession::is_remote_world/send_move_action/start_remote_game` (T11→T12, T13).
- No placeholders: no "TBD", no "implement later", no "similar to Task N", no "add appropriate error handling". Every code step contains literal code.
- **Correction applied during assembly of this document:** the planning agent's original Task 6 duplicated the declaration/implementation of `attach_client`/`detach_client`/`apply_move` a second time inside `server_world.h`/`server_world.cpp`, because its own response was split across two separate messages by a transport length limit and it re-derived Task 5's file contents without seeing that it had already placed those three methods there. Task 5 above already declares and implements all three methods once, consolidated; Task 6 has been rewritten to only add its test file and verify behaviour, with an explicit note not to write `server_world.cpp` a second time. If executing this plan and any ambiguity remains, `server_world.h`/`server_world.cpp` as written in Task 5 Step 3/Step 4 above are authoritative — do not add a second definition of these methods.
- One correction to the briefing worth flagging to the human: `src/CMakeLists.txt:293-316` shows `cataclysm-server` currently links **only** `enet` plus `server_main.cpp`, `net_server.cpp` and `net_client.cpp` — it does **not** link `cataclysm-common` today, and `net_server.cpp`/`net_client.cpp` are already inside `CATACLYSM_DDA_SOURCES` when `NET=ON`. Task 1 step 3 both adds the engine link and removes the now-duplicate sources; skipping the removal produces duplicate-symbol link errors.
- Open uncertainties that Task 1 (and only Task 1) resolves, stated rather than guessed: whether `test_mode = true` is sufficient to keep every `catacurses`/ImGui path inert in a process where `catacurses::init_interface()` was never called; whether `map::load()` at `tripoint_abs_sm(180,180,0)` triggers overmap generation cleanly with no window; and whether `overmap_buffer.save()`/`MAPBUFFER.save()` succeed against a world created without going through `main_menu`. Task 1's PASS/DOES-NOT-PASS criteria are written to answer exactly those three questions.

### Critical Files for Implementation
- `src/CMakeLists.txt`
- `src/server_main.cpp`
- `src/game.cpp`
- `src/net_protocol.h`
- `tests/test_main.cpp`
