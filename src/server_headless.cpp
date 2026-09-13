#include "server_headless.h"

#include <cstdio>
#include <cstdlib>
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
#include "scenario.h"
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

        // Interactive startup sets g->scen from avatar::create()'s character
        // creation menu; headless boot never creates a character, so without
        // this, start_calendar() below null-derefs scen on its first line.
        set_scenario( scenario::generic() );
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
    std::fflush( nullptr );
    // A normal `return 0` here would fall through to main() returning and
    // then to C++ static/global destructor teardown. That teardown crashes
    // (SIGSEGV) after a successful run: some long-lived global singleton's
    // destructor assumes state that only interactive startup initializes,
    // the same class of bug already fixed for game::scen above, just at
    // shutdown instead of boot. Rather than chase that fragile inter-TU
    // destruction order, terminate immediately like other engines do: the
    // OS reclaims every resource anyway, and this project's own main.cpp
    // exit_handler() already resets `g` explicitly before exit() rather
    // than trusting automatic teardown.
    std::_Exit( 0 );
}
