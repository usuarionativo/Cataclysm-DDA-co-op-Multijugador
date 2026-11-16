#include "server_headless.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "avatar.h"
#include "cached_options.h"
#include "calendar.h"
#include "cata_allocator.h"
#include "cata_utility.h"
#include "clzones.h"
#include "color.h"
#include "compatibility.h"
#include "coordinates.h"
#include "current_avatar.h"
#include "crash.h"
#include "creature_tracker.h"
#include "debug.h"
#include "faction.h"
#include "filesystem.h"
#include "game.h"
#include "global_vars.h"
#include "handle_liquid.h"
#include "horde_entity.h"
#include "horde_map.h"
#include "item.h"
#include "item_location.h"
#include "json.h"
#include "json_loader.h"
#include "level_cache.h"
#include "lightmap.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "memory_fast.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "options.h"
#include "output.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "path_info.h"
#include "point.h"
#include "rng.h"
#include "server_world_step.h"
#include "server_zone.h"
#include "sounds.h"
#include "submap.h"
#include "type_id.h"
#include "uilist.h"
#include "units.h"
#include "veh_type.h"
#include "vehicle.h"
#include "viewer.h"
#include "visitable.h"
#include "vpart_position.h"
#include "weather.h"
#include "weather_gen.h"
#include "weather_type.h"
#include "worldfactory.h"

#if defined(_WIN32)
#if 1 // HACK: Hack to prevent reordering of #include "platform_win.h" by IWYU
#include "platform_win.h"
#endif
#include <psapi.h> // K32GetProcessMemoryInfo (--zones-measure)
#endif

static const mod_id MOD_INFORMATION_dda( "dda" );

static const itype_id itype_rock( "rock" );

static const mtype_id mon_zombie( "mon_zombie" );

static const ter_str_id ter_t_metal_floor( "t_metal_floor" );
static const ter_str_id ter_t_rock_floor( "t_rock_floor" );

namespace server_headless
{

const char *const placeholder_avatar_name = "__server_placeholder__";

namespace
{

bool paths_ready = false;
bool options_ready = false;
bool debug_ready = false;
bool engine_booted = false;
// Only for step 7 of --headless-mode-selftest (the boot-time comparison):
// boot the old way, with test_mode instead of headless_mode.
bool boot_with_test_mode = false;

// PATH_INFO + directories. Does not need data/.
bool init_paths( const std::string &user_dir, std::string &err )
{
    if( !assure_dir_exist( user_dir ) ) {
        err = "no se puede crear el directorio de usuario '" + user_dir + "'";
        return false;
    }
    PATH_INFO::init_base_path( "" );
    PATH_INFO::init_user_dir( user_dir );
    PATH_INFO::set_standard_filenames();
    paths_ready = true;

    if( !assure_dir_exist( PATH_INFO::config_dir() ) ) {
        err = "no se puede crear el directorio de configuración '" + PATH_INFO::config_dir() + "'";
        return false;
    }
    if( !assure_dir_exist( PATH_INFO::savedir() ) ) {
        err = "no se puede crear el directorio de guardado '" + PATH_INFO::savedir() + "'";
        return false;
    }
    if( !assure_dir_exist( PATH_INFO::templatedir() ) ) {
        err = "no se puede crear el directorio de plantillas '" + PATH_INFO::templatedir() + "'";
        return false;
    }
    return true;
}

void init_options_once()
{
    if( options_ready ) {
        return;
    }
    get_options().init();
    get_options().load();
    options_ready = true;
}

std::string join_names( const std::vector<std::string> &names )
{
    if( names.empty() ) {
        return "(ninguno)";
    }
    std::string ret;
    for( const std::string &n : names ) {
        if( !ret.empty() ) {
            ret += ", ";
        }
        ret += n;
    }
    return ret;
}

// Saves in `world` that were not written by the server (single-player characters).
std::vector<std::string> foreign_saves( const WORLD &world )
{
    std::vector<std::string> ret;
    for( const save_t &s : world.world_saves ) {
        if( s.decoded_name() != placeholder_avatar_name ) {
            ret.push_back( s.decoded_name() );
        }
    }
    return ret;
}

} // namespace

// Shared with server_zone (declared in server_headless.h); unchanged from Step 1.
namespace internal
{

// Whether the placeholder avatar may stand on `p` when a new world starts.
bool good_start_tile( map &here, const tripoint_bub_ms &p )
{
    return here.inbounds( p ) && here.passable( p ) &&
           !here.has_flag( ter_furn_flag::TFLAG_DEEP_WATER, p ) && g->is_empty( p );
}

// Passable free tile closest to the middle of the central submap of the
// reality bubble (where game::update_map() keeps the avatar). Falls back to
// the whole bubble, then to the middle tile itself.
tripoint_bub_ms pick_start_tile( map &here )
{
    const int z = here.get_abs_sub().z();
    const tripoint_bub_ms middle( HALF_MAPSIZE_X + SEEX / 2, HALF_MAPSIZE_Y + SEEY / 2, z );
    std::optional<tripoint_bub_ms> best;
    for( int x = HALF_MAPSIZE_X; x < HALF_MAPSIZE_X + SEEX; ++x ) {
        for( int y = HALF_MAPSIZE_Y; y < HALF_MAPSIZE_Y + SEEY; ++y ) {
            const tripoint_bub_ms p( x, y, z );
            if( good_start_tile( here, p ) &&
                ( !best || rl_dist( p, middle ) < rl_dist( *best, middle ) ) ) {
                best = p;
            }
        }
    }
    if( best ) {
        return *best;
    }
    for( const tripoint_bub_ms &p : closest_points_first( middle, HALF_MAPSIZE_X ) ) {
        if( good_start_tile( here, p ) ) {
            return p;
        }
    }
    return middle;
}

} // namespace internal

namespace
{

using internal::good_start_tile;
using internal::pick_start_tile;

// Fresh engine state on a NEW world. Follows game::start_game() for the parts
// that do not need a scenario start location or UI: random world seed,
// scenario calendar, normally generated overmap (with its specials), reality
// bubble centred on the placeholder avatar (on a passable tile near the
// closest city, or the overmap centre) and the bubble's static monsters.
void start_fresh_state()
{
    get_avatar() = avatar();
    // create() also selects the generic scenario, which start_calendar() reads.
    get_avatar().create( character_type::NOW );
    get_avatar().setID( g->assign_npc_id(), false );
    get_avatar().name = placeholder_avatar_name;

    // game::seed is private; the public master-data reader is the only way
    // to set it without touching game.h. Saved with the world (master.gsav).
    const JsonValue seed_json = json_loader::from_string( "{\"seed\":" + std::to_string(
                                    rng_bits() ) + "}" );
    g->unserialize_master( seed_json );
    g->start_calendar();
    overmap_buffer.current_region_type = "default";

    get_map() = map();

    // Regular generation (specials included), unlike the custom overmap with
    // an empty special batch that tests/test_main.cpp uses.
    overmap_buffer.get( point_abs_om::zero );
    const tripoint_abs_sm om_centre = project_to<coords::sm>( tripoint_abs_omt( OMAPX / 2,
                                      OMAPY / 2, 0 ) );
    const city_reference city = overmap_buffer.closest_city( om_centre );
    tripoint_abs_sm lev = city ? tripoint_abs_sm( city.abs_sm_pos.xy(), 0 ) : om_centre;
    // As in game::start_game(): the avatar's submap is the centre of the
    // bubble, `lev` is its top-left submap.
    lev -= point( HALF_MAPSIZE, HALF_MAPSIZE );
    g->load_map( lev );

    map &here = get_map();
    get_avatar().setpos( here, pick_start_tile( here ) );

    const int level = here.get_abs_sub().z();
    here.invalidate_map_cache( level );
    here.build_map_cache( level );
    g->load_npcs();
    here.spawn_monsters( true ); // Static monsters, as game::start_game() does.
    // game::start_game() also clears monsters close to a new player.
    for( monster &critter : g->all_monsters() ) {
        if( rl_dist( critter.pos_bub(), get_avatar().pos_bub() ) <= 5 ) {
            g->remove_zombie( critter );
        }
    }

    get_weather().update_weather();
}

bool boot_impl( const std::string &world_name, const std::string &user_dir,
                bool create_if_missing, std::string &err )
{
    // No windows, sounds or menus, game rules unchanged (cached_options.h).
    // test_mode would also change rules (map memory, dispose_item, recipes,
    // ...), so the server no longer sets it; boot_with_test_mode is only the
    // old boot that --headless-mode-selftest measures for comparison.
    test_mode = boot_with_test_mode;
    headless_mode = !boot_with_test_mode;

    if( engine_booted ) {
        err = "el motor ya está arrancado";
        return false;
    }

    if( !dir_exist( std::string( "data" ) ) ) {
        err = "no se encuentra el directorio data/ (ejecutar desde la raíz del repo)";
        return false;
    }

    cata::init_allocator();
    init_crash_handlers();
    reset_floating_point_mode();

    if( !init_paths( user_dir, err ) ) {
        return false;
    }

    if( !debug_ready ) {
        setupDebug( DebugOutput::file );
        debug_ready = true;
    }

    init_options_once();
    init_colors();

    g = std::make_unique<game>();
    g->new_game = true;
    g->load_static_data();

    world_generator->set_active_world( nullptr );
    world_generator->init();

    WORLD *world = nullptr;
    bool is_new_world = false;
    if( world_generator->has_world( world_name ) ) {
        world = world_generator->get_world( world_name );
    } else if( create_if_missing ) {
        world = world_generator->make_new_world( world_name, { MOD_INFORMATION_dda } );
        is_new_world = true;
    } else {
        err = "el mundo '" + world_name + "' no existe; mundos disponibles: " +
              join_names( world_generator->all_worldnames() );
        return false;
    }
    if( world == nullptr ) {
        err = "no se pudo abrir ni crear el mundo '" + world_name + "'";
        return false;
    }

    // Never touch a single-player world: the server would write its placeholder
    // avatar into it. Only worlds with no saves, or with the placeholder save
    // alone, are accepted.
    const std::vector<std::string> foreign = foreign_saves( *world );
    if( !foreign.empty() ) {
        err = "el mundo '" + world_name + "' contiene partidas de un jugador local (" +
              join_names( foreign ) + "); el servidor no lo usa";
        return false;
    }

    if( !is_new_world && !world->world_saves.empty() ) {
        // Existing world with saved server state (only the placeholder save):
        // let the engine load it (core data, mods, calendar, overmap state,
        // map and avatar).
        if( !g->load( world_name ) ) {
            err = "el motor no pudo cargar el mundo '" + world_name + "' (ver " +
                  PATH_INFO::debug().generic_u8string() + ")";
            return false;
        }
        engine_booted = true;
        return true;
    }

    world_generator->set_active_world( world );

    calendar::set_eternal_season( get_option<bool>( "ETERNAL_SEASON" ) );
    calendar::set_season_length( get_option<int>( "SEASON_LENGTH" ) );

    g->load_core_data();
    g->load_world_modfiles();

    start_fresh_state();
    engine_booted = true;
    return true;
}

} // namespace

bool boot( const std::string &world_name, const std::string &user_dir, bool create_if_missing,
           std::string &err )
{
    try {
        return boot_impl( world_name, user_dir, create_if_missing, err );
    } catch( const std::exception &e ) {
        err = std::string( "excepción al arrancar el motor: " ) + e.what();
        return false;
    }
}

avatar *add_extra_avatar( const std::string &name, std::string &err )
{
    if( !engine_booted || !g ) {
        err = "el motor no está arrancado";
        return nullptr;
    }
    try {
        std::unique_ptr<avatar> fresh = std::make_unique<avatar>();
        {
            // What start_fresh_state() does for the primary, but on a new
            // object. Swapped in so that anything avatar::create() reaches
            // through get_avatar() works on the new avatar, not the primary.
            swap_avatar as_fresh( *fresh );
            if( !fresh->create( character_type::NOW ) ) {
                err = "avatar::create( NOW ) falló";
                return nullptr;
            }
        }
        fresh->setID( g->assign_npc_id(), false );
        fresh->name = name;

        // Free passable tile closest to the primary avatar. good_start_tile()
        // uses g->is_empty(), which only knows get_avatar() among the avatars
        // (creature_tracker, Task 5), so the tiles of every registered avatar
        // are skipped explicitly.
        map &here = get_map();
        const std::vector<avatar *> avatars = g->all_avatars();
        const tripoint_bub_ms centre = avatars.front()->pos_bub();
        std::optional<tripoint_bub_ms> spot;
        for( const tripoint_bub_ms &p : closest_points_first( centre, SEEX * 2 ) ) {
            if( p.z() != centre.z() || !internal::good_start_tile( here, p ) ) {
                continue;
            }
            const bool taken = std::any_of( avatars.begin(), avatars.end(),
            [&p]( const avatar * a ) {
                return a->pos_bub() == p;
            } );
            if( !taken ) {
                spot = p;
                break;
            }
        }
        if( !spot ) {
            err = "no hay casilla libre y transitable a menos de " + std::to_string( SEEX * 2 ) +
                  " casillas del avatar primario";
            return nullptr;
        }
        fresh->setpos( here, *spot );
        return &g->add_avatar( std::move( fresh ) );
    } catch( const std::exception &e ) {
        err = std::string( "excepción al crear el avatar: " ) + e.what();
        return nullptr;
    }
}

bool save_world( std::string &err, std::vector<int> *lost_zones )
{
    if( lost_zones != nullptr ) {
        lost_zones->clear();
    }
    if( !engine_booted || !g ) {
        err = "el motor no está arrancado";
        return false;
    }
    if( server_zone::count() > 1 ) {
        // Several zones alive (Task 4): game::save() alone would save only
        // zone 0's active monsters and its MAPBUFFER.save() would free the
        // submaps of the other zones; save_all() handles every zone.
        try {
            const server_zone::save_report report = server_zone::save_all();
            err = report.err;
            if( lost_zones != nullptr ) {
                *lost_zones = report.lost_zones;
            }
            return report.disk_ok;
        } catch( const std::exception &e ) {
            err = std::string( "excepción al guardar las zonas: " ) + e.what();
            return false;
        }
    }
    try {
        // game::save() writes the avatar save (which carries the calendar),
        // master and dimension data, and game::save_maps():
        // here.save(); overmap_buffer.save(); MAPBUFFER.save();
        if( !g->save() ) {
            err = "game::save() falló (ver " + PATH_INFO::debug().generic_u8string() + ")";
            return false;
        }
    } catch( const std::exception &e ) {
        err = std::string( "excepción al guardar: " ) + e.what();
        return false;
    }
    return true;
}

void shutdown()
{
    engine_booted = false;
    // Extra zones go first (without saving), while MAPBUFFER and
    // overmap_buffer still exist; this also puts the anchor back into `g`.
    server_zone::release_all();
    if( g ) {
        // Same teardown as turn_handler::cleanup_at_end(): release submaps and
        // overmaps while the game still exists, not during static destruction.
        zone_manager::get_manager().clear();
        MAPBUFFER.clear();
        overmap_buffer.clear();
    }
    g.reset();
    if( debug_ready ) {
        deinitDebug();
        debug_ready = false;
    }
}

int bubble_monster_count()
{
    if( !engine_booted || !g ) {
        return 0;
    }
    int n = 0;
    for( const monster &critter : g->all_monsters() ) {
        static_cast<void>( critter );
        ++n;
    }
    return n;
}

int bubble_npc_count()
{
    if( !engine_booted || !g ) {
        return 0;
    }
    int n = 0;
    for( const npc &guy : g->all_npcs() ) {
        static_cast<void>( guy );
        ++n;
    }
    return n;
}

namespace
{
// Path of the lock held by this process; empty when none is held.
std::string held_lock_path;

bool lock_world_impl( const std::string &user_dir, const std::string &world_name,
                      bool create_folder, std::string &err );
} // namespace

bool lock_world( const std::string &user_dir, const std::string &world_name,
                 bool create_folder, std::string &err )
{
    // dir_exist()/assure_dir_exist()/u8path() may throw filesystem_error.
    try {
        return lock_world_impl( user_dir, world_name, create_folder, err );
    } catch( const std::exception &e ) {
        err = std::string( "excepción al bloquear el mundo: " ) + e.what();
        return false;
    }
}

namespace
{

// Taken BEFORE boot(), so a second server never touches the world (debug log,
// worldfactory::init(), make_new_world, start_fresh_state) and is refused in
// seconds. When the world has to be created, its folder is created first and
// locked: make_new_world() -> WORLD::save() uses assure_dir_exist(), so it
// accepts the already existing folder, and worldfactory::init() does not see a
// folder holding only server.lock as a world (no worldoptions.json or
// master.gsav), so boot() still takes the "create" path. Exclusion comes from
// the exclusive creation of server.lock, not from the mkdir.
bool lock_world_impl( const std::string &user_dir, const std::string &world_name,
                      bool create_folder, std::string &err )
{
    if( !held_lock_path.empty() ) {
        err = "este proceso ya tiene un mundo bloqueado (" + held_lock_path + ")";
        return false;
    }
    // The name becomes a folder before the engine validates it: reject path
    // separators, reserved characters and "."/"..".
    if( world_name.empty() || world_name == "." || world_name == ".." ||
        ensure_valid_file_name( world_name ) != world_name ||
        !is_lexically_valid( std::filesystem::u8path( world_name ) ) ) {
        err = "nombre de mundo no válido: '" + world_name + "'";
        return false;
    }
    const std::string world_dir = user_dir + "save/" + world_name;
    if( !dir_exist( world_dir ) ) {
        if( !create_folder ) {
            // Nothing is written in this case.
            err = "el mundo '" + world_name + "' no existe; mundos disponibles: " +
                  join_names( list_worlds( user_dir ) );
            return false;
        }
        if( !assure_dir_exist( world_dir ) ) {
            err = "no se puede crear la carpeta del mundo '" + world_dir + "'";
            return false;
        }
    }
    const std::string path = world_dir + "/server.lock";
    // "x": exclusive creation, fails if the file already exists (C11).
    FILE *f = std::fopen( path.c_str(), "wx" );
    if( f == nullptr ) {
        if( file_exist( path ) ) {
            err = "el mundo ya está en uso por otro servidor (o quedó un server.lock de un cierre "
                  "sucio: bórralo si estás seguro)";
        } else {
            err = "no se pudo crear '" + path + "'";
        }
        return false;
    }
    std::fprintf( f, "cataclysm-server\n" );
    std::fclose( f );
    held_lock_path = path;
    return true;
}

} // namespace

void unlock_world()
{
    if( held_lock_path.empty() ) {
        return;
    }
    std::remove( held_lock_path.c_str() );
    held_lock_path.clear();
}

std::vector<std::string> list_worlds( const std::string &user_dir )
{
    try {
        if( engine_booted ) {
            // Re-running init_paths()/world_generator->init() would invalidate
            // the active world; report what the booted engine already knows.
            return world_generator->all_worldnames();
        }
        // Plain directory scan with the same validity rule as
        // worldfactory::init() (a world folder holds worldoptions.json or
        // master.gsav). Deliberately does not use the engine: initialising
        // the options makes static destruction segfault when main() returns
        // normally, and worldfactory::init() may rewrite world files.
        const std::string save_dir = user_dir + "save/";
        std::vector<std::string> names;
        if( !dir_exist( save_dir ) ) {
            return names;
        }
        for( const std::string &dir : get_files_from_path( "", save_dir, false ) ) {
            if( !file_exist( dir + "/" + PATH_INFO::worldoptions() ) &&
                !file_exist( dir + "/" + SAVE_MASTER ) ) {
                continue;
            }
            const size_t name_index = dir.find_last_of( "/\\" );
            names.push_back( name_index == std::string::npos ? dir : dir.substr( name_index + 1 ) );
        }
        std::sort( names.begin(), names.end() );
        return names;
    } catch( const std::exception & ) {
        return {};
    }
}

namespace
{

std::string pos_str( const tripoint_abs_ms &p )
{
    return "(" + std::to_string( p.x() ) + "," + std::to_string( p.y() ) + "," +
           std::to_string( p.z() ) + ")";
}

int selftest_fail( int step, const std::string &reason )
{
    std::printf( "[selftest] FAIL step %d: %s\n", step, reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

int reload_fail( const std::string &reason )
{
    std::printf( "[selftest] FAIL reload: %s\n", reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

int run_selftest_impl( const std::string &user_dir, const std::string &self_exe, int &step )
{
    std::string err;

    // 1. Boot + terrain data loaded.
    step = 1;
    if( !boot( "ServerSelfTest", user_dir, true, err ) ) {
        return selftest_fail( 1, err );
    }
    const size_t terrain_types = ter_t::count();
    if( terrain_types <= 1 ) {
        return selftest_fail( 1, "solo hay " + std::to_string( terrain_types ) +
                              " tipos de terreno" );
    }
    std::printf( "[selftest] step 1/5 OK terrain_types=%zu\n", terrain_types );
    std::fflush( stdout );

    // 2. Generate/load the map far from the origin and sample terrain.
    step = 2;
    const tripoint_abs_sm target( 180, 180, 0 );
    map &here = get_map();
    const tripoint_abs_sm avatar_sub = here.get_abs_sub();
    here.load( target, false );
    const int size_ms = here.getmapsize() * SEEX;
    int non_null = 0;
    for( int x = 0; x < size_ms; x += 4 ) {
        for( int y = 0; y < size_ms; y += 4 ) {
            if( here.ter( tripoint_bub_ms( x, y, 0 ) ) != ter_str_id::NULL_ID().id() ) {
                ++non_null;
            }
        }
    }
    if( non_null <= 0 ) {
        return selftest_fail( 2, "todos los tiles muestreados son t_null" );
    }
    std::printf( "[selftest] step 2/5 OK sampled_non_null_tiles=%d\n", non_null );
    std::fflush( stdout );

    // 3. The submap is registered in MAPBUFFER.
    step = 3;
    if( !MAPBUFFER.submap_exists( target ) ) {
        return selftest_fail( 3, "el submap (180,180,0) no está en MAPBUFFER" );
    }
    std::printf( "[selftest] step 3/5 OK\n" );
    std::fflush( stdout );

    // Put the reality bubble back around the avatar so the saved state is
    // consistent (otherwise the next load finds the avatar outside the map).
    here.load( avatar_sub, false );

    // Persistence marker, checked by the reload phase: a tile near the avatar
    // gets a terrain it did not have and a zombie on top of it.
    const tripoint_bub_ms u_pos = get_avatar().pos_bub();
    std::optional<tripoint_bub_ms> marker_tile;
    for( const tripoint_bub_ms &p : closest_points_first( u_pos, 8 ) ) {
        if( rl_dist( p, u_pos ) >= 3 && p.z() == u_pos.z() && good_start_tile( here, p ) ) {
            marker_tile = p;
            break;
        }
    }
    if( !marker_tile ) {
        return selftest_fail( 3, "no hay casilla libre cerca del avatar para el marcador" );
    }
    const ter_str_id marker_ter = here.ter( *marker_tile ) == ter_t_metal_floor.id() ?
                                  ter_t_rock_floor : ter_t_metal_floor;
    if( !here.ter_set( *marker_tile, marker_ter.id() ) ||
        g->place_critter_at( mon_zombie, *marker_tile ) == nullptr ) {
        return selftest_fail( 3, "no se pudo colocar el marcador de persistencia" );
    }
    const tripoint_abs_ms marker_abs = here.get_abs( *marker_tile );
    const std::string marker_spec = std::to_string( marker_abs.x() ) + "," +
                                    std::to_string( marker_abs.y() ) + "," +
                                    std::to_string( marker_abs.z() ) + "," + marker_ter.str();
    std::printf( "[selftest] persistence marker placed: mon_zombie + %s at %s\n",
                 marker_ter.c_str(), pos_str( marker_abs ).c_str() );
    std::fflush( stdout );

    // 4. The calendar advances.
    step = 4;
    const time_point before = calendar::turn;
    calendar::turn += 1_hours;
    const int delta = to_turns<int>( calendar::turn - before );
    if( delta != 3600 ) {
        return selftest_fail( 4, "diferencia de turnos " + std::to_string( delta ) +
                              ", se esperaba 3600" );
    }
    std::printf( "[selftest] step 4/5 OK turn_delta=%d\n", delta );
    std::fflush( stdout );

    // 5. Save, shut down.
    step = 5;
    const int saved_turn = to_turn<int>( calendar::turn );
    if( !save_world( err ) ) {
        return selftest_fail( 5, err );
    }
    shutdown();
    std::printf( "[selftest] step 5/5 OK saved_turn=%d\n", saved_turn );
    std::fflush( stdout );

    // Reload phase: a fresh process must load the saved world and see the
    // same calendar; this fails if the save/load drops state.
    step = 6;
    if( self_exe.empty() ) {
        return selftest_fail( 6, "falta la ruta del ejecutable para la fase de recarga" );
    }
    const std::string args = " --headless-selftest-phase2 --user-dir \"" + user_dir +
                             "\" --expect-turn " + std::to_string( saved_turn ) +
                             " --expect-marker " + marker_spec;
#if defined(_WIN32)
    // cmd.exe strips the outermost pair of quotes.
    const std::string cmd = "\"\"" + self_exe + "\"" + args + "\"";
#else
    const std::string cmd = "\"" + self_exe + "\"" + args;
#endif
    std::printf( "[selftest] reload phase: relaunching to reload the world\n" );
    std::fflush( stdout );
    const int child_rc = std::system( cmd.c_str() );
    if( child_rc != 0 ) {
        return selftest_fail( 6, "la fase de recarga falló (código " +
                              std::to_string( child_rc ) + ")" );
    }
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

int run_phase2_impl( const std::string &user_dir, int expected_turn,
                     const std::string &marker_spec )
{
    std::string err;
    int mx = 0;
    int my = 0;
    int mz = 0;
    char ter_buf[128] = {};
    if( std::sscanf( marker_spec.c_str(), "%d,%d,%d,%127s", &mx, &my, &mz, ter_buf ) != 4 ) {
        return reload_fail( "--expect-marker no válido: '" + marker_spec + "'" );
    }
    const tripoint_abs_ms marker_abs( mx, my, mz );
    const ter_str_id marker_ter( ter_buf );
    const std::vector<std::string> worlds = list_worlds( user_dir );
    if( std::find( worlds.begin(), worlds.end(), "ServerSelfTest" ) == worlds.end() ) {
        return reload_fail( "list_worlds no encuentra ServerSelfTest (mundos: " +
                            join_names( worlds ) + ")" );
    }
    std::printf( "[selftest] reload list_worlds=%s\n", join_names( worlds ).c_str() );
    std::fflush( stdout );

    if( !boot( "ServerSelfTest", user_dir, false, err ) ) {
        return reload_fail( err );
    }
    const int loaded_turn = to_turn<int>( calendar::turn );
    if( loaded_turn != expected_turn ) {
        return reload_fail( "calendar::turn cargado " + std::to_string( loaded_turn ) +
                            " != guardado " + std::to_string( expected_turn ) );
    }
    const avatar &u = get_avatar();
    if( u.name != placeholder_avatar_name ) {
        return reload_fail( "el avatar cargado se llama '" + u.name + "'" );
    }
    if( !get_map().inbounds( u.pos_abs() ) ) {
        return reload_fail( "el avatar provisional está fuera del mapa cargado" );
    }
    std::printf( "[selftest] reload OK turn=%d avatar_in_map=yes\n", loaded_turn );
    std::fflush( stdout );

    // Persistence marker placed by phase 1: the terrain change (map/submap
    // data) and the zombie (active monsters) must both survive the reload.
    map &here = get_map();
    if( !here.inbounds( marker_abs ) ) {
        return reload_fail( "el marcador " + pos_str( marker_abs ) + " está fuera del mapa cargado" );
    }
    const tripoint_bub_ms marker_bub = here.get_bub( marker_abs );
    const ter_id loaded_ter = here.ter( marker_bub );
    if( !marker_ter.is_valid() || loaded_ter != marker_ter.id() ) {
        return reload_fail( "el terreno del marcador en " + pos_str( marker_abs ) + " es '" +
                            loaded_ter.id().str() + "', se esperaba '" + marker_ter.str() + "'" );
    }
    bool zombie_found = false;
    for( const monster &critter : g->all_monsters() ) {
        if( critter.pos_abs() == marker_abs && critter.type->id == mon_zombie ) {
            zombie_found = true;
            break;
        }
    }
    if( !zombie_found ) {
        return reload_fail( "no hay ningún mon_zombie en el marcador " + pos_str( marker_abs ) );
    }
    std::printf( "[selftest] reload OK persistence_marker=%s ter=%s monster=mon_zombie\n",
                 pos_str( marker_abs ).c_str(), marker_ter.c_str() );
    std::fflush( stdout );
    shutdown();
    return 0;
}

int world_fail( int step, const std::string &reason )
{
    std::printf( "[world-selftest] FAIL step %d: %s\n", step, reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

// The monster at address `p` if it is still tracked by the game (alive and in
// the reality bubble), nullptr otherwise. Never dereferences `p` itself.
monster *find_tracked_monster( const monster *p )
{
    for( monster &critter : g->all_monsters() ) {
        if( &critter == p ) {
            return &critter;
        }
    }
    return nullptr;
}

// HP the avatar is missing, summed over all body parts.
int avatar_hp_deficit()
{
    const avatar &u = get_avatar();
    int deficit = 0;
    for( const bodypart_id &bp : u.get_all_body_parts() ) {
        deficit += u.get_part_hp_max( bp ) - u.get_part_hp_cur( bp );
    }
    return deficit;
}

int run_world_selftest_impl( const std::string &user_dir, int &step )
{
    std::string err;

    // 1. Boot.
    step = 1;
    if( !boot( "ServerWorldTest", user_dir, true, err ) ) {
        return world_fail( 1, err );
    }
    // A new world spawns the bubble's own monsters (see start_fresh_state());
    // remove them so this test controls the only monster near the avatar.
    const int spawned_monsters = bubble_monster_count();
    g->clear_zombies();
    std::printf( "[world-selftest] step 1/5 OK spawned_monsters=%d (cleared for this test)\n",
                 spawned_monsters );
    std::fflush( stdout );

    // 2. A zombie 8 tiles away from the placeholder avatar.
    step = 2;
    map &here = get_map();
    const tripoint_bub_ms u_pos = get_avatar().pos_bub();
    monster *zombie = nullptr;
    for( const point_rel_ms &offset : {
             point_rel_ms( 8, 0 ), point_rel_ms( 0, 8 ), point_rel_ms( 8, 8 ), point_rel_ms( -8, 0 ),
             point_rel_ms( 0, -8 ), point_rel_ms( -8, -8 ), point_rel_ms( 8, -8 ), point_rel_ms( -8, 8 )
         } ) {
        const tripoint_bub_ms candidate = u_pos + offset;
        if( !here.inbounds( candidate ) ) {
            continue;
        }
        zombie = g->place_critter_at( mon_zombie, candidate );
        if( zombie != nullptr ) {
            break;
        }
    }
    if( zombie == nullptr ) {
        return world_fail( 2, "no se pudo colocar mon_zombie a 8 tiles del avatar" );
    }
    const tripoint_abs_ms zombie_start = zombie->pos_abs();
    std::printf( "[world-selftest] step 2/5 OK zombie_at=%s avatar_at=%s distance=%d\n",
                 pos_str( zombie_start ).c_str(), pos_str( get_avatar().pos_abs() ).c_str(),
                 rl_dist( zombie_start, get_avatar().pos_abs() ) );
    std::fflush( stdout );

    // 3. 60 world turns, nobody acting.
    step = 3;
    const time_point turn_before = calendar::turn;
    for( int i = 1; i <= 60; ++i ) {
        if( !server_world::step() ) {
            return world_fail( 3, "step() devolvió false en el paso " + std::to_string( i ) );
        }
    }
    const int turn_delta = to_turns<int>( calendar::turn - turn_before );
    if( turn_delta != 60 ) {
        return world_fail( 3, "el calendario avanzó " + std::to_string( turn_delta ) +
                           " turnos, se esperaban 60" );
    }
    std::printf( "[world-selftest] step 3/5 OK turn_delta=%d\n", turn_delta );
    std::fflush( stdout );

    // 4. The zombie moved on its own.
    step = 4;
    zombie = find_tracked_monster( zombie );
    if( zombie == nullptr ) {
        return world_fail( 4, "el zombi ya no está en el mapa" );
    }
    const tripoint_abs_ms zombie_after = zombie->pos_abs();
    if( zombie_after == zombie_start ) {
        return world_fail( 4, "el zombi no se movió de " + pos_str( zombie_start ) );
    }
    std::printf( "[world-selftest] step 4/5 OK zombie %s -> %s distance_to_avatar=%d\n",
                 pos_str( zombie_start ).c_str(), pos_str( zombie_after ).c_str(),
                 rl_dist( zombie_after, get_avatar().pos_abs() ) );
    std::fflush( stdout );

    // 5. 120 more turns with the zombie adjacent to the avatar: the process
    // stays alive and step() keeps returning true. step() itself keeps the
    // placeholder avatar alive (temporary, see server_world_step.cpp).
    step = 5;
    int hurt_turns = 0;
    int moved_back = 0;
    for( int i = 1; i <= 120; ++i ) {
        // Before every step the zombie must be adjacent to the avatar; put it
        // back next to it if it wandered off.
        zombie = find_tracked_monster( zombie );
        if( zombie == nullptr ) {
            return world_fail( 5, "el zombi desapareció antes del paso " + std::to_string( i ) );
        }
        const tripoint_bub_ms avatar_pos = get_avatar().pos_bub();
        if( rl_dist( zombie->pos_bub(), avatar_pos ) != 1 ) {
            bool placed = false;
            for( const tripoint_bub_ms &dest : here.points_in_radius( avatar_pos, 1 ) ) {
                if( dest != avatar_pos && here.inbounds( dest ) && zombie->can_move_to( dest ) &&
                    g->is_empty( dest ) ) {
                    zombie->setpos( here, dest );
                    placed = true;
                    break;
                }
            }
            if( !placed ) {
                return world_fail( 5, "no hay casilla libre adyacente al avatar para el zombi" );
            }
            ++moved_back;
        }
        if( !server_world::step() ) {
            return world_fail( 5, "step() devolvió false en el paso " + std::to_string( i ) +
                               " con el zombi adyacente" );
        }
        // step() heals the placeholder at its start, so any HP missing now
        // was lost during this turn.
        if( avatar_hp_deficit() > 0 ) {
            ++hurt_turns;
        }
    }
    std::printf( "[world-selftest] step 5/5 OK steps=120 zombie_moved_back_adjacent=%d "
                 "avatar_hurt_turns=%d turn=%d\n", moved_back, hurt_turns,
                 to_turn<int>( calendar::turn ) );
    std::fflush( stdout );

    shutdown();
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

int zones_fail( int step, const std::string &reason )
{
    std::printf( "[zones-selftest] FAIL step %d: %s\n", step, reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

std::string sub_str( const tripoint_abs_sm &p )
{
    return "(" + std::to_string( p.x() ) + "," + std::to_string( p.y() ) + "," +
           std::to_string( p.z() ) + ")";
}

struct zone_zombie {
    // Only compared by address after placement (never dereferenced unless it is
    // found again in a creature tracker).
    const monster *ptr = nullptr;
    tripoint_abs_ms start;
};

// Places a mon_zombie exactly `dist` tiles from the avatar of the zone in `g`,
// preferring a tile with a clear path to the avatar (so it can walk to it).
std::optional<zone_zombie> place_zombie_at_distance( int dist )
{
    map &here = get_map();
    const tripoint_bub_ms u_pos = get_avatar().pos_bub();
    for( const bool need_clear_path : {
             true, false
         } ) {
        for( const tripoint_bub_ms &p : closest_points_first( u_pos, dist ) ) {
            if( rl_dist( p, u_pos ) != dist || p.z() != u_pos.z() || !good_start_tile( here, p ) ||
                ( need_clear_path && !here.clear_path( p, u_pos, dist + 1, 1, 100 ) ) ) {
                continue;
            }
            if( monster *const z = g->place_critter_at( mon_zombie, p ) ) {
                return zone_zombie{ z, here.get_abs( p ) };
            }
        }
    }
    return std::nullopt;
}

// Where the zone in `g` has the monster `who` (by address), if it has it.
std::optional<tripoint_abs_ms> tracked_pos( const monster *who )
{
    for( const monster &critter : g->all_monsters() ) {
        if( &critter == who ) {
            return critter.pos_abs();
        }
    }
    return std::nullopt;
}

// Number of monsters of the zone in `g` that are `who` (by address) or stand on `at`.
int monsters_matching( const monster *who, const std::optional<tripoint_abs_ms> &at )
{
    int n = 0;
    for( const monster &critter : g->all_monsters() ) {
        if( &critter == who || ( at && critter.pos_abs() == *at ) ) {
            ++n;
        }
    }
    return n;
}

std::string ids_str( const server_zone::id_counters &c )
{
    return "npc=" + std::to_string( c.next_npc_id ) + " mission=" +
           std::to_string( c.next_mission_id ) + " item_uid=" + std::to_string( c.next_item_uid );
}

// Ids handed out by the zone in `g` for step 8: its avatar, its active NPCs,
// one NPC created now (the engine's own path: npc::randomize() calls
// g->assign_npc_id() and gives it a starting inventory), one item and one
// mission id.
struct zone_ids {
    std::vector<std::pair<int, std::string>> characters;
    std::vector<std::int64_t> item_uids;
    std::vector<int> mission_ids;
};

zone_ids collect_zone_ids( const std::string &label )
{
    zone_ids out;
    out.characters.emplace_back( get_avatar().getID().get_value(), label + ".avatar" );
    for( const npc &guy : g->all_npcs() ) {
        out.characters.emplace_back( guy.getID().get_value(), label + ".npc '" + guy.get_name() + "'" );
    }
    npc fresh;
    fresh.normalize();
    fresh.randomize( npc_class_id::NULL_ID() );
    out.characters.emplace_back( fresh.getID().get_value(), label + ".new_npc" );
    const item rock( itype_rock );
    out.item_uids.push_back( rock.uid().get_value() );
    fresh.visit_items( [&out]( item * it, item * ) {
        out.item_uids.push_back( it->uid().get_value() );
        return VisitResponse::NEXT;
    } );
    out.mission_ids.push_back( g->assign_mission_id() );
    return out;
}

// ---- Step 11 (Task 4): save and reload with several zones ----

// unique_name of the marker zombie of each zone: identifies it wherever it is
// (a creature tracker, or an overmap horde entity with its monster data).
const char *const zone0_marker_name = "z4-marker-zone0";
const char *const zone_b_marker_name = "z4-marker-zoneB";
// unique_name of the pending (heavy) horde entity placed in zone B's submaps.
const char *const zone_b_horde_name = "z4-horde-zoneB";

// Free-format file with the test avatars of the zones (account persistence is
// delivery 2): {"zones":[{"label":...,"avatar":{avatar::serialize}}...]}.
std::string zones_avatar_file( const std::string &user_dir )
{
    return user_dir + "zones_selftest_avatars.json";
}

struct placed_marker {
    tripoint_abs_ms pos;
    ter_str_id ter;
};

// In the zone in `g`: a terrain change and a mon_zombie named `name` on the
// closest good tile 4..10 tiles from its avatar.
std::optional<placed_marker> place_zone_marker( const std::string &name )
{
    map &here = get_map();
    const tripoint_bub_ms u_pos = get_avatar().pos_bub();
    for( const tripoint_bub_ms &p : closest_points_first( u_pos, 10 ) ) {
        if( rl_dist( p, u_pos ) < 4 || p.z() != u_pos.z() || !good_start_tile( here, p ) ) {
            continue;
        }
        const ter_str_id ter = here.ter( p ) == ter_t_metal_floor.id() ? ter_t_rock_floor :
                               ter_t_metal_floor;
        if( !here.ter_set( p, ter.id() ) ) {
            continue;
        }
        monster *const z = g->place_critter_at( mon_zombie, p );
        if( z == nullptr ) {
            return std::nullopt;
        }
        z->unique_name = name;
        return placed_marker{ here.get_abs( p ), ter };
    }
    return std::nullopt;
}

// Monsters of the zone in `g` named `name`; `at` gets the position of the last one.
int tracked_named( const std::string &name, std::optional<tripoint_abs_ms> *at = nullptr )
{
    int n = 0;
    for( const monster &critter : g->all_monsters() ) {
        if( critter.unique_name == name ) {
            ++n;
            if( at != nullptr ) {
                *at = critter.pos_abs();
            }
        }
    }
    return n;
}

// Horde entities stored in the overmaps for the submaps [origin, origin+size)
// at every z level (the submaps a bubble at `origin` takes monsters from), and
// how many of them carry monster data named `name`.
// (type, absolute position, unique_name) of a monster or horde entity.
using critter_key = std::tuple<std::string, tripoint_abs_ms, std::string>;

struct horde_count {
    int entities = 0;
    int named = 0;
    // Every entity as a critter_key (unique_name empty for light entities), sorted.
    std::vector<critter_key> keys;
};
horde_count hordes_in( const tripoint_abs_sm &origin, int size, const std::string &name )
{
    horde_count c;
    const auto add_keys = [&c]( const std::unordered_map<tripoint_abs_ms, horde_entity> &bucket ) {
        for( const auto &entry : bucket ) {
            c.keys.emplace_back( entry.second.get_type()->id.str(), entry.first,
                                 entry.second.monster_data ? entry.second.monster_data->unique_name : std::string() );
        }
    };
    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; ++z ) {
        for( int x = 0; x < size; ++x ) {
            for( int y = 0; y < size; ++y ) {
                point_abs_om omp;
                tripoint_om_sm local;
                std::tie( omp, local ) = project_remain<coords::om>( tripoint_abs_sm( origin.x() + x,
                                         origin.y() + y, z ) );
                overmap &om = overmap_buffer.get( omp );
                for( const std::unordered_map<tripoint_abs_ms, horde_entity> *bucket :
                     om.hordes.entity_group_at( local ) ) {
                    c.entities += static_cast<int>( bucket->size() );
                    add_keys( *bucket );
                    for( const auto &entry : *bucket ) {
                        if( entry.second.monster_data && entry.second.monster_data->unique_name == name ) {
                            ++c.named;
                        }
                    }
                }
            }
        }
    }
    std::sort( c.keys.begin(), c.keys.end() );
    return c;
}

// Every monster of the zone in `g` as a critter_key, sorted.
std::vector<critter_key> monster_keys()
{
    std::vector<critter_key> keys;
    for( const monster &critter : g->all_monsters() ) {
        keys.emplace_back( critter.type->id.str(), critter.pos_abs(), critter.unique_name );
    }
    std::sort( keys.begin(), keys.end() );
    return keys;
}

std::string key_str( const critter_key &k )
{
    return std::get<0>( k ) + "@" + pos_str( std::get<1>( k ) ) +
           ( std::get<2>( k ).empty() ? std::string() : " '" + std::get<2>( k ) + "'" );
}

// FNV-1a of a sorted key list: the identity of a creature population, passed
// from phase 1 to phase 2 to compare it exactly with what is read from disk.
std::string keys_hash( std::vector<critter_key> keys )
{
    std::sort( keys.begin(), keys.end() );
    std::uint64_t h = 1469598103934665603ULL;
    for( const critter_key &k : keys ) {
        for( const char ch : key_str( k ) + "\n" ) {
            h ^= static_cast<unsigned char>( ch );
            h *= 1099511628211ULL;
        }
    }
    return std::to_string( h );
}

// Concatenation of two key lists, sorted.
std::vector<critter_key> merged_keys( std::vector<critter_key> a, const std::vector<critter_key> &b )
{
    a.insert( a.end(), b.begin(), b.end() );
    std::sort( a.begin(), a.end() );
    return a;
}

// Matches a population after a save (`after`, live + hordes) against the one
// before it: every key of `exact` (the live monsters before) must be in
// `after` at exactly the same tile; every key of `tolerant` (the pending horde
// entities before) must match one remaining key of the same type and name at
// most 1 tile away (overmapbuffer::spawn_monster() places them with
// place_critter_around( local, 1 ), which moves one tile when its own tile is
// occupied), and nothing may remain. A pending entity is materialised as a
// new monster, whose monster::on_load() runs try_upgrade(): its type may
// change (evolution) if its original type upgrades, and only then. Returns an
// error ("" if it matches) and counts the tolerant keys that moved / evolved.
std::string match_population( const std::vector<critter_key> &exact,
                              const std::vector<critter_key> &tolerant, std::vector<critter_key> after, int &moved,
                              int &evolved )
{
    moved = 0;
    evolved = 0;
    for( const critter_key &k : exact ) {
        const auto it = std::find( after.begin(), after.end(), k );
        if( it == after.end() ) {
            return "falta " + key_str( k ) + " (monstruo vivo antes del guardado)";
        }
        after.erase( it );
    }
    for( const critter_key &k : tolerant ) {
        const mtype_id original( std::get<0>( k ) );
        const bool may_evolve = original.is_valid() && original->upgrades;
        // Lower is better: same type first, then the closest tile.
        const auto cost = [&k]( const critter_key & c ) {
            return ( std::get<0>( c ) == std::get<0>( k ) ? 0 : 10 ) + rl_dist( std::get<1>( c ),
                    std::get<1>( k ) );
        };
        auto best = after.end();
        for( auto it = after.begin(); it != after.end(); ++it ) {
            if( std::get<2>( *it ) == std::get<2>( k ) && rl_dist( std::get<1>( *it ), std::get<1>( k ) ) <= 1 &&
                ( std::get<0>( *it ) == std::get<0>( k ) || may_evolve ) &&
                ( best == after.end() || cost( *it ) < cost( *best ) ) ) {
                best = it;
            }
        }
        if( best == after.end() ) {
            return "falta " + key_str( k ) + " (entidad de horda pendiente antes del guardado, tolerancia 1 casilla)";
        }
        if( std::get<1>( *best ) != std::get<1>( k ) ) {
            ++moved;
        }
        if( std::get<0>( *best ) != std::get<0>( k ) ) {
            ++evolved;
        }
        after.erase( best );
    }
    if( !after.empty() ) {
        return "sobra " + key_str( after.front() ) + " (y " + std::to_string( after.size() - 1 ) +
               " más): criaturas que no existían antes del guardado";
    }
    return std::string();
}

// Active NPCs of the zone in `g` with character id `id`; `at` gets the position.
int tracked_npc( int id, std::optional<tripoint_abs_ms> *at = nullptr )
{
    int n = 0;
    for( const npc &guy : g->all_npcs() ) {
        if( guy.getID().get_value() == id ) {
            ++n;
            if( at != nullptr ) {
                *at = guy.pos_abs();
            }
        }
    }
    return n;
}

// Ids handed out after master.gsav and recorded in the avatar file
// (Ruling 2): a character id and a mission id, written as an extra entry.
struct late_ids {
    int character = 0;
    int mission = 0;
};

// Writes the avatar of every listed zone with avatar::serialize (and, if
// given, an entry {"label":"ruling2_late_ids","id":...,"active_missions":[...]}).
bool write_zone_avatars( const std::string &path,
                         const std::vector<std::pair<std::string, server_zone::zone_id>> &list, std::string &err,
                         const std::optional<late_ids> &late = std::nullopt )
{
    std::ostringstream out;
    {
        JsonOut js( out );
        js.start_object();
        js.member( "zones" );
        js.start_array();
        for( const std::pair<std::string, server_zone::zone_id> &entry : list ) {
            server_zone::zone_scope s( entry.second );
            js.start_object();
            js.member( "label", entry.first );
            js.member( "avatar" );
            get_avatar().serialize( js );
            js.end_object();
        }
        if( late ) {
            js.start_object();
            js.member( "label", "ruling2_late_ids" );
            js.member( "id", late->character );
            js.member( "active_missions" );
            js.start_array();
            js.write( late->mission );
            js.end_array();
            js.end_object();
        }
        js.end_array();
        js.end_object();
    }
    try {
        write_to_file( path, [&out]( std::ostream & fout ) {
            fout << out.str();
        } );
    } catch( const std::exception &e ) {
        err = "no se pudo escribir '" + path + "': " + e.what();
        return false;
    }
    return true;
}

// Largest ids found anywhere in a saved JSON value: numeric "id" members
// (character ids), "uid" members (item uids) and mission ids.
struct saved_ids {
    int character = 0;
    std::int64_t item = 0;
    int mission = 0;
};
void scan_saved_ids( const JsonValue &v, const std::string &key, saved_ids &out )
{
    if( v.test_object() ) {
        JsonObject o = v.get_object();
        o.allow_omitted_members();
        for( const JsonMember m : o ) {
            const std::string name = m.name();
            if( m.test_int() ) {
                if( name == "uid" ) {
                    out.item = std::max( out.item, m.get_int64() );
                } else if( name == "id" ) {
                    out.character = std::max( out.character, m.get_int() );
                } else if( name == "active_mission" ) {
                    out.mission = std::max( out.mission, m.get_int() );
                }
            } else {
                scan_saved_ids( m, name, out );
            }
        }
    } else if( v.test_array() ) {
        const bool missions = key == "active_missions" || key == "completed_missions" ||
                              key == "failed_missions";
        for( const JsonValue e : v.get_array() ) {
            if( missions && e.test_int() ) {
                out.mission = std::max( out.mission, e.get_int() );
            } else {
                scan_saved_ids( e, key, out );
            }
        }
    }
}

std::string csv( std::initializer_list<long long> values )
{
    std::string ret;
    for( const long long v : values ) {
        if( !ret.empty() ) {
            ret += ",";
        }
        ret += std::to_string( v );
    }
    return ret;
}

std::string marker_csv( const placed_marker &m )
{
    return csv( { m.pos.x(), m.pos.y(), m.pos.z() } ) + "," + m.ter.str();
}

// Splits "a,b,c" into its fields.
std::vector<std::string> split_csv( const std::string &s )
{
    std::vector<std::string> out;
    std::string cur;
    for( const char ch : s ) {
        if( ch == ',' ) {
            out.push_back( cur );
            cur.clear();
        } else {
            cur += ch;
        }
    }
    out.push_back( cur );
    return out;
}

int run_zones_selftest_impl( const std::string &user_dir, const std::string &self_exe,
                             int &step )
{
    std::string err;

    // 1. Boot + the anchor game registered as zone 0.
    step = 1;
    if( !boot( "ZonesSelfTest", user_dir, true, err ) ) {
        return zones_fail( 1, err );
    }
    if( !server_zone::init( err ) ) {
        return zones_fail( 1, "server_zone::init: " + err );
    }
    if( server_zone::count() != 1 ) {
        return zones_fail( 1, "count() = " + std::to_string( server_zone::count() ) +
                           " tras init, se esperaba 1" );
    }
    std::printf( "[zones-selftest] step 1/11 OK zones=1 anchor_avatar_at=%s anchor_sub=%s\n",
                 pos_str( get_avatar().pos_abs() ).c_str(), sub_str( get_map().get_abs_sub() ).c_str() );
    std::fflush( stdout );

    // 2. Create zone B far from the anchor; `g` and the active world survive
    // (Review Focus 1: game::game() replaces the global world_generator).
    step = 2;
    game *const g0 = g.get();
    avatar *const u0 = &get_avatar();
    worldfactory *const wg = world_generator.get();
    WORLD *const aw = world_generator->active_world;
    const tripoint_abs_sm sub0 = get_map().get_abs_sub();
    const tripoint_abs_ms zone_b_pos = u0->pos_abs() + tripoint_rel_ms( 480, 0, 0 );
    const server_zone::zone_id zb = server_zone::create( "zoneB", zone_b_pos, err );
    if( zb < 0 ) {
        return zones_fail( 2, "create( zoneB ) falló: " + err );
    }
    if( server_zone::count() != 2 ) {
        return zones_fail( 2, "count() = " + std::to_string( server_zone::count() ) +
                           " tras create, se esperaba 2" );
    }
    if( g.get() != g0 ) {
        return zones_fail( 2, "create() dejó g apuntando a otra instancia" );
    }
    if( !world_generator || aw == nullptr || world_generator->active_world != aw ) {
        return zones_fail( 2, std::string( "el mundo activo cambió tras create(): " ) +
                           ( !world_generator ? "world_generator nulo" :
                             world_generator->active_world == nullptr ? "active_world nulo" :
                             "active_world distinto" ) );
    }
    std::printf( "[zones-selftest] step 2/11 OK zones=2 zoneB=%d requested_at=%s "
                 "world_generator_same_object=%s active_world=%s\n", zb, pos_str( zone_b_pos ).c_str(),
                 world_generator.get() == wg ? "yes" : "no", aw->world_name.c_str() );
    std::fflush( stdout );

    // 3. zone_scope swaps `g` and restores it, also when leaving by exception
    // (Review Focus 2). Failures are reported outside the scopes.
    step = 3;
    game *inside = nullptr;
    std::string b_name;
    tripoint_abs_sm sub_b;
    tripoint_abs_ms b_avatar_pos;
    {
        server_zone::zone_scope s( zb );
        inside = g.get();
        b_name = get_avatar().name;
        sub_b = get_map().get_abs_sub();
        b_avatar_pos = get_avatar().pos_abs();
    }
    if( inside == nullptr || inside == g0 || inside != server_zone::get( zb ) ) {
        return zones_fail( 3, "dentro de zone_scope( zoneB ) g no es la instancia de la zona B" );
    }
    if( b_name != "zoneB" ) {
        return zones_fail( 3, "el avatar de la zona B se llama '" + b_name + "'" );
    }
    if( sub_b == sub0 ) {
        return zones_fail( 3, "la zona B tiene el mismo get_abs_sub() que la zona 0 " +
                           sub_str( sub0 ) );
    }
    if( g.get() != g0 || &get_avatar() != u0 || get_avatar().name != placeholder_avatar_name ) {
        return zones_fail( 3, "al salir de zone_scope g/avatar no vuelven a la zona ancla" );
    }
    bool caught = false;
    game *inside_throw = nullptr;
    try {
        server_zone::zone_scope s( zb );
        inside_throw = g.get();
        throw std::runtime_error( "zone_scope exception test" );
    } catch( const std::runtime_error & ) {
        caught = true;
    }
    if( !caught || inside_throw != server_zone::get( zb ) ) {
        return zones_fail( 3, "la prueba de excepción no entró en la zona B" );
    }
    if( g.get() != g0 ) {
        return zones_fail( 3, "tras una excepción dentro de zone_scope g no es la zona ancla" );
    }
    std::printf( "[zones-selftest] step 3/11 OK zoneB_avatar=%s at=%s zoneB_sub=%s anchor_sub=%s "
                 "restored_after_exception=yes\n", b_name.c_str(), pos_str( b_avatar_pos ).c_str(),
                 sub_str( sub_b ).c_str(), sub_str( sub0 ).c_str() );
    std::fflush( stdout );

    // 4. Unload round trip (Review Focus 5): a zombie placed in zone B comes
    // back exactly once after destroy() + create() with the same avatar spot.
    step = 4;
    std::optional<tripoint_abs_ms> zombie_abs;
    mtype_id zombie_type = mon_zombie;
    int monsters_in_b = 0;
    {
        server_zone::zone_scope s( zb );
        map &here = get_map();
        const tripoint_bub_ms u_pos = get_avatar().pos_bub();
        for( const tripoint_bub_ms &p : closest_points_first( u_pos, 12 ) ) {
            if( rl_dist( p, u_pos ) < 8 || p.z() != u_pos.z() || !good_start_tile( here, p ) ) {
                continue;
            }
            monster *const z = g->place_critter_at( mon_zombie, p );
            if( z == nullptr ) {
                continue;
            }
            // Ruling 7: the recreation loads the zombie through
            // monster::on_load(), which runs try_upgrade() and may evolve it
            // (its upgrade day is past on a world started late in the
            // season). Run that same engine call now, as step 11 does
            // (try_upgrade() loops until its next upgrade day is in the
            // future), and expect the resulting type: the check stays exact.
            z->try_upgrade( false );
            zombie_abs = here.get_abs( p );
            zombie_type = z->type->id;
            break;
        }
        monsters_in_b = bubble_monster_count();
    }
    if( !zombie_abs ) {
        return zones_fail( 4, "no se pudo colocar mon_zombie en la zona B" );
    }
    if( !server_zone::destroy( zb, err ) ) {
        return zones_fail( 4, "destroy( zoneB ) falló: " + err );
    }
    if( server_zone::count() != 1 || server_zone::get( zb ) != nullptr || g.get() != g0 ) {
        return zones_fail( 4, "tras destroy() el registro o g no son los esperados" );
    }
    const server_zone::zone_id zb2 = server_zone::create( "zoneB", zone_b_pos, err );
    if( zb2 < 0 ) {
        return zones_fail( 4, "recrear zoneB falló: " + err );
    }
    int at_zombie_pos = 0;
    int zombies_at_pos = 0;
    int monsters_in_b2 = 0;
    tripoint_abs_ms b2_avatar_pos;
    {
        server_zone::zone_scope s( zb2 );
        for( const monster &critter : g->all_monsters() ) {
            if( critter.pos_abs() == *zombie_abs ) {
                ++at_zombie_pos;
                if( critter.type->id == zombie_type ) {
                    ++zombies_at_pos;
                }
            }
        }
        monsters_in_b2 = bubble_monster_count();
        b2_avatar_pos = get_avatar().pos_abs();
    }
    if( at_zombie_pos != 1 || zombies_at_pos != 1 ) {
        return zones_fail( 4, "en " + pos_str( *zombie_abs ) + " hay " +
                           std::to_string( at_zombie_pos ) + " monstruos (" +
                           std::to_string( zombies_at_pos ) + " " + zombie_type.str() +
                           "), se esperaba exactamente 1" );
    }
    std::printf( "[zones-selftest] step 4/11 OK zombie_at=%s type=%s monsters_at_pos=1 "
                 "zoneB_monsters_before=%d after=%d zoneB_avatar_before=%s after=%s\n",
                 pos_str( *zombie_abs ).c_str(), zombie_type.c_str(), monsters_in_b, monsters_in_b2,
                 pos_str( b_avatar_pos ).c_str(), pos_str( b2_avatar_pos ).c_str() );
    std::fflush( stdout );

    // Zone B's avatar is controlled by nobody and, unlike the anchor's
    // placeholder, the engine does not heal it (step() only heals the avatar
    // named placeholder_avatar_name). If it died during steps 5-6,
    // game::is_game_over() would take the engine's death path (bury_screen(),
    // review I4) or step_all() would return false: steps 5-6 would then fail
    // for a reason that has nothing to do with the clock, depending on how
    // many monsters the new world happened to spawn around zone B. So the
    // test makes zone B deterministic:
    //  - once, before step 5: remove every monster of zone B's bubble (the
    //    step-4 zombie included), so the result does not depend on world
    //    generation;
    //  - before every call: full HP (covers anything that still reaches it
    //    during the 120 turns: NPCs, spawns) and set_moves( 0 ), so its moves
    //    do not grow without bound and are a per-call signal: after a call
    //    they are > 0 if and only if zone B ran avatar::process_turn() in it.
    const auto reset_zone_b_avatar = [zb2]() {
        server_zone::zone_scope s( zb2 );
        avatar &ub = get_avatar();
        for( const bodypart_id &bp : ub.get_all_body_parts() ) {
            ub.set_part_hp_cur( bp, ub.get_part_hp_max( bp ) );
        }
        ub.set_moves( 0 );
    };
    const auto zone_b_moves = [zb2]() {
        server_zone::zone_scope s( zb2 );
        return get_avatar().get_moves();
    };
    int zone_b_cleared_monsters = 0;
    {
        server_zone::zone_scope s( zb2 );
        zone_b_cleared_monsters = bubble_monster_count();
        g->clear_zombies();
    }

    // 5. One shared calendar (Review Focus 4): with zones 0 and B alive, 60
    // step_all() calls advance calendar::turn by exactly 60, not 60 per zone,
    // and every call processes zone B too.
    step = 5;
    int b_moves_min = std::numeric_limits<int>::max();
    const int turn_before_all = to_turn<int>( calendar::turn );
    for( int i = 1; i <= 60; ++i ) {
        reset_zone_b_avatar();
        if( !server_zone::step_all() ) {
            return zones_fail( 5, "step_all() devolvió false en la llamada " + std::to_string( i ) );
        }
        if( g.get() != g0 ) {
            return zones_fail( 5, "tras step_all() g no es la zona ancla (llamada " +
                               std::to_string( i ) + ")" );
        }
        const int b_moves = zone_b_moves();
        if( b_moves <= 0 ) {
            return zones_fail( 5, "step_all() no procesó la zona B en la llamada " +
                               std::to_string( i ) + " (moves del avatar de B = " +
                               std::to_string( b_moves ) + ", se esperaba > 0)" );
        }
        b_moves_min = std::min( b_moves_min, b_moves );
    }
    const int delta_all = to_turn<int>( calendar::turn ) - turn_before_all;
    if( delta_all != 60 ) {
        return zones_fail( 5, "60 step_all() con " + std::to_string( server_zone::count() ) +
                           " zonas avanzaron el calendario " + std::to_string( delta_all ) +
                           " turnos: " + std::to_string( delta_all ) + " != 60" );
    }
    std::printf( "[zones-selftest] step 5/11 OK zones=%d step_all_calls=60 turn_delta=%d "
                 "zoneB_processed_every_call=yes zoneB_min_moves_after_call=%d "
                 "zoneB_cleared_monsters=%d\n", server_zone::count(), delta_all, b_moves_min,
                 zone_b_cleared_monsters );
    std::fflush( stdout );

    // 6. step() still processes only the current zone (zone 0 here, outside
    // any zone_scope) and advances exactly one turn per call: zone B is not
    // processed (its avatar's moves stay at 0).
    step = 6;
    const int turn_before_step = to_turn<int>( calendar::turn );
    for( int i = 1; i <= 60; ++i ) {
        reset_zone_b_avatar();
        if( !server_world::step() ) {
            return zones_fail( 6, "step() devolvió false en la llamada " + std::to_string( i ) );
        }
        const int b_moves = zone_b_moves();
        if( b_moves != 0 ) {
            return zones_fail( 6, "step() sobre la zona 0 procesó la zona B en la llamada " +
                               std::to_string( i ) + " (moves del avatar de B = " +
                               std::to_string( b_moves ) + ")" );
        }
    }
    const int delta_step = to_turn<int>( calendar::turn ) - turn_before_step;
    if( delta_step != 60 ) {
        return zones_fail( 6, "60 step() sobre la zona 0 avanzaron el calendario " +
                           std::to_string( delta_step ) + " turnos: " + std::to_string( delta_step ) +
                           " != 60" );
    }
    if( g.get() != g0 ) {
        return zones_fail( 6, "tras step() g no es la zona ancla" );
    }
    std::printf( "[zones-selftest] step 6/11 OK step_calls=60 turn_delta=%d "
                 "zoneB_processed=no turn=%d\n", delta_step, to_turn<int>( calendar::turn ) );
    std::fflush( stdout );

    // 7. Independence: one mon_zombie 6 tiles from the avatar of each zone,
    // 60 step_all(); each zombie moved and neither zone holds the other's
    // zombie (by address in its creature tracker and by absolute position).
    // Both bubbles are cleared first so only these two zombies are involved
    // (zone B's avatar is still healed and set to 0 moves before each call).
    step = 7;
    int zone0_cleared = 0;
    int zone_b_cleared_again = 0;
    std::optional<zone_zombie> zombie_a;
    std::optional<zone_zombie> zombie_b;
    {
        zone0_cleared = bubble_monster_count();
        g->clear_zombies();
        zombie_a = place_zombie_at_distance( 6 );
    }
    {
        server_zone::zone_scope s( zb2 );
        zone_b_cleared_again = bubble_monster_count();
        g->clear_zombies();
        zombie_b = place_zombie_at_distance( 6 );
    }
    if( !zombie_a || !zombie_b ) {
        return zones_fail( 7, std::string( "no se pudo colocar el mon_zombie a 6 casillas en la zona " ) +
                           ( !zombie_a ? "0" : "B" ) );
    }
    // Sounds left in the process-global sounds:: buffer after each step_all()
    // (bubble coordinates of the zone processed last, consumed by the zone
    // processed first in the next call).
    std::size_t leftover_sounds_total = 0;
    std::size_t leftover_sounds_max = 0;
    for( int i = 1; i <= 60; ++i ) {
        reset_zone_b_avatar();
        if( !server_zone::step_all() ) {
            return zones_fail( 7, "step_all() devolvió false en la llamada " + std::to_string( i ) );
        }
        const std::size_t left = sounds::get_monster_sounds().first.size();
        leftover_sounds_total += left;
        leftover_sounds_max = std::max( leftover_sounds_max, left );
    }
    const std::optional<tripoint_abs_ms> a_now = tracked_pos( zombie_a->ptr );
    int zone0_has_b = 0;
    int zone0_live_monsters = 0;
    tripoint_abs_ms u0_pos = get_avatar().pos_abs();
    std::optional<tripoint_abs_ms> b_now;
    int zone_b_has_a = 0;
    int zone_b_live_monsters = 0;
    tripoint_abs_ms ub_pos;
    {
        server_zone::zone_scope s( zb2 );
        b_now = tracked_pos( zombie_b->ptr );
        zone_b_has_a = monsters_matching( zombie_a->ptr, a_now );
        zone_b_live_monsters = bubble_monster_count();
        ub_pos = get_avatar().pos_abs();
    }
    zone0_has_b = monsters_matching( zombie_b->ptr, b_now );
    zone0_live_monsters = bubble_monster_count();
    if( !a_now || !b_now ) {
        return zones_fail( 7, std::string( "el zombi de la zona " ) + ( !a_now ? "0" : "B" ) +
                           " ya no está en el creature tracker de su propia zona" );
    }
    if( zone0_has_b != 0 || zone_b_has_a != 0 ) {
        return zones_fail( 7, "una zona contiene el zombi de la otra: zona 0 tiene " +
                           std::to_string( zone0_has_b ) + " (zombi de B en " + pos_str( *b_now ) +
                           "), zona B tiene " + std::to_string( zone_b_has_a ) + " (zombi de 0 en " +
                           pos_str( *a_now ) + ")" );
    }
    if( *a_now == zombie_a->start || *b_now == zombie_b->start ) {
        return zones_fail( 7, std::string( "el zombi de la zona " ) +
                           ( *a_now == zombie_a->start ? "0" : "B" ) + " no se movió en 60 turnos" );
    }
    std::printf( "[zones-selftest] step 7/11 OK zone0_zombie %s -> %s dist_to_own_avatar %d -> %d | "
                 "zoneB_zombie %s -> %s dist_to_own_avatar %d -> %d | cross_found=0/0 "
                 "live_monsters zone0=%d zoneB=%d cleared zone0=%d zoneB=%d "
                 "sounds_left_after_step_all total=%zu max=%zu\n",
                 pos_str( zombie_a->start ).c_str(), pos_str( *a_now ).c_str(),
                 rl_dist( zombie_a->start, u0_pos ), rl_dist( *a_now, u0_pos ),
                 pos_str( zombie_b->start ).c_str(), pos_str( *b_now ).c_str(),
                 rl_dist( zombie_b->start, ub_pos ), rl_dist( *b_now, ub_pos ),
                 zone0_live_monsters, zone_b_live_monsters, zone0_cleared, zone_b_cleared_again,
                 leftover_sounds_total, leftover_sounds_max );
    std::fflush( stdout );

    // 7b. Sound isolation: a loud sound emitted in zone B, at the bubble tile
    // where zone 0's zombie stands in zone 0's bubble, must not reach zone 0's
    // zombie. The sounds:: buffers are process globals keyed by bubble
    // coordinates; without the cut at zone boundaries in step_all(), zone 0
    // (processed first) would consume it and its zombie would wander towards
    // it (hear_sound() sets wandf to about the volume).
    {
        monster *za = find_tracked_monster( zombie_a->ptr );
        if( za == nullptr ) {
            return zones_fail( 7, "el zombi de la zona 0 desapareció antes de la prueba de sonido" );
        }
        const tripoint_bub_ms phantom_at = get_map().get_bub( za->pos_abs() );
        za->wandf = 0;
        {
            server_zone::zone_scope s( zb2 );
            sounds::sound( phantom_at, 150, sounds::sound_t::combat, "zones-selftest phantom", false );
        }
        reset_zone_b_avatar();
        if( !server_zone::step_all() ) {
            return zones_fail( 7, "step_all() devolvió false en la prueba de sonido" );
        }
        za = find_tracked_monster( zombie_a->ptr );
        const int wandf_a = za == nullptr ? -1 : za->wandf;
        int wandf_b = -1;
        {
            server_zone::zone_scope s( zb2 );
            if( const monster *zb_m = find_tracked_monster( zombie_b->ptr ) ) {
                wandf_b = zb_m->wandf;
            }
        }
        const server_zone::boundary_stats bs = server_zone::get_boundary_stats();
        if( wandf_a >= 60 ) {
            return zones_fail( 7, "la zona 0 oyó un sonido emitido en la zona B: su zombi tiene wandf=" +
                               std::to_string( wandf_a ) + " tras un sonido de volumen 150 en la casilla de burbuja " +
                               "(" + std::to_string( phantom_at.x() ) + "," + std::to_string( phantom_at.y() ) +
                               ") (sonido fantasma entre zonas)" );
        }
        std::printf( "[zones-selftest] step 7b/11 OK phantom_sound_from_zoneB heard_by_zone0_zombie=no "
                     "(wandf zone0=%d zoneB=%d) boundary_stats boundaries=%lld with_sounds=%lld "
                     "sound_events_dropped=%lld\n", wandf_a, wandf_b,
                     static_cast<long long>( bs.boundaries ), static_cast<long long>( bs.boundaries_with_sounds ),
                     static_cast<long long>( bs.sound_events_dropped ) );
        std::fflush( stdout );
    }

    // Report (no assertion): per-instance state that the engine keeps in each
    // game and that is NOT shared between zones, after the 60+ turns of
    // steps 5-7. Only zone 0's copy reaches the save (master.gsav / the
    // anchor's .sav).
    {
        const auto factions_json = []() {
            std::ostringstream out;
            JsonOut jsout( out );
            g->faction_manager_ptr->serialize( jsout );
            return out.str();
        };
        const auto globals_json = []() {
            std::ostringstream out;
            JsonOut jsout( out );
            jsout.start_object();
            get_globals().serialize( jsout );
            jsout.end_object();
            return out.str();
        };
        const auto unique_npcs_json = []() {
            std::ostringstream out;
            g->serialize_json( out );
            const std::string all = out.str();
            const std::size_t at = all.rfind( "\"unique_npcs\"" );
            std::string tail = at == std::string::npos ? std::string() : all.substr( at );
            tail.erase( std::remove_if( tail.begin(), tail.end(), []( unsigned char ch ) {
                return std::isspace( ch ) != 0;
            } ), tail.end() );
            return tail;
        };
        const std::string fa0 = factions_json();
        const std::string gl0 = globals_json();
        const std::size_t gl0_n = get_globals().get_global_values().size();
        const std::string un0 = unique_npcs_json();
        std::string fab;
        std::string glb;
        std::size_t glb_n = 0;
        std::string unb;
        {
            server_zone::zone_scope s( zb2 );
            fab = factions_json();
            glb = globals_json();
            glb_n = get_globals().get_global_values().size();
            unb = unique_npcs_json();
        }
        const auto diff = []( const std::string & a, const std::string & b ) {
            if( a == b ) {
                return std::string( "equal=yes bytes=" ) + std::to_string( a.size() );
            }
            std::size_t i = 0;
            while( i < a.size() && i < b.size() && a[i] == b[i] ) {
                ++i;
            }
            const std::size_t from = i > 40 ? i - 40 : 0;
            return "equal=no bytes zone0=" + std::to_string( a.size() ) + " zoneB=" +
                   std::to_string( b.size() ) + " first_diff_at=" + std::to_string( i ) + " zone0[...]=\"" +
                   a.substr( from, 100 ) + "\" zoneB[...]=\"" + b.substr( from, 100 ) + "\"";
        };
        std::printf( "[zones-selftest] report factions %s\n", diff( fa0, fab ).c_str() );
        std::printf( "[zones-selftest] report eoc_global_vars entries zone0=%zu zoneB=%zu %s\n", gl0_n,
                     glb_n, diff( gl0, glb ).c_str() );
        std::printf( "[zones-selftest] report unique_npcs %s\n", diff( un0, unb ).c_str() );
        std::fflush( stdout );
    }

    // 8. Unique ids across the process (Review Focus 3, TRAP 2): every
    // character id (both avatars, active NPCs, one new NPC per zone), item uid
    // and mission id handed out by the two zones is distinct, AND the counters
    // that zone 0 persists to master.gsav are above all of them (Ruling 2:
    // after a restart, counters start from master.gsav and must not hand out
    // an id that already exists in the world).
    step = 8;
    std::vector<zone_ids> all_ids;
    all_ids.push_back( collect_zone_ids( "zone0" ) );
    {
        server_zone::zone_scope s( zb2 );
        all_ids.push_back( collect_zone_ids( "zoneB" ) );
    }
    const server_zone::id_counters persisted = server_zone::peek_ids();
    std::map<int, std::string> seen_characters;
    std::map<std::int64_t, int> seen_items;
    std::map<int, int> seen_missions;
    int max_character = 0;
    std::int64_t max_item = 0;
    int max_mission = 0;
    std::size_t n_characters = 0;
    std::size_t n_items = 0;
    for( std::size_t z = 0; z < all_ids.size(); ++z ) {
        for( const std::pair<int, std::string> &c : all_ids[z].characters ) {
            const auto ins = seen_characters.emplace( c.first, c.second );
            if( !ins.second ) {
                return zones_fail( 8, "character_id " + std::to_string( c.first ) + " repetido: " +
                                   ins.first->second + " y " + c.second );
            }
            max_character = std::max( max_character, c.first );
            ++n_characters;
        }
        for( const std::int64_t uid : all_ids[z].item_uids ) {
            if( uid == 0 ) {
                continue;
            }
            const auto ins = seen_items.emplace( uid, static_cast<int>( z ) );
            if( !ins.second ) {
                return zones_fail( 8, "item uid " + std::to_string( uid ) + " repetido (zonas " +
                                   std::to_string( ins.first->second ) + " y " + std::to_string( z ) + ")" );
            }
            max_item = std::max( max_item, uid );
            ++n_items;
        }
        for( const int mid : all_ids[z].mission_ids ) {
            if( !seen_missions.emplace( mid, static_cast<int>( z ) ).second ) {
                return zones_fail( 8, "mission id " + std::to_string( mid ) + " repetido entre zonas" );
            }
            max_mission = std::max( max_mission, mid );
        }
    }
    if( persisted.next_npc_id <= max_character || persisted.next_item_uid <= max_item ||
        persisted.next_mission_id <= max_mission ) {
        return zones_fail( 8, "los contadores que la zona 0 guarda en master.gsav (" +
                           ids_str( persisted ) + ") no superan los ids ya repartidos (max character_id=" +
                           std::to_string( max_character ) + " item_uid=" + std::to_string( max_item ) +
                           " mission=" + std::to_string( max_mission ) +
                           "): tras reiniciar se repetirían ids (Ruling 2)" );
    }
    std::printf( "[zones-selftest] step 8/11 OK character_ids=%zu distinct (zone0.avatar=%d "
                 "zoneB.avatar=%d zone0.new_npc=%d zoneB.new_npc=%d) item_uids=%zu distinct "
                 "missions=%zu distinct | persisted(zone0) %s > max character=%d item_uid=%lld "
                 "mission=%d\n", n_characters, all_ids[0].characters.front().first,
                 all_ids[1].characters.front().first, all_ids[0].characters.back().first,
                 all_ids[1].characters.back().first, n_items, seen_missions.size(),
                 ids_str( persisted ).c_str(), max_character, static_cast<long long>( max_item ),
                 max_mission );
    std::fflush( stdout );

    // 9. Shared world: a terrain change made in one zone is in MAPBUFFER and
    // is read from the other zone (whose bubble does not cover that tile),
    // both directions.
    step = 9;
    const auto mark_tile = []( tripoint_abs_ms & where, ter_str_id & what ) {
        map &here = get_map();
        const tripoint_bub_ms u_pos = get_avatar().pos_bub();
        for( const tripoint_bub_ms &p : closest_points_first( u_pos, 8 ) ) {
            if( rl_dist( p, u_pos ) >= 3 && p.z() == u_pos.z() && good_start_tile( here, p ) ) {
                what = here.ter( p ) == ter_t_metal_floor.id() ? ter_t_rock_floor : ter_t_metal_floor;
                if( !here.ter_set( p, what.id() ) ) {
                    return false;
                }
                where = here.get_abs( p );
                here.save();
                return true;
            }
        }
        return false;
    };
    // Terrain at `where` read straight from the shared MAPBUFFER, plus whether
    // the bubble of the zone in `g` covers it.
    const auto read_mapbuffer = []( const tripoint_abs_ms & where, bool & covered ) {
        covered = get_map().inbounds( where );
        tripoint_abs_sm sm;
        point_sm_ms local;
        std::tie( sm, local ) = project_remain<coords::sm>( where );
        submap *const smp = MAPBUFFER.lookup_submap( sm );
        return smp == nullptr ? ter_str_id::NULL_ID().id() : smp->get_ter( local );
    };
    tripoint_abs_ms mark_a;
    ter_str_id ter_a;
    if( !mark_tile( mark_a, ter_a ) ) {
        return zones_fail( 9, "no se pudo cambiar el terreno junto al avatar de la zona 0" );
    }
    tripoint_abs_ms mark_b;
    ter_str_id ter_b;
    bool b_marked = false;
    bool b_covers_a = true;
    ter_id a_seen_from_b;
    {
        server_zone::zone_scope s( zb2 );
        a_seen_from_b = read_mapbuffer( mark_a, b_covers_a );
        b_marked = mark_tile( mark_b, ter_b );
    }
    if( !b_marked ) {
        return zones_fail( 9, "no se pudo cambiar el terreno junto al avatar de la zona B" );
    }
    bool a_covers_b = true;
    const ter_id b_seen_from_a = read_mapbuffer( mark_b, a_covers_b );
    if( a_seen_from_b != ter_a.id() ) {
        return zones_fail( 9, "la zona B lee en MAPBUFFER " + a_seen_from_b.id().str() + " en " +
                           pos_str( mark_a ) + ", la zona 0 puso " + ter_a.str() );
    }
    if( b_seen_from_a != ter_b.id() ) {
        return zones_fail( 9, "la zona 0 lee en MAPBUFFER " + b_seen_from_a.id().str() + " en " +
                           pos_str( mark_b ) + ", la zona B puso " + ter_b.str() );
    }
    std::printf( "[zones-selftest] step 9/11 OK zone0 set %s at %s -> zoneB reads %s via MAPBUFFER "
                 "(zoneB bubble covers it=%s) | zoneB set %s at %s -> zone0 reads %s via MAPBUFFER "
                 "(zone0 bubble covers it=%s)\n", ter_a.c_str(), pos_str( mark_a ).c_str(),
                 a_seen_from_b.id().c_str(), b_covers_a ? "yes" : "no", ter_b.c_str(),
                 pos_str( mark_b ).c_str(), b_seen_from_a.id().c_str(), a_covers_b ? "yes" : "no" );
    std::fflush( stdout );

    // 10. Weather. Report: what the engine would compute for each zone at its
    // own avatar position now (the per-zone drift without a policy), and the
    // zones' weather after all the turns so far under the default policy.
    // Assertions (the policy is adopted, so it is validated): under
    // copy_anchor both zones have the same world weather; after making zone
    // B's weather differ, one turn under per_zone keeps the difference (the
    // check below is not vacuous) and one turn under copy_anchor removes it.
    step = 10;
    struct weather_view {
        std::string id;
        double temp_c = 0;
        int windspeed = 0;
        int winddirection = 0;
        int nextweather = 0;
        bool operator==( const weather_view &o ) const {
            return id == o.id && temp_c == o.temp_c && windspeed == o.windspeed &&
                   winddirection == o.winddirection && nextweather == o.nextweather;
        }
        std::string str() const {
            return id + " " + std::to_string( temp_c ) + "C wind=" + std::to_string( windspeed ) + "@" +
                   std::to_string( winddirection ) + " next_change_turn=" + std::to_string( nextweather );
        }
    };
    const auto zone_weather = []() {
        const weather_manager &w = get_weather();
        return weather_view{ w.weather_id.str(), units::to_celsius( w.temperature ), w.windspeed,
                             w.winddirection, to_turn<int>( w.nextweather ) };
    };
    // The engine's own result for the avatar's position of the zone in `g`.
    const auto engine_weather = []() {
        const weather_generator &gen = get_weather().get_cur_weather_gen();
        const w_point p = gen.get_weather( get_avatar().pos_abs(), calendar::turn, g->get_seed() );
        return weather_view{ gen.get_weather_conditions( p ).str(), units::to_celsius( p.temperature ),
                             static_cast<int>( p.windpower ), p.winddirection, 0 };
    };
    const weather_view w0 = zone_weather();
    const weather_view e0 = engine_weather();
    weather_view wb;
    weather_view eb;
    {
        server_zone::zone_scope s( zb2 );
        wb = zone_weather();
        eb = engine_weather();
    }
    std::printf( "[zones-selftest] report weather engine_at_own_position zone0={%s} zoneB={%s} "
                 "differ=%s\n", e0.str().c_str(), eb.str().c_str(), e0 == eb ? "no" : "yes" );
    std::printf( "[zones-selftest] report weather after_turns zone0={%s} zoneB={%s}\n",
                 w0.str().c_str(), wb.str().c_str() );
    std::fflush( stdout );
    if( server_zone::get_weather_policy() != server_zone::weather_policy::copy_anchor ) {
        return zones_fail( 10, "la política de clima por defecto no es copy_anchor" );
    }
    if( !( w0 == wb ) ) {
        return zones_fail( 10, "con copy_anchor el clima diverge: zona 0 {" + w0.str() + "} zona B {" +
                           wb.str() + "}" );
    }
    {
        server_zone::zone_scope s( zb2 );
        weather_manager &w = get_weather();
        w.temperature = units::from_celsius( units::to_celsius( w.temperature ) + 15.0 );
        w.windspeed += 9;
        w.nextweather = calendar::turn + 1_days;
    }
    server_zone::set_weather_policy( server_zone::weather_policy::per_zone );
    reset_zone_b_avatar();
    if( !server_zone::step_all() ) {
        return zones_fail( 10, "step_all() devolvió false (per_zone)" );
    }
    const weather_view w0_pz = zone_weather();
    weather_view wb_pz;
    {
        server_zone::zone_scope s( zb2 );
        wb_pz = zone_weather();
    }
    server_zone::set_weather_policy( server_zone::weather_policy::copy_anchor );
    if( w0_pz == wb_pz ) {
        return zones_fail( 10, "con per_zone y el clima de B alterado las zonas siguen iguales: la "
                           "comprobación de copy_anchor no demostraría nada" );
    }
    reset_zone_b_avatar();
    if( !server_zone::step_all() ) {
        return zones_fail( 10, "step_all() devolvió false (copy_anchor)" );
    }
    const weather_view w0_ca = zone_weather();
    weather_view wb_ca;
    {
        server_zone::zone_scope s( zb2 );
        wb_ca = zone_weather();
    }
    if( !( w0_ca == wb_ca ) ) {
        return zones_fail( 10, "copy_anchor no igualó el clima: zona 0 {" + w0_ca.str() + "} zona B {" +
                           wb_ca.str() + "}" );
    }
    std::printf( "[zones-selftest] step 10/11 OK policy=copy_anchor equal_after_turns=yes | "
                 "zoneB perturbed: per_zone 1 turn -> zone0={%s} zoneB={%s} (differ) ; copy_anchor 1 turn "
                 "-> equal {%s}\n", w0_pz.str().c_str(), wb_pz.str().c_str(), wb_ca.str().c_str() );
    std::fflush( stdout );

    // 10b. Weather-change side effects in a zone that copies the anchor's
    // weather. The engine's update_weather() dirties the transparency/seen
    // caches when sight_penalty changes and reactivates EOCs when the type
    // changes; under copy_anchor zone B never runs that branch itself, so
    // step_all() must replay it. Observable: the transparency cache of zone B
    // at an outdoor open tile far from its avatar (open air * sight_penalty)
    // must follow the new weather after one step_all(); plus the server's own
    // replay counters.
    {
        const weather_type_id old_type = get_weather().weather_id;
        const weather_type_id fog( "fog" );
        const weather_type_id sunny( "sunny" );
        const weather_type_id target = old_type.is_valid() &&
                                       old_type->sight_penalty == fog->sight_penalty ? sunny : fog;
        std::optional<tripoint_bub_ms> ref;
        float ref_before = 0.0f;
        {
            server_zone::zone_scope s( zb2 );
            map &here = get_map();
            const tripoint_bub_ms u_pos = get_avatar().pos_bub();
            for( int x = 0; x < MAPSIZE_X && !ref; ++x ) {
                for( int y = 0; y < MAPSIZE_Y && !ref; ++y ) {
                    const tripoint_bub_ms p( x, y, u_pos.z() );
                    if( rl_dist( p, u_pos ) >= 30 && here.is_outside( p ) && here.ter( p ).obj().transparent &&
                        here.furn( p ).obj().transparent && !here.has_field_at( p ) && !here.veh_at( p ) ) {
                        ref = p;
                    }
                }
            }
            if( ref ) {
                ref_before = here.get_cache_ref( ref->z() ).transparency_cache[ref->x()][ref->y()];
            }
        }
        if( !ref ) {
            return zones_fail( 10, "no hay casilla exterior despejada en la zona B para la prueba de cachés" );
        }
        const server_zone::boundary_stats stats_before = server_zone::get_boundary_stats();
        {
            weather_manager &w = get_weather();
            w.weather_override = target;
            w.nextweather = calendar::turn;
        }
        reset_zone_b_avatar();
        if( !server_zone::step_all() ) {
            return zones_fail( 10, "step_all() devolvió false (cambio de clima forzado)" );
        }
        get_weather().weather_override = WEATHER_NULL;
        const weather_type_id zone0_type = get_weather().weather_id;
        weather_type_id zone_b_type;
        float ref_after = 0.0f;
        {
            server_zone::zone_scope s( zb2 );
            zone_b_type = get_weather().weather_id;
            ref_after = get_map().get_cache_ref( ref->z() ).transparency_cache[ref->x()][ref->y()];
        }
        const server_zone::boundary_stats stats_after = server_zone::get_boundary_stats();
        const float expected = LIGHT_TRANSPARENCY_OPEN_AIR * target->sight_penalty;
        const std::string detail = "zone0 " + old_type.str() + " -> " + zone0_type.str() + ", zoneB -> " +
                                   zone_b_type.str() + ", zoneB transparency at (" + std::to_string( ref->x() ) + "," +
                                   std::to_string( ref->y() ) + ") " + std::to_string( ref_before ) + " -> " +
                                   std::to_string( ref_after ) + " (expected " + std::to_string( expected ) +
                                   "), replays sight " + std::to_string( stats_after.weather_sight_replays -
                                           stats_before.weather_sight_replays ) + " eoc " +
                                   std::to_string( stats_after.weather_eoc_reactivations -
                                                   stats_before.weather_eoc_reactivations );
        if( zone0_type != target || zone_b_type != target ) {
            return zones_fail( 10, "el cambio de clima forzado no llegó a las dos zonas: " + detail );
        }
        if( std::abs( ref_after - expected ) > expected * 1e-4f ) {
            return zones_fail( 10, "los cachés de transparencia de la zona B no siguieron el cambio de "
                               "sight_penalty: " + detail );
        }
        if( stats_after.weather_eoc_reactivations <= stats_before.weather_eoc_reactivations ) {
            return zones_fail( 10, "process_reactivate() no se ejecutó en la zona B al cambiar el clima: " +
                               detail );
        }
        std::printf( "[zones-selftest] step 10b/11 OK weather change side effects replayed in zoneB: %s\n",
                     detail.c_str() );
        std::fflush( stdout );
    }

    step = 11;
    // 11a. Lost zone (fix round 1, Important #1): a third zone C whose
    // reload fails after a correct save (test hook) is freed and unregistered;
    // the disk result is still reported as OK, zone_scope / step_all() no
    // longer reach it and zones 0 and B keep working.
    {
        const tripoint_abs_ms zone_c_pos = u0->pos_abs() + tripoint_rel_ms( 0, 480, 0 );
        const server_zone::zone_id zc = server_zone::create( "zoneC", zone_c_pos, err );
        if( zc < 0 ) {
            return zones_fail( 11, "create( zoneC ) falló: " + err );
        }
        server_zone::testing::fail_next_reload( zc );
        const server_zone::save_report rep = server_zone::save_all();
        game *inside_c = nullptr;
        {
            server_zone::zone_scope s( zc );
            inside_c = g.get();
        }
        if( !rep.disk_ok || rep.lost_zones.size() != 1 || rep.lost_zones.front() != zc ) {
            return zones_fail( 11, "save_all con la recarga de C forzada a fallar devolvió disk_ok=" +
                               std::string( rep.disk_ok ? "yes" : "no" ) + " lost=" + std::to_string(
                                   rep.lost_zones.size() ) + " err=\"" + rep.err + "\"" );
        }
        if( server_zone::count() != 2 || server_zone::get( zc ) != nullptr ||
            server_zone::get( zb2 ) == nullptr || g.get() != g0 || inside_c != g0 ) {
            return zones_fail( 11, "la zona C perdida sigue alcanzable o el registro quedó mal: count=" +
                               std::to_string( server_zone::count() ) + " get(C)=" + ( server_zone::get( zc ) ? "no nulo" :
                                       "nulo" ) + " zone_scope(C) " + ( inside_c == g0 ? "deja la zona 0" : "cambió g" ) );
        }
        reset_zone_b_avatar();
        const int turn_before_c = to_turn<int>( calendar::turn );
        if( !server_zone::step_all() ) {
            return zones_fail( 11, "step_all() devolvió false tras perder la zona C" );
        }
        const int b_moves = zone_b_moves();
        const int c_delta = to_turn<int>( calendar::turn ) - turn_before_c;
        if( b_moves <= 0 || c_delta != 1 ) {
            return zones_fail( 11, "tras perder la zona C, step_all() avanzó " + std::to_string( c_delta ) +
                               " turnos y la zona B tiene moves=" + std::to_string( b_moves ) );
        }
        std::printf( "[zones-selftest] step 11a/11 OK lost zone: save_all disk_ok=yes lost=[%d] err=\"%s\" | "
                     "count=%d get(C)=null zone_scope(C) keeps zone 0 | step_all after: turn +%d, zoneB processed "
                     "(moves=%d)\n", zc, rep.err.c_str(), server_zone::count(), c_delta, b_moves );
        std::fflush( stdout );
    }

    // 11a-2. Lost zone through the post-load check (fix round 2): a zone D at
    // C's former place reloads from a fresh map, and after game::load_map()
    // one submap of its bubble is reported missing from MAPBUFFER (test hook:
    // the real cause, map::loadn() failing to generate a quad, cannot be
    // provoked from outside). The error names that submap, D is freed and
    // unregistered, the disk result is OK and zones 0 and B keep working.
    {
        const tripoint_abs_ms zone_d_pos = u0->pos_abs() + tripoint_rel_ms( 0, 480, 0 );
        const server_zone::zone_id zd = server_zone::create( "zoneD", zone_d_pos, err );
        if( zd < 0 ) {
            return zones_fail( 11, "create( zoneD ) falló: " + err );
        }
        tripoint_abs_sm missing_sm;
        {
            server_zone::zone_scope s( zd );
            missing_sm = get_map().get_abs_sub() + point( HALF_MAPSIZE, HALF_MAPSIZE );
        }
        server_zone::testing::fail_submap_check( zd, missing_sm );
        const server_zone::save_report rep = server_zone::save_all();
        game *inside_d = nullptr;
        {
            server_zone::zone_scope s( zd );
            inside_d = g.get();
        }
        if( !rep.disk_ok || rep.lost_zones.size() != 1 || rep.lost_zones.front() != zd ||
            rep.err.find( missing_sm.to_string() ) == std::string::npos ) {
            return zones_fail( 11, "save_all con el submapa " + missing_sm.to_string() +
                               " de D ausente tras recargar devolvió disk_ok=" + std::string( rep.disk_ok ? "yes" :
                                       "no" ) + " lost=" + std::to_string( rep.lost_zones.size() ) + " err=\"" + rep.err + "\"" );
        }
        if( server_zone::count() != 2 || server_zone::get( zd ) != nullptr ||
            server_zone::get( zb2 ) == nullptr || g.get() != g0 || inside_d != g0 ) {
            return zones_fail( 11, "la zona D perdida sigue alcanzable o el registro quedó mal: count=" +
                               std::to_string( server_zone::count() ) );
        }
        reset_zone_b_avatar();
        const int turn_before_d = to_turn<int>( calendar::turn );
        if( !server_zone::step_all() ) {
            return zones_fail( 11, "step_all() devolvió false tras perder la zona D" );
        }
        const int b_moves = zone_b_moves();
        const int d_delta = to_turn<int>( calendar::turn ) - turn_before_d;
        if( b_moves <= 0 || d_delta != 1 ) {
            return zones_fail( 11, "tras perder la zona D, step_all() avanzó " + std::to_string( d_delta ) +
                               " turnos y la zona B tiene moves=" + std::to_string( b_moves ) );
        }
        std::printf( "[zones-selftest] step 11a-2/11 OK lost zone (post-load MAPBUFFER check): save_all "
                     "disk_ok=yes lost=[%d] err=\"%s\" | count=%d get(D)=null zone_scope(D) keeps zone 0 | "
                     "step_all after: turn +%d, zoneB processed (moves=%d)\n", zd, rep.err.c_str(),
                     server_zone::count(), d_delta, b_moves );
        std::fflush( stdout );
    }

    // raise_ids(), directly: below the counters it changes nothing, above it
    // sets them exactly.
    {
        const server_zone::id_counters c0 = server_zone::peek_ids();
        server_zone::raise_ids( server_zone::id_counters{ c0.next_npc_id - 1, c0.next_mission_id - 1,
                                c0.next_item_uid - 1 } );
        const server_zone::id_counters c1 = server_zone::peek_ids();
        server_zone::raise_ids( server_zone::id_counters{ c0.next_npc_id + 3, c0.next_mission_id + 3,
                                c0.next_item_uid + 3 } );
        const server_zone::id_counters c2 = server_zone::peek_ids();
        if( c1.next_npc_id != c0.next_npc_id || c1.next_mission_id != c0.next_mission_id ||
            c1.next_item_uid != c0.next_item_uid || c2.next_npc_id != c0.next_npc_id + 3 ||
            c2.next_mission_id != c0.next_mission_id + 3 || c2.next_item_uid != c0.next_item_uid + 3 ) {
            return zones_fail( 11, "raise_ids: " + ids_str( c0 ) + " -> por debajo " + ids_str( c1 ) +
                               " -> por encima +3 " + ids_str( c2 ) );
        }
        std::printf( "[zones-selftest] raise_ids unit OK: %s -> below: %s -> above +3: %s\n",
                     ids_str( c0 ).c_str(), ids_str( c1 ).c_str(), ids_str( c2 ).c_str() );
        std::fflush( stdout );
    }

    // 11. Save and reload with two zones (Task 4). A persistence marker per
    // zone (a terrain change and a mon_zombie with a unique name at known
    // absolute positions), the zone avatars written to a file BEFORE
    // master.gsav (Ruling 2), server_zone::save_all(), and the counting proof
    // that saving neither loses nor duplicates zone B's creatures (the
    // population of B, live + pending horde entities, is the same multiset of
    // (type, position, name) before and after). Then shutdown() and a fresh
    // process (--zones-selftest-phase2) reloads from disk and checks.
    // Zone B's avatar on a vehicle first (best effort, fix round 1,
    // Important #3), so the markers and the population are placed around
    // where it ends. The seat must be in the centre submap of B's bubble:
    // phase 2 recreates the bubble centred on the saved avatar's submap and
    // must get the same bubble.
    bool vehicle_covered = false;
    std::string vehicle_note;
    {
        server_zone::zone_scope s( zb2 );
        map &here = get_map();
        avatar &ub = get_avatar();
        const tripoint_abs_sm centre_sm = here.get_abs_sub() + point( HALF_MAPSIZE, HALF_MAPSIZE );
        const vproto_id car( "car" );
        vehicle *veh = nullptr;
        if( car.is_valid() ) {
            const tripoint_bub_ms from = ub.pos_bub();
            for( const tripoint_bub_ms &p : closest_points_first( from, 11 ) ) {
                if( rl_dist( p, from ) < 5 || p.z() != from.z() ||
                    project_to<coords::sm>( here.get_abs( p ) ) != centre_sm || !good_start_tile( here, p ) ) {
                    continue;
                }
                veh = here.add_vehicle( car, p, 0_degrees, 0, 0 );
                if( veh != nullptr ) {
                    break;
                }
            }
        }
        if( veh == nullptr ) {
            vehicle_note = car.is_valid() ? "add_vehicle( car ) devolvió nulo en todas las casillas probadas" :
                           "no existe el prototipo 'car'";
        } else {
            std::optional<tripoint_bub_ms> seat;
            for( const vpart_reference &vp : veh->get_avail_parts( "BOARDABLE" ) ) {
                const tripoint_bub_ms sp = vp.pos_bub( here );
                if( g->is_empty( sp ) && project_to<coords::sm>( here.get_abs( sp ) ) == centre_sm ) {
                    seat = sp;
                    break;
                }
            }
            if( !seat ) {
                vehicle_note = "el coche no tiene ninguna parte BOARDABLE libre en el submapa central";
            } else {
                ub.setpos( here, *seat );
                here.board_vehicle( *seat, &ub );
                vehicle_covered = ub.in_vehicle;
                vehicle_note = vehicle_covered ? "covered" : "board_vehicle() no dejó al avatar embarcado";
            }
        }
    }
    std::optional<placed_marker> marker0 = place_zone_marker( zone0_marker_name );
    std::optional<placed_marker> marker_b;
    {
        server_zone::zone_scope s( zb2 );
        marker_b = place_zone_marker( zone_b_marker_name );
    }
    if( !marker0 || !marker_b ) {
        return zones_fail( 11, std::string( "no se pudo colocar el marcador de persistencia de la zona " ) +
                           ( !marker0 ? "0" : "B" ) );
    }
    // Zone B's population for the save (fix round 1, Important #3), so that
    // every part of save_all() is exercised: (the vehicle above), a live
    // NPC, pending horde entities (one named heavy entity, light ones, and
    // one light entity on the tile of a live monster, which only the
    // pre-materialisation in park_bubble() keeps from being dropped) and
    // several dozen live monsters. Monsters and entities stand on tiles with
    // even absolute x and y at least 3 tiles from B's avatar, so every
    // neighbour of one is free of the others (place_critter_around( 1 )
    // always finds a free tile) and the avatar's tile, where phase 2's
    // create() stands a fresh avatar before spawning, never holds one.
    int b_npc_id = 0;
    tripoint_abs_ms b_npc_pos;
    int b_placed = 0;
    tripoint_abs_ms b_collision_at;
    {
        server_zone::zone_scope s( zb2 );
        map &here = get_map();
        avatar &ub = get_avatar();
        // Live NPC near B's avatar, the way the engine adds a random NPC
        // (game::perhaps_add_random_npc: randomize, spawn_at, insert_npc) with
        // the existing "no_faction" faction (a per-zone solo faction would
        // not be persisted), then activated by load_npcs().
        const tripoint_bub_ms u_pos = ub.pos_bub();
        std::optional<tripoint_bub_ms> npc_spot;
        for( const tripoint_bub_ms &p : closest_points_first( u_pos, 8 ) ) {
            if( rl_dist( p, u_pos ) >= 3 && p.z() == u_pos.z() && good_start_tile( here, p ) ) {
                npc_spot = p;
                break;
            }
        }
        if( !npc_spot ) {
            return zones_fail( 11, "no hay casilla libre para el NPC de la zona B" );
        }
        shared_ptr_fast<npc> guy = make_shared_fast<npc>();
        guy->normalize();
        guy->randomize();
        guy->set_fac( faction_id( "no_faction" ) );
        guy->spawn_at_precise( here.get_abs( *npc_spot ) );
        overmap_buffer.insert_npc( guy );
        g->load_npcs();
        b_npc_id = guy->getID().get_value();
        std::optional<tripoint_abs_ms> npc_at;
        if( tracked_npc( b_npc_id, &npc_at ) != 1 || !npc_at ) {
            return zones_fail( 11, "el NPC de prueba no quedó activo en la zona B" );
        }
        b_npc_pos = *npc_at;
        // Free even-even tiles around B's avatar, closest first.
        std::vector<tripoint_bub_ms> tiles;
        for( const tripoint_bub_ms &p : closest_points_first( u_pos, 30 ) ) {
            const tripoint_abs_ms a = here.get_abs( p );
            if( rl_dist( p, u_pos ) >= 3 && p.z() == u_pos.z() && a.x() % 2 == 0 && a.y() % 2 == 0 &&
                good_start_tile( here, p ) ) {
                tiles.push_back( p );
            }
        }
        if( tiles.size() < 50 ) {
            return zones_fail( 11, "solo hay " + std::to_string( tiles.size() ) +
                               " casillas libres para la población de la zona B" );
        }
        std::size_t next = 0;
        // Pending horde entities, through the engine's own entry points: a
        // named heavy one (overmapbuffer::despawn_monster) and light ones
        // (overmapbuffer::spawn_monster( abs_ms, mtype )).
        {
            monster heavy( mon_zombie );
            heavy.set_pos_abs_only( here.get_abs( tiles[next++] ) );
            heavy.unique_name = zone_b_horde_name;
            overmap_buffer.despawn_monster( heavy );
        }
        for( int i = 0; i < 3; ++i ) {
            overmap_buffer.spawn_monster( here.get_abs( tiles[next++] ), mon_zombie );
        }
        // Live population.
        for( ; next < tiles.size() && b_placed < 40; ++next ) {
            if( g->place_critter_at( mon_zombie, tiles[next] ) != nullptr ) {
                if( b_placed == 0 ) {
                    b_collision_at = here.get_abs( tiles[next] );
                }
                ++b_placed;
            }
        }
        // The light entity on the tile of a live monster (the first one placed).
        overmap_buffer.spawn_monster( b_collision_at, mon_zombie );
    }
    if( b_placed < 40 ) {
        return zones_fail( 11, "solo se colocaron " + std::to_string( b_placed ) +
                           " monstruos en la zona B" );
    }
    std::vector<critter_key> b_before;
    horde_count hb_before;
    tripoint_abs_sm b_origin;
    int b_size = 0;
    int b_evolved_before = 0;
    {
        server_zone::zone_scope s( zb2 );
        // The engine evolves a monster when it is loaded (monster::on_load()
        // -> try_upgrade(): its type changes once its upgrade day has passed,
        // e.g. a mon_zombie placed now on day ~60), which save_all()'s reload
        // triggers. Run that same engine call on every live monster of B
        // first, so the snapshot holds the types the reload keeps
        // (upgrade_time is then past today and persisted). Repeated while it
        // changes anything (an upgrade may spawn new monsters).
        for( int pass = 0; pass < 4; ++pass ) {
            const std::vector<critter_key> keys_before_pass = monster_keys();
            std::vector<monster *> live;
            for( monster &critter : g->all_monsters() ) {
                live.push_back( &critter );
            }
            for( monster *m : live ) {
                m->try_upgrade( false );
            }
            const std::vector<critter_key> keys_after_pass = monster_keys();
            if( keys_after_pass == keys_before_pass ) {
                break;
            }
            for( std::size_t i = 0; i < keys_after_pass.size(); ++i ) {
                if( i >= keys_before_pass.size() || keys_after_pass[i] != keys_before_pass[i] ) {
                    ++b_evolved_before;
                }
            }
        }
        b_before = monster_keys();
        b_origin = get_map().get_abs_sub();
        b_size = get_map().getmapsize();
        hb_before = hordes_in( b_origin, b_size, zone_b_horde_name );
    }
    if( hb_before.entities < 5 || hb_before.named != 1 ) {
        return zones_fail( 11, "las entidades de horda pendientes de la zona B no quedaron en las hordas: " +
                           std::to_string( hb_before.entities ) + " (esperado >= 5), nombrada " +
                           std::to_string( hb_before.named ) );
    }
    const std::string avatar_file = zones_avatar_file( user_dir );
    const std::vector<std::pair<std::string, server_zone::zone_id>> avatar_zones = {
        { "zone0", 0 }, { "zoneB", zb2 }
    };
    if( !write_zone_avatars( avatar_file, avatar_zones, err ) ) {
        return zones_fail( 11, err );
    }
    const server_zone::id_counters ids_before_save = server_zone::peek_ids();
    {
        const server_zone::save_report rep = server_zone::save_all();
        if( !rep.ok() ) {
            return zones_fail( 11, "save_all falló: " + rep.err );
        }
    }
    if( g.get() != g0 ) {
        return zones_fail( 11, "tras save_all() g no es la zona ancla" );
    }
    std::vector<critter_key> b_after;
    horde_count hb_after;
    std::optional<tripoint_abs_ms> b_marker_at;
    int b_marker_n = 0;
    int b_has_zone0_marker = 0;
    int b_horde_named_live = 0;
    int b_npc_n = 0;
    std::optional<tripoint_abs_ms> b_npc_at;
    bool vehicle_ok = false;
    std::string vehicle_after;
    tripoint_abs_ms ub_saved;
    int ub_id = 0;
    bool ub_in_map = false;
    ter_id b_marker_ter;
    {
        server_zone::zone_scope s( zb2 );
        map &here = get_map();
        avatar &ub = get_avatar();
        b_after = monster_keys();
        hb_after = hordes_in( b_origin, b_size, zone_b_horde_name );
        b_marker_n = tracked_named( zone_b_marker_name, &b_marker_at );
        b_has_zone0_marker = tracked_named( zone0_marker_name );
        b_horde_named_live = tracked_named( zone_b_horde_name );
        b_npc_n = tracked_npc( b_npc_id, &b_npc_at );
        ub_saved = ub.pos_abs();
        ub_id = ub.getID().get_value();
        ub_in_map = here.inbounds( ub_saved );
        b_marker_ter = here.ter( here.get_bub( marker_b->pos ) );
        if( vehicle_covered ) {
            // Still boarded on a BOARDABLE part whose passenger is B's
            // avatar, and that vehicle is in the map's vehicle cache.
            const std::optional<vpart_reference> seat = here.veh_at( ub.pos_bub() ).part_with_feature(
                        "BOARDABLE", true );
            bool in_cache = false;
            if( seat ) {
                for( const wrapped_vehicle &v : here.get_vehicles() ) {
                    in_cache = in_cache || v.v == &seat->vehicle();
                }
            }
            vehicle_ok = ub.in_vehicle && seat && seat->get_passenger() == &ub && in_cache;
            vehicle_after = std::string( "in_vehicle=" ) + ( ub.in_vehicle ? "yes" : "no" ) + " seat=" +
                            ( seat ? "yes" : "no" ) + " passenger_is_avatar=" + ( seat &&
                                    seat->get_passenger() == &ub ? "yes" : "no" ) + " vehicle_in_cache=" + ( in_cache ? "yes" : "no" );
        }
    }
    std::optional<tripoint_abs_ms> zone0_marker_at;
    const int zone0_marker_n = tracked_named( zone0_marker_name, &zone0_marker_at );
    const int zone0_has_b_marker = tracked_named( zone_b_marker_name );
    const int zone0_has_b_horde = tracked_named( zone_b_horde_name );
    const int zone0_has_b_npc = tracked_npc( b_npc_id );
    const int zone0_live = bubble_monster_count();
    // The population of B (live + pending horde entities of its submaps) is
    // the same multiset of (type, position, name) after the save: the live
    // monsters at exactly their tiles, the pending entities materialised at
    // most 1 tile away (the one on a live monster's tile must move).
    const std::vector<critter_key> b_after_all = merged_keys( b_after, hb_after.keys );
    int b_moved = 0;
    int b_evolved = 0;
    {
        const std::string mismatch = match_population( b_before, hb_before.keys, b_after_all, b_moved,
                                     b_evolved );
        if( !mismatch.empty() ) {
            return zones_fail( 11, "la población de la zona B cambió al guardar: " + mismatch +
                               " (vivos+hordas antes " + std::to_string( b_before.size() ) + "+" + std::to_string(
                                   hb_before.entities ) + ", después " + std::to_string( b_after.size() ) + "+" +
                               std::to_string( hb_after.entities ) + ")" );
        }
    }
    if( hb_after.entities != 0 || b_moved < 1 ) {
        return zones_fail( 11, "tras save_all quedan " + std::to_string( hb_after.entities ) +
                           " entidades pendientes en los submapas de B (esperado 0) y se movieron " +
                           std::to_string( b_moved ) + " (esperado >= 1: la entidad sobre un monstruo vivo)" );
    }
    if( b_horde_named_live != 1 || zone0_has_b_horde != 0 ) {
        return zones_fail( 11, "la entidad de horda nombrada de B está " + std::to_string(
                               b_horde_named_live ) + " veces viva en B y " + std::to_string( zone0_has_b_horde ) +
                           " en la zona 0 (esperado 1 y 0)" );
    }
    if( b_npc_n != 1 || !b_npc_at || *b_npc_at != b_npc_pos || zone0_has_b_npc != 0 ) {
        return zones_fail( 11, "el NPC " + std::to_string( b_npc_id ) + " de la zona B está " +
                           std::to_string( b_npc_n ) + " veces en B (en " + ( b_npc_at ? pos_str( *b_npc_at ) :
                                   std::string( "-" ) ) + ", esperado 1 en " + pos_str( b_npc_pos ) + ") y " +
                           std::to_string( zone0_has_b_npc ) + " en la zona 0" );
    }
    if( vehicle_covered && !vehicle_ok ) {
        return zones_fail( 11, "tras save_all el avatar de B ya no está bien embarcado: " + vehicle_after );
    }
    const int b_marker_in_hordes = static_cast<int>( std::count_if( hb_after.keys.begin(),
                                   hb_after.keys.end(), []( const critter_key & k ) {
        return std::get<2>( k ) == zone_b_marker_name;
    } ) );
    if( b_marker_n != 1 || !b_marker_at || *b_marker_at != marker_b->pos || b_marker_in_hordes != 0 ||
        zone0_has_b_marker != 0 ) {
        return zones_fail( 11, "tras save_all el zombi marcador de B está " + std::to_string(
                               b_marker_n ) + " veces en B (en " + ( b_marker_at ? pos_str( *b_marker_at ) :
                                       std::string( "-" ) ) + ", esperado " + pos_str( marker_b->pos ) + "), " +
                           std::to_string( b_marker_in_hordes ) + " en hordas, " + std::to_string( zone0_has_b_marker ) +
                           " en la zona 0" );
    }
    if( zone0_marker_n != 1 || !zone0_marker_at || *zone0_marker_at != marker0->pos ||
        b_has_zone0_marker != 0 ) {
        return zones_fail( 11, "tras save_all el zombi marcador de la zona 0 está " + std::to_string(
                               zone0_marker_n ) + " veces en la zona 0 y " + std::to_string( b_has_zone0_marker ) +
                           " en B" );
    }
    if( b_marker_ter != marker_b->ter.id() || !ub_in_map ) {
        return zones_fail( 11, "tras recargar su burbuja la zona B tiene '" + b_marker_ter.id().str() +
                           "' en el marcador (esperado " + marker_b->ter.str() + ") avatar_in_map=" +
                           ( ub_in_map ? "yes" : "no" ) );
    }
    std::printf( "[zones-selftest] step 11/11 save OK save_all zones=%d markers: zone0 %s %s, zoneB %s %s "
                 "| zoneB population live+pending before=%zu+%d after=%zu+%d, same multiset (pending entities "
                 "moved by 1 tile: %d, evolved on materialisation: %d; tolerance 1 tile and evolution, pending "
                 "entities only; live monsters evolved before the snapshot: %d), named horde entity "
                 "materialised x1, npc %d x1 at %s | vehicle: %s%s%s | zone0_live=%d | counters at save %s\n",
                 server_zone::count(), marker0->ter.c_str(), pos_str( marker0->pos ).c_str(),
                 marker_b->ter.c_str(), pos_str( marker_b->pos ).c_str(), b_before.size(), hb_before.entities,
                 b_after.size(), hb_after.entities, b_moved, b_evolved, b_evolved_before, b_npc_id,
                 pos_str( b_npc_pos ).c_str(),
                 vehicle_covered ? "covered, still boarded after save (" : "NOT COVERED: ",
                 vehicle_covered ? vehicle_after.c_str() : vehicle_note.c_str(), vehicle_covered ? ")" : "",
                 zone0_live, ids_str( ids_before_save ).c_str() );
    std::fflush( stdout );

    // Ruling 2, made observable (fix round 1, Important #2): an avatar file
    // written AFTER master.gsav, with ids handed out in between, carries ids
    // the saved counters have not seen. The three counters are moved well
    // past what loading the world consumes (character and mission ids +1000,
    // item uids +1000000), zone B's avatar gets a new item, a character id
    // and a mission id are handed out, and the file is written again with
    // them (entry "ruling2_late_ids"); phase 2 must raise every counter.
    std::int64_t late_uid = 0;
    late_ids late;
    {
        server_zone::zone_scope s( zb2 );
        server_zone::id_counters bump = server_zone::peek_ids();
        bump.next_npc_id += 1000;
        bump.next_mission_id += 1000;
        bump.next_item_uid += 1000000;
        server_zone::raise_ids( bump );
        // The uid of the item the avatar ends up holding (i_add() may store
        // another object, e.g. when it wields it: observed uid +4).
        const item_location held = get_avatar().i_add( item( itype_rock ) );
        late_uid = held ? held->uid().get_value() : 0;
        late.character = g->assign_npc_id().get_value();
        late.mission = g->assign_mission_id();
    }
    if( late_uid == 0 ) {
        return zones_fail( 11, "el avatar de la zona B no recibió el item tardío" );
    }
    if( !write_zone_avatars( avatar_file, avatar_zones, err, late ) ) {
        return zones_fail( 11, err );
    }
    const avatar &u0_saved = get_avatar();
    const std::string expect =
        "turn=" + std::to_string( to_turn<int>( calendar::turn ) ) +
        ";m0=" + marker_csv( *marker0 ) +
        ";mB=" + marker_csv( *marker_b ) +
        ";borigin=" + csv( { b_origin.x(), b_origin.y(), b_origin.z() } ) +
        ";bsize=" + std::to_string( b_size ) +
        ";bdisk=" + std::to_string( b_after_all.size() ) +
        ";bkeys=" + keys_hash( b_after_all ) +
        ";bnpc=" + csv( { b_npc_id, b_npc_pos.x(), b_npc_pos.y(), b_npc_pos.z() } ) +
        ";a0=" + csv( { u0_saved.getID().get_value(), u0_saved.pos_abs().x(), u0_saved.pos_abs().y(), u0_saved.pos_abs().z() } ) +
        ";aB=" + csv( { ub_id, ub_saved.x(), ub_saved.y(), ub_saved.z() } ) +
        ";ids=" + csv( { ids_before_save.next_npc_id, ids_before_save.next_mission_id, ids_before_save.next_item_uid } ) +
        ";late=" + std::to_string( late_uid ) +
        ";latec=" + std::to_string( late.character ) +
        ";latem=" + std::to_string( late.mission ) +
        ";z0live=" + std::to_string( zone0_live );
    std::printf( "[zones-selftest] late avatar write: zoneB item uid=%lld character id=%d mission id=%d "
                 "(counters at master.gsav %s)\n", static_cast<long long>( late_uid ), late.character,
                 late.mission, ids_str( ids_before_save ).c_str() );
    std::printf( "[zones-selftest] expect-zones %s\n", expect.c_str() );
    std::fflush( stdout );
    shutdown();

    if( self_exe.empty() ) {
        return zones_fail( 11, "falta la ruta del ejecutable para la fase de recarga" );
    }
    const std::string args = " --zones-selftest-phase2 --user-dir \"" + user_dir +
                             "\" --expect-zones \"" + expect + "\"";
#if defined(_WIN32)
    // cmd.exe strips the outermost pair of quotes.
    const std::string cmd = "\"\"" + self_exe + "\"" + args + "\"";
#else
    const std::string cmd = "\"" + self_exe + "\"" + args;
#endif
    std::printf( "[zones-selftest] reload phase: relaunching to reload the world\n" );
    std::fflush( stdout );
    const int child_rc = std::system( cmd.c_str() );
    if( child_rc != 0 ) {
        return zones_fail( 11, "la fase de recarga falló (código " + std::to_string( child_rc ) + ")" );
    }
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

int zones_reload_fail( const std::string &reason )
{
    std::printf( "[zones-selftest] FAIL reload: %s\n", reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

int run_zones_phase2_impl( const std::string &user_dir, const std::string &expect )
{
    std::string err;
    // Expected values from phase 1: key=value pairs separated by ';'.
    std::map<std::string, std::vector<std::string>> want;
    {
        std::string field;
        std::istringstream in( expect );
        while( std::getline( in, field, ';' ) ) {
            const std::size_t eq = field.find( '=' );
            if( eq != std::string::npos ) {
                want[field.substr( 0, eq )] = split_csv( field.substr( eq + 1 ) );
            }
        }
    }
    const auto num = [&want]( const std::string & key, std::size_t i ) -> long long {
        const auto it = want.find( key );
        if( it == want.end() || i >= it->second.size() ) {
            throw std::runtime_error( "--expect-zones sin '" + key + "[" + std::to_string( i ) + "]'" );
        }
        return std::stoll( it->second[i] );
    };
    const auto pos_of = [&num]( const std::string & key, std::size_t first ) {
        return tripoint_abs_ms( static_cast<int>( num( key, first ) ), static_cast<int>( num( key,
                                first + 1 ) ), static_cast<int>( num( key, first + 2 ) ) );
    };
    const auto ter_of = [&want]( const std::string & key ) {
        const auto it = want.find( key );
        return ter_str_id( it == want.end() || it->second.size() < 4 ? std::string() : it->second[3] );
    };
    const int expected_turn = static_cast<int>( num( "turn", 0 ) );
    const tripoint_abs_ms m0_pos = pos_of( "m0", 0 );
    const ter_str_id m0_ter = ter_of( "m0" );
    const tripoint_abs_ms mb_pos = pos_of( "mB", 0 );
    const ter_str_id mb_ter = ter_of( "mB" );
    const tripoint_abs_sm b_origin( static_cast<int>( num( "borigin", 0 ) ),
                                    static_cast<int>( num( "borigin", 1 ) ), static_cast<int>( num( "borigin", 2 ) ) );
    const int b_size = static_cast<int>( num( "bsize", 0 ) );
    const int b_disk = static_cast<int>( num( "bdisk", 0 ) );
    const int a0_id = static_cast<int>( num( "a0", 0 ) );
    const tripoint_abs_ms a0_pos = pos_of( "a0", 1 );
    const int ab_id = static_cast<int>( num( "aB", 0 ) );
    const tripoint_abs_ms ab_pos = pos_of( "aB", 1 );
    const server_zone::id_counters ids_at_save{ static_cast<int>( num( "ids", 0 ) ),
            static_cast<int>( num( "ids", 1 ) ), num( "ids", 2 ) };
    const std::int64_t late_uid = num( "late", 0 );
    const int late_character = static_cast<int>( num( "latec", 0 ) );
    const int late_mission = static_cast<int>( num( "latem", 0 ) );
    const int expected_zone0_live = static_cast<int>( num( "z0live", 0 ) );
    const int b_npc_id = static_cast<int>( num( "bnpc", 0 ) );
    const tripoint_abs_ms b_npc_pos = pos_of( "bnpc", 1 );
    const std::string b_keys_hash = want.count( "bkeys" ) != 0 &&
                                    !want["bkeys"].empty() ? want["bkeys"][0] : std::string();

    // A. Boot the saved world (existing world: the engine loads it).
    if( !boot( "ZonesSelfTest", user_dir, false, err ) ) {
        return zones_reload_fail( err );
    }
    if( !server_zone::init( err ) ) {
        return zones_reload_fail( "server_zone::init: " + err );
    }
    const int loaded_turn = to_turn<int>( calendar::turn );
    if( loaded_turn != expected_turn ) {
        return zones_reload_fail( "calendar::turn cargado " + std::to_string( loaded_turn ) +
                                  " != guardado " + std::to_string( expected_turn ) );
    }
    const server_zone::id_counters ids_loaded = server_zone::peek_ids();
    if( ids_loaded.next_npc_id < ids_at_save.next_npc_id ||
        ids_loaded.next_mission_id < ids_at_save.next_mission_id ||
        ids_loaded.next_item_uid < ids_at_save.next_item_uid ) {
        return zones_reload_fail( "los contadores leídos de master.gsav (" + ids_str( ids_loaded ) +
                                  ") son menores que al guardar (" + ids_str( ids_at_save ) + ")" );
    }

    // B. Zone 0 as the engine loaded it: its avatar, its marker terrain and
    // its marker zombie (saved in the anchor's avatar file, active_monsters).
    {
        const avatar &u = get_avatar();
        if( u.name != placeholder_avatar_name || u.getID().get_value() != a0_id || u.pos_abs() != a0_pos ||
            !get_map().inbounds( u.pos_abs() ) ) {
            return zones_reload_fail( "el avatar de la zona 0 cargado es '" + u.name + "' id=" + std::to_string(
                                          u.getID().get_value() ) + " en " + pos_str( u.pos_abs() ) + ", se esperaba id=" +
                                      std::to_string( a0_id ) + " en " + pos_str( a0_pos ) + " dentro del mapa" );
        }
    }
    map &here0 = get_map();
    if( !here0.inbounds( m0_pos ) ) {
        return zones_reload_fail( "el marcador de la zona 0 " + pos_str( m0_pos ) +
                                  " está fuera del mapa cargado" );
    }
    const ter_id m0_loaded = here0.ter( here0.get_bub( m0_pos ) );
    if( !m0_ter.is_valid() || m0_loaded != m0_ter.id() ) {
        return zones_reload_fail( "el terreno del marcador de la zona 0 en " + pos_str( m0_pos ) + " es '" +
                                  m0_loaded.id().str() + "', se esperaba '" + m0_ter.str() + "'" );
    }
    std::optional<tripoint_abs_ms> z0_marker_at;
    const int z0_marker_n = tracked_named( zone0_marker_name, &z0_marker_at );
    if( z0_marker_n != 1 || !z0_marker_at || *z0_marker_at != m0_pos ) {
        return zones_reload_fail( "el zombi marcador de la zona 0 aparece " + std::to_string( z0_marker_n ) +
                                  " veces (esperado exactamente 1 en " + pos_str( m0_pos ) + ")" );
    }
    // Zone 0's whole population as saved (its avatar file, active_monsters):
    // the only duplication check outside zone B.
    const int zone0_live = bubble_monster_count();
    if( zone0_live != expected_zone0_live ) {
        return zones_reload_fail( "la zona 0 cargada tiene " + std::to_string( zone0_live ) +
                                  " monstruos, al guardar tenía " + std::to_string( expected_zone0_live ) +
                                  " (pérdida o duplicado en la zona 0)" );
    }

    // C. The zone avatars, from disk; the largest ids in them.
    const std::string avatar_file = zones_avatar_file( user_dir );
    std::string avatar_text;
    {
        std::ifstream in( std::filesystem::u8path( avatar_file ), std::ios::binary );
        if( !in ) {
            return zones_reload_fail( "falta el archivo de avatares de zona '" + avatar_file + "'" );
        }
        avatar_text.assign( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
    }
    const JsonValue avatars_root = json_loader::from_string( avatar_text );
    saved_ids file_max;
    scan_saved_ids( avatars_root, std::string(), file_max );
    std::optional<JsonValue> zone_b_avatar;
    {
        JsonObject root = avatars_root.get_object();
        root.allow_omitted_members();
        for( const JsonValue entry : root.get_array( "zones" ) ) {
            JsonObject o = entry.get_object();
            o.allow_omitted_members();
            if( o.get_string( "label" ) == "zoneB" ) {
                zone_b_avatar = o.get_member( "avatar" );
            }
        }
    }
    if( !zone_b_avatar ) {
        return zones_reload_fail( "el archivo de avatares '" + avatar_file + "' no tiene la zona B" );
    }

    // D. Zone B's creatures on disk, before zone B exists: the hordes of its
    // submaps (read from the overmap files) hold all of them, the marker once.
    const horde_count disk = hordes_in( b_origin, b_size, zone_b_marker_name );
    const int disk_horde_named = static_cast<int>( std::count_if( disk.keys.begin(), disk.keys.end(),
    []( const critter_key & k ) {
        return std::get<2>( k ) == zone_b_horde_name;
    } ) );
    if( disk.named != 1 || disk.entities != b_disk || disk_horde_named != 1 ) {
        return zones_reload_fail( "en disco las hordas de los submapas de la zona B tienen " +
                                  std::to_string( disk.entities ) + " criaturas (esperado " + std::to_string( b_disk ) +
                                  "), el zombi marcador de B " + std::to_string( disk.named ) +
                                  " veces y la entidad de horda nombrada " + std::to_string( disk_horde_named ) +
                                  " veces (esperado 1 y 1): el guardado perdió o duplicó criaturas de la zona B" );
    }
    if( keys_hash( disk.keys ) != b_keys_hash ) {
        return zones_reload_fail( "la población de la zona B leída del disco (" + std::to_string(
                                      disk.keys.size() ) + " criaturas, huella " + keys_hash( disk.keys ) +
                                  ") no es la que quedó al guardar (huella " + b_keys_hash + ")" );
    }

    // E. Ruling 2: counters above every id in the avatar file, BEFORE any zone.
    if( file_max.item < late_uid || file_max.character < late_character ||
        file_max.mission < late_mission ) {
        return zones_reload_fail( "el archivo de avatares no lleva los ids tardíos (item " + std::to_string(
                                      late_uid ) + " character " + std::to_string( late_character ) + " mission " +
                                  std::to_string( late_mission ) + "; máximos leídos " + std::to_string( file_max.item ) + " " +
                                  std::to_string( file_max.character ) + " " + std::to_string( file_max.mission ) + ")" );
    }
    server_zone::raise_ids( server_zone::id_counters{ file_max.character + 1, file_max.mission + 1,
                            file_max.item + 1 } );
    const server_zone::id_counters ids_raised = server_zone::peek_ids();
    if( ids_raised.next_npc_id <= file_max.character || ids_raised.next_mission_id <= file_max.mission ||
        ids_raised.next_item_uid <= file_max.item ) {
        return zones_reload_fail( "los contadores (" + ids_str( ids_raised ) +
                                  ") no superan los ids del archivo de avatares (character=" + std::to_string(
                                      file_max.character ) + " mission=" + std::to_string( file_max.mission ) + " item_uid=" +
                                  std::to_string( file_max.item ) + "): se repetirían ids (Ruling 2)" );
    }
    // Not vacuous: the late ids are above what master.gsav plus loading
    // gave, so every counter must have been moved by raise_ids().
    if( ids_raised.next_npc_id <= ids_loaded.next_npc_id ||
        ids_raised.next_mission_id <= ids_loaded.next_mission_id ||
        ids_raised.next_item_uid <= ids_loaded.next_item_uid ) {
        return zones_reload_fail( "raise_ids no movió todos los contadores: cargados " + ids_str(
                                      ids_loaded ) + " -> " + ids_str( ids_raised ) + " (la comprobación del Ruling 2 sería vacía)" );
    }

    // F. Recreate zone B centred where it was, with its saved avatar.
    const tripoint_abs_sm b_centre = b_origin + point( HALF_MAPSIZE, HALF_MAPSIZE );
    const tripoint_abs_ms b_request = project_to<coords::sm>( ab_pos ) == b_centre ? ab_pos :
                                      project_to<coords::ms>( b_centre ) + tripoint_rel_ms( SEEX / 2, SEEY / 2, 0 );
    const server_zone::zone_id zb = server_zone::create( "zoneB", b_request, err );
    if( zb < 0 ) {
        return zones_reload_fail( "recrear la zona B falló: " + err );
    }
    std::string b_name;
    int b_id = 0;
    tripoint_abs_ms b_avatar_pos;
    bool b_in_map = false;
    tripoint_abs_sm b_origin_now;
    ter_id mb_loaded;
    std::optional<tripoint_abs_ms> b_marker_at;
    int b_marker_n = 0;
    int b_has_zone0_marker = 0;
    int b_live = 0;
    horde_count b_left;
    std::vector<critter_key> b_live_keys;
    int b_horde_named_live = 0;
    int b_npc_n = 0;
    std::optional<tripoint_abs_ms> b_npc_at;
    {
        server_zone::zone_scope s( zb );
        avatar &u = get_avatar();
        u = avatar();
        u.deserialize( zone_b_avatar->get_object() );
        b_name = u.name;
        b_id = u.getID().get_value();
        b_avatar_pos = u.pos_abs();
        map &here = get_map();
        b_in_map = here.inbounds( b_avatar_pos );
        b_origin_now = here.get_abs_sub();
        mb_loaded = here.inbounds( mb_pos ) ? here.ter( here.get_bub( mb_pos ) ) :
                    ter_str_id::NULL_ID().id();
        b_marker_n = tracked_named( zone_b_marker_name, &b_marker_at );
        b_has_zone0_marker = tracked_named( zone0_marker_name );
        b_live = bubble_monster_count();
        b_left = hordes_in( b_origin, b_size, zone_b_marker_name );
        b_live_keys = monster_keys();
        b_horde_named_live = tracked_named( zone_b_horde_name );
        b_npc_n = tracked_npc( b_npc_id, &b_npc_at );
    }
    const int zone0_has_b_marker = tracked_named( zone_b_marker_name );
    const int zone0_has_b_horde = tracked_named( zone_b_horde_name );
    const int zone0_has_b_npc = tracked_npc( b_npc_id );
    if( b_name != "zoneB" || b_id != ab_id || b_avatar_pos != ab_pos || !b_in_map ) {
        return zones_reload_fail( "el avatar recargado de la zona B es '" + b_name + "' id=" +
                                  std::to_string( b_id ) + " en " + pos_str( b_avatar_pos ) + " (en el mapa: " +
                                  ( b_in_map ? "sí" : "no" ) + "), se esperaba 'zoneB' id=" + std::to_string( ab_id ) +
                                  " en " + pos_str( ab_pos ) );
    }
    if( b_origin_now != b_origin ) {
        return zones_reload_fail( "la burbuja recreada de la zona B empieza en " + sub_str( b_origin_now ) +
                                  ", en la fase 1 en " + sub_str( b_origin ) );
    }
    if( !mb_ter.is_valid() || mb_loaded != mb_ter.id() ) {
        return zones_reload_fail( "el terreno del marcador de la zona B en " + pos_str( mb_pos ) + " es '" +
                                  mb_loaded.id().str() + "', se esperaba '" + mb_ter.str() + "'" );
    }
    if( b_marker_n != 1 || !b_marker_at || *b_marker_at != mb_pos || zone0_has_b_marker != 0 ||
        b_has_zone0_marker != 0 || b_left.named != 0 ) {
        return zones_reload_fail( "el zombi marcador de la zona B aparece " + std::to_string( b_marker_n ) +
                                  " veces en B (en " + ( b_marker_at ? pos_str( *b_marker_at ) : std::string( "-" ) ) +
                                  ", esperado exactamente 1 en " + pos_str( mb_pos ) + "), " + std::to_string(
                                      zone0_has_b_marker ) + " en la zona 0, " + std::to_string( b_left.named ) +
                                  " aún en hordas; el de la zona 0 aparece " + std::to_string( b_has_zone0_marker ) +
                                  " veces en B" );
    }
    // Every saved creature of B left the hordes (none lost on the load side);
    // the zone may hold more (create() also spawns the submaps' mongroups).
    if( b_left.entities != 0 || b_live < b_disk ) {
        return zones_reload_fail( "la zona B recreada tiene " + std::to_string( b_live ) +
                                  " monstruos y quedan " + std::to_string( b_left.entities ) +
                                  " entidades en las hordas de sus submapas (en disco había " + std::to_string( b_disk ) +
                                  ")" );
    }
    // ... each of them at exactly its saved tile, with its type and name.
    {
        std::vector<critter_key> remaining = b_live_keys;
        for( const critter_key &k : disk.keys ) {
            const auto it = std::find( remaining.begin(), remaining.end(), k );
            if( it == remaining.end() ) {
                return zones_reload_fail( "la criatura guardada " + key_str( k ) +
                                          " no está en la zona B recreada" );
            }
            remaining.erase( it );
        }
    }
    if( b_horde_named_live != 1 || zone0_has_b_horde != 0 ) {
        return zones_reload_fail( "la entidad de horda nombrada de B aparece " + std::to_string(
                                      b_horde_named_live ) + " veces en B y " + std::to_string( zone0_has_b_horde ) +
                                  " en la zona 0 (esperado 1 y 0)" );
    }
    if( b_npc_n != 1 || !b_npc_at || *b_npc_at != b_npc_pos || zone0_has_b_npc != 0 ) {
        return zones_reload_fail( "el NPC " + std::to_string( b_npc_id ) + " de la zona B aparece " +
                                  std::to_string( b_npc_n ) + " veces en B (en " + ( b_npc_at ? pos_str( *b_npc_at ) :
                                          std::string( "-" ) ) + ", esperado 1 en " + pos_str( b_npc_pos ) + ") y " +
                                  std::to_string( zone0_has_b_npc ) + " en la zona 0" );
    }

    // G. Ids after the reload: avatars, their items, active NPCs and one new
    // NPC, item and mission per zone are all distinct, and the new ones are
    // above every id saved in the avatar file (Ruling 2).
    std::vector<zone_ids> all_ids;
    std::vector<std::int64_t> avatar_item_uids;
    const auto collect_avatar_items = [&avatar_item_uids]() {
        get_avatar().visit_items( [&avatar_item_uids]( item * it, item * ) {
            avatar_item_uids.push_back( it->uid().get_value() );
            return VisitResponse::NEXT;
        } );
    };
    all_ids.push_back( collect_zone_ids( "zone0" ) );
    collect_avatar_items();
    {
        server_zone::zone_scope s( zb );
        all_ids.push_back( collect_zone_ids( "zoneB" ) );
        collect_avatar_items();
    }
    std::map<int, std::string> seen_characters;
    std::map<std::int64_t, std::string> seen_items;
    for( const std::int64_t uid : avatar_item_uids ) {
        if( uid != 0 && !seen_items.emplace( uid, "avatar item" ).second ) {
            return zones_reload_fail( "item uid " + std::to_string( uid ) + " repetido entre avatares" );
        }
    }
    if( seen_items.count( late_uid ) == 0 ) {
        return zones_reload_fail( "el item tardío " + std::to_string( late_uid ) +
                                  " no está en el avatar recargado de la zona B" );
    }
    std::size_t n_ids = 0;
    for( const zone_ids &z : all_ids ) {
        for( const std::pair<int, std::string> &c : z.characters ) {
            const auto ins = seen_characters.emplace( c.first, c.second );
            if( !ins.second ) {
                return zones_reload_fail( "character_id " + std::to_string( c.first ) + " repetido: " +
                                          ins.first->second + " y " + c.second );
            }
            ++n_ids;
        }
        if( z.characters.back().first <= file_max.character ) {
            return zones_reload_fail( "el NPC nuevo recibió el character_id " + std::to_string(
                                          z.characters.back().first ) + " <= " + std::to_string( file_max.character ) +
                                      " ya guardado (Ruling 2)" );
        }
        for( const std::int64_t uid : z.item_uids ) {
            if( uid == 0 ) {
                continue;
            }
            const auto ins = seen_items.emplace( uid, "new item" );
            if( !ins.second ) {
                return zones_reload_fail( "item uid " + std::to_string( uid ) + " repetido: " + ins.first->second +
                                          " y un item nuevo (Ruling 2)" );
            }
            if( uid <= file_max.item ) {
                return zones_reload_fail( "un item nuevo recibió el uid " + std::to_string( uid ) + " <= " +
                                          std::to_string( file_max.item ) + " ya guardado (Ruling 2)" );
            }
            ++n_ids;
        }
        for( const int mid : z.mission_ids ) {
            if( mid <= file_max.mission ) {
                return zones_reload_fail( "una misión nueva recibió el id " + std::to_string( mid ) + " <= " +
                                          std::to_string( file_max.mission ) + " (Ruling 2)" );
            }
        }
    }

    std::printf( "[zones-selftest] reload OK turn=%d zones=%d markers=2 | zone0: avatar id=%d at %s, "
                 "%s at %s, marker zombie x1, live=%d == saved %d | zoneB: avatar id=%d at %s, %s at %s, "
                 "marker zombie x1, on disk %d creatures in its submaps' hordes (population fingerprint %s "
                 "== saved) -> live=%d (all %d at their saved tiles) hordes_left=%d, named horde entity x1, "
                 "npc %d x1 at %s | ids: loaded %s, avatar file max character=%d (late %d) item_uid=%lld "
                 "(late %lld) mission=%d (late %d), raised %s (all three moved), %zu new/loaded ids distinct\n",
                 loaded_turn, server_zone::count(), a0_id, pos_str( a0_pos ).c_str(), m0_ter.c_str(),
                 pos_str( m0_pos ).c_str(), zone0_live, expected_zone0_live, b_id,
                 pos_str( b_avatar_pos ).c_str(), mb_ter.c_str(), pos_str( mb_pos ).c_str(), disk.entities,
                 b_keys_hash.c_str(), b_live, disk.entities, b_left.entities, b_npc_id,
                 pos_str( b_npc_pos ).c_str(), ids_str( ids_loaded ).c_str(), file_max.character, late_character,
                 static_cast<long long>( file_max.item ), static_cast<long long>( late_uid ), file_max.mission,
                 late_mission, ids_str( ids_raised ).c_str(), n_ids );
    std::fflush( stdout );
    shutdown();
    return 0;
}

// ---- --zones-measure (Task 5): measurements and the overlap experiment ----
// A report, not a test: nothing here is asserted. Every result is a line
// "[zones-measure] key=value ...", flushed at once, so a process killed half
// way still leaves the numbers it reached.

using zone_ids_list = std::vector<server_zone::zone_id>;
using measure_clock = std::chrono::steady_clock;

// Ruling 1: the zone ramp stops above this process working set.
constexpr double measure_ws_limit_mb = 5500.0;

void mline( const std::string &s )
{
    std::printf( "[zones-measure] %s\n", s.c_str() );
    std::fflush( stdout );
}

std::string f2( double v )
{
    char buf[64];
    std::snprintf( buf, sizeof( buf ), "%.2f", v );
    return buf;
}

double ms_since( measure_clock::time_point t0 )
{
    return std::chrono::duration<double, std::milli>( measure_clock::now() - t0 ).count();
}

struct mem_sample {
    double working_set_mb = -1.0;
    double peak_working_set_mb = -1.0;
    // Private committed bytes (PagefileUsage).
    double commit_mb = -1.0;
};

// Process memory from the Windows API (GetProcessMemoryInfo, kernel32);
// -1 elsewhere or if the call fails.
mem_sample process_memory()
{
    mem_sample s;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    pmc.cb = sizeof( pmc );
    if( K32GetProcessMemoryInfo( GetCurrentProcess(), &pmc, sizeof( pmc ) ) ) {
        const double mb = 1024.0 * 1024.0;
        s.working_set_mb = static_cast<double>( pmc.WorkingSetSize ) / mb;
        s.peak_working_set_mb = static_cast<double>( pmc.PeakWorkingSetSize ) / mb;
        s.commit_mb = static_cast<double>( pmc.PagefileUsage ) / mb;
    }
#endif
    return s;
}

std::string mem_str( const mem_sample &m )
{
    return "working_set_mb=" + f2( m.working_set_mb ) + " peak_working_set_mb=" +
           f2( m.peak_working_set_mb ) + " commit_mb=" + f2( m.commit_mb );
}

// Uncontrolled zone avatars: the engine only heals the anchor's placeholder,
// and a dead avatar takes the engine's game-over path. Full HP and moves 0
// for every zone's avatar, outside the timed region.
void keep_avatars_alive( const zone_ids_list &ids )
{
    for( const server_zone::zone_id id : ids ) {
        server_zone::zone_scope s( id );
        avatar &u = get_avatar();
        for( const bodypart_id &bp : u.get_all_body_parts() ) {
            u.set_part_hp_cur( bp, u.get_part_hp_max( bp ) );
        }
        u.set_moves( 0 );
    }
}

int zone_monsters( server_zone::zone_id id )
{
    server_zone::zone_scope s( id );
    return bubble_monster_count();
}

std::string monsters_per_zone( const zone_ids_list &ids, int *total = nullptr )
{
    std::string out;
    int sum = 0;
    for( const server_zone::zone_id id : ids ) {
        const int n = zone_monsters( id );
        sum += n;
        out += ( out.empty() ? "" : "," ) + std::to_string( id ) + ":" + std::to_string( n );
    }
    if( total != nullptr ) {
        *total = sum;
    }
    return out;
}

void clear_monsters( const zone_ids_list &ids )
{
    for( const server_zone::zone_id id : ids ) {
        server_zone::zone_scope s( id );
        g->clear_zombies();
    }
}

// Up to `n` mon_zombie in the zone in `g`, on good tiles of the avatar's level
// with even absolute x and y, at least `min_dist` tiles from the avatar,
// closest first (`in_rect`, if given, limits them to an absolute rectangle).
int place_zombies( int n, int min_dist,
                   const std::optional<std::pair<point_abs_ms, point_abs_ms>> &in_rect = std::nullopt )
{
    map &here = get_map();
    const tripoint_bub_ms u_pos = get_avatar().pos_bub();
    int placed = 0;
    for( const tripoint_bub_ms &p : closest_points_first( u_pos, 66 ) ) {
        if( placed >= n ) {
            break;
        }
        if( rl_dist( p, u_pos ) < min_dist || p.z() != u_pos.z() || !good_start_tile( here, p ) ) {
            continue;
        }
        const tripoint_abs_ms a = here.get_abs( p );
        if( a.x() % 2 != 0 || a.y() % 2 != 0 ) {
            continue;
        }
        if( in_rect && ( a.x() < in_rect->first.x() || a.x() >= in_rect->second.x() ||
                         a.y() < in_rect->first.y() || a.y() >= in_rect->second.y() ) ) {
            continue;
        }
        if( g->place_critter_at( mon_zombie, p ) != nullptr ) {
            ++placed;
        }
    }
    return placed;
}

struct step_timing {
    int turns = 0;
    double mean_ms = 0.0;
    double max_ms = 0.0;
    int false_returns = 0;
};

// `turns` calls of server_zone::step_all(); only the call itself is timed.
step_timing time_step_all( const zone_ids_list &ids, int turns )
{
    step_timing t;
    double total = 0.0;
    for( int i = 0; i < turns; ++i ) {
        keep_avatars_alive( ids );
        const measure_clock::time_point t0 = measure_clock::now();
        const bool ok = server_zone::step_all();
        const double ms = ms_since( t0 );
        total += ms;
        t.max_ms = std::max( t.max_ms, ms );
        if( !ok ) {
            ++t.false_returns;
        }
        ++t.turns;
    }
    t.mean_ms = turns > 0 ? total / turns : 0.0;
    return t;
}

void report_step_all( const zone_ids_list &ids, const std::string &monsters_label, int turns )
{
    int before = 0;
    const std::string per_zone_before = monsters_per_zone( ids, &before );
    const step_timing t = time_step_all( ids, turns );
    int after = 0;
    const std::string per_zone_after = monsters_per_zone( ids, &after );
    mline( "step_all zones=" + std::to_string( ids.size() ) + " monsters=" + monsters_label +
           " turns=" + std::to_string( t.turns ) + " mean_ms=" + f2( t.mean_ms ) + " max_ms=" +
           f2( t.max_ms ) + " false_returns=" + std::to_string( t.false_returns ) +
           " monsters_before=" + std::to_string( before ) + " (" + per_zone_before + ")" +
           " monsters_after=" + std::to_string( after ) + " (" + per_zone_after + ")" );
}

void report_save_all( const zone_ids_list &ids, const std::string &label )
{
    const measure_clock::time_point t0 = measure_clock::now();
    const server_zone::save_report r = server_zone::save_all();
    const double ms = ms_since( t0 );
    mline( "save_all zones=" + std::to_string( ids.size() ) + " " + label + " ms=" + f2( ms ) +
           " disk_ok=" + ( r.disk_ok ? "yes" : "no" ) + " lost_zones=" +
           std::to_string( r.lost_zones.size() ) + ( r.err.empty() ? "" : " err='" + r.err + "'" ) );
}

// ---- overlap experiment helpers ----

std::uintmax_t debug_log_size()
{
    std::error_code ec;
    const std::uintmax_t s = std::filesystem::file_size( PATH_INFO::debug().get_unrelative_path(),
                             ec );
    return ec ? 0 : s;
}

// Lines appended to debug.log since byte `from` that carry an ERROR (every
// debugmsg is logged as ERROR); `first` gets the first one (shortened).
int debug_log_errors_since( std::uintmax_t from, std::string &first )
{
    std::ifstream in( PATH_INFO::debug().get_unrelative_path(), std::ios::binary );
    if( !in ) {
        return -1;
    }
    in.seekg( static_cast<std::streamoff>( from ) );
    int n = 0;
    std::string line;
    while( std::getline( in, line ) ) {
        if( line.find( "ERROR " ) != std::string::npos ) {
            if( n == 0 ) {
                first = line.substr( 0, 300 );
            }
            ++n;
        }
    }
    return n;
}

// The creatures of one zone, for comparing two zones.
struct zone_creatures {
    // Absolute positions of monsters and NPCs (avatar excluded).
    std::vector<tripoint_abs_ms> positions;
    // Addresses of the monster / npc objects.
    std::vector<const Creature *> objects;
    std::vector<int> npc_ids;
    int monsters = 0;
    int npcs = 0;
    int in_rect = 0;
};

struct abs_rect {
    point_abs_ms lo;
    point_abs_ms hi; // exclusive
    bool contains( const tripoint_abs_ms &p ) const {
        return p.x() >= lo.x() && p.x() < hi.x() && p.y() >= lo.y() && p.y() < hi.y();
    }
    int width() const {
        return std::max( 0, hi.x() - lo.x() );
    }
    int height() const {
        return std::max( 0, hi.y() - lo.y() );
    }
};

abs_rect bubble_rect( server_zone::zone_id id )
{
    server_zone::zone_scope s( id );
    const map &here = get_map();
    const tripoint_abs_ms o = project_to<coords::ms>( here.get_abs_sub() );
    const int size = here.getmapsize() * SEEX;
    return abs_rect{ o.xy(), o.xy() + point_rel_ms( size, size ) };
}

zone_creatures creatures_of( server_zone::zone_id id, const abs_rect &strip )
{
    zone_creatures c;
    server_zone::zone_scope s( id );
    for( const monster &critter : g->all_monsters() ) {
        c.positions.push_back( critter.pos_abs() );
        c.objects.push_back( &critter );
        ++c.monsters;
        if( strip.contains( critter.pos_abs() ) ) {
            ++c.in_rect;
        }
    }
    for( const npc &guy : g->all_npcs() ) {
        c.positions.push_back( guy.pos_abs() );
        c.objects.push_back( &guy );
        c.npc_ids.push_back( guy.getID().get_value() );
        ++c.npcs;
        if( strip.contains( guy.pos_abs() ) ) {
            ++c.in_rect;
        }
    }
    std::sort( c.positions.begin(), c.positions.end() );
    std::sort( c.objects.begin(), c.objects.end() );
    std::sort( c.npc_ids.begin(), c.npc_ids.end() );
    return c;
}

template<typename T>
int common_count( const std::vector<T> &a, const std::vector<T> &b )
{
    std::vector<T> out;
    std::set_intersection( a.begin(), a.end(), b.begin(), b.end(), std::back_inserter( out ) );
    return static_cast<int>( out.size() );
}

struct overlap_dups {
    int same_pos = 0;
    int same_object = 0;
    int same_npc_id = 0;
    int total() const {
        return same_pos + same_object + same_npc_id;
    }
};

overlap_dups compare_zones( server_zone::zone_id a, server_zone::zone_id b, const abs_rect &strip,
                            zone_creatures *ca_out = nullptr, zone_creatures *cb_out = nullptr )
{
    const zone_creatures ca = creatures_of( a, strip );
    const zone_creatures cb = creatures_of( b, strip );
    overlap_dups d;
    d.same_pos = common_count( ca.positions, cb.positions );
    d.same_object = common_count( ca.objects, cb.objects );
    d.same_npc_id = common_count( ca.npc_ids, cb.npc_ids );
    if( ca_out != nullptr ) {
        *ca_out = ca;
    }
    if( cb_out != nullptr ) {
        *cb_out = cb;
    }
    return d;
}

std::string dups_str( const overlap_dups &d )
{
    return "same_pos=" + std::to_string( d.same_pos ) + " same_object=" + std::to_string(
               d.same_object ) + " same_npc_id=" + std::to_string( d.same_npc_id );
}

// Terrain and furniture of every tile of `strip` at level `z`, read through
// the map of zone `a` and of zone `b`: tiles that differ.
int terrain_mismatches( server_zone::zone_id a, server_zone::zone_id b, const abs_rect &strip,
                        int z, int &compared )
{
    std::vector<std::pair<ter_id, furn_id>> seen_a;
    compared = 0;
    {
        server_zone::zone_scope s( a );
        map &here = get_map();
        for( int x = strip.lo.x(); x < strip.hi.x(); ++x ) {
            for( int y = strip.lo.y(); y < strip.hi.y(); ++y ) {
                const tripoint_bub_ms p = here.get_bub( tripoint_abs_ms( x, y, z ) );
                seen_a.emplace_back( here.ter( p ), here.furn( p ) );
            }
        }
    }
    int mismatches = 0;
    server_zone::zone_scope s( b );
    map &here = get_map();
    std::size_t i = 0;
    for( int x = strip.lo.x(); x < strip.hi.x(); ++x ) {
        for( int y = strip.lo.y(); y < strip.hi.y(); ++y ) {
            const tripoint_bub_ms p = here.get_bub( tripoint_abs_ms( x, y, z ) );
            if( seen_a[i] != std::make_pair( here.ter( p ), here.furn( p ) ) ) {
                ++mismatches;
            }
            ++i;
            ++compared;
        }
    }
    return mismatches;
}

abs_rect intersect( const abs_rect &a, const abs_rect &b )
{
    abs_rect r{ point_abs_ms( std::max( a.lo.x(), b.lo.x() ), std::max( a.lo.y(), b.lo.y() ) ),
                point_abs_ms( std::min( a.hi.x(), b.hi.x() ), std::min( a.hi.y(), b.hi.y() ) ) };
    if( r.width() == 0 || r.height() == 0 ) {
        r.hi = r.lo;
    }
    return r;
}

std::string rect_str( const abs_rect &r )
{
    return "x[" + std::to_string( r.lo.x() ) + "," + std::to_string( r.hi.x() ) + ") y[" +
           std::to_string( r.lo.y() ) + "," + std::to_string( r.hi.y() ) + ") " +
           std::to_string( r.width() ) + "x" + std::to_string( r.height() );
}

// One overlap run: zone B with its avatar `dist` tiles east of zone 0's,
// `seed_each` zombies placed in the overlap strip from each zone, `turns`
// step_all() calls counting creatures present in both zones, optionally a
// save_all() and a recount, then zone B destroyed. With `with_npc` an NPC is
// first added to zone 0 inside the future strip (no zombies are seeded).
void overlap_run( int dist, int turns, int seed_each, bool with_save, bool with_npc,
                  zone_ids_list &ids )
{
    const std::string tag = "overlap dist=" + std::to_string( dist ) + ( with_npc ? " npc_run" : "" );
    const std::uintmax_t log_from = debug_log_size();
    std::string err;
    clear_monsters( ids );
    const tripoint_abs_ms p0 = get_avatar().pos_abs();
    const tripoint_abs_ms wanted = p0 + tripoint_rel_ms( dist, 0, 0 );
    const abs_rect r0 = bubble_rect( 0 );
    int npc_id = 0;
    if( with_npc ) {
        // The future strip seen from zone 0: its bubble east of x = p0 + dist - 66.
        map &here = get_map();
        const tripoint_bub_ms u_pos = get_avatar().pos_bub();
        for( const tripoint_bub_ms &p : closest_points_first( u_pos, 66 ) ) {
            const tripoint_abs_ms a = here.get_abs( p );
            if( p.z() != u_pos.z() || a.x() < wanted.x() - 50 || a.x() > wanted.x() - 30 ||
                !good_start_tile( here, p ) ) {
                continue;
            }
            shared_ptr_fast<npc> guy = make_shared_fast<npc>();
            guy->normalize();
            guy->randomize();
            guy->set_fac( faction_id( "no_faction" ) );
            guy->spawn_at_precise( a );
            overmap_buffer.insert_npc( guy );
            g->load_npcs();
            npc_id = guy->getID().get_value();
            break;
        }
        mline( tag + " npc_added_to_zone0=" + std::to_string( npc_id ) + " zone0_has_it=" +
               std::to_string( tracked_npc( npc_id ) ) );
    }
    const measure_clock::time_point tc = measure_clock::now();
    const server_zone::zone_id zb = server_zone::create( "overlap" + std::to_string( dist ), wanted,
                                    err );
    const double create_ms = ms_since( tc );
    if( zb < 0 ) {
        mline( tag + " create_failed err='" + err + "'" );
        return;
    }
    ids.push_back( zb );
    const abs_rect rb = bubble_rect( zb );
    const abs_rect strip = intersect( r0, rb );
    tripoint_abs_ms pb;
    {
        server_zone::zone_scope s( zb );
        pb = get_avatar().pos_abs();
    }
    if( with_npc ) {
        server_zone::zone_scope s( zb );
        g->clear_zombies();
    }
    int seeded0 = 0;
    int seededb = 0;
    if( seed_each > 0 && strip.width() > 0 ) {
        const std::optional<std::pair<point_abs_ms, point_abs_ms>> rect( std::make_pair( strip.lo,
                strip.hi ) );
        seeded0 = place_zombies( seed_each, 3, rect );
        server_zone::zone_scope s( zb );
        seededb = place_zombies( seed_each, 3, rect );
    }
    zone_creatures c0;
    zone_creatures cb;
    const overlap_dups d0 = compare_zones( 0, zb, strip, &c0, &cb );
    mline( tag + " create_ms=" + f2( create_ms ) + " avatar_dx=" + std::to_string( pb.x() - p0.x() ) +
           " avatar_dy=" + std::to_string( pb.y() - p0.y() ) + " avatar_dist=" + std::to_string( rl_dist(
                       pb, p0 ) ) + " strip=" + rect_str( strip ) + " seeded_zone0=" + std::to_string( seeded0 ) +
           " seeded_zoneB=" + std::to_string( seededb ) + " t0: zone0 monsters=" + std::to_string(
               c0.monsters ) + " npcs=" + std::to_string( c0.npcs ) + " in_strip=" + std::to_string(
                   c0.in_rect ) + " | zoneB monsters=" + std::to_string( cb.monsters ) + " npcs=" + std::to_string(
                           cb.npcs ) + " in_strip=" + std::to_string( cb.in_rect ) + " | " + dups_str( d0 ) );
    int turns_with_dups = 0;
    overlap_dups max_d;
    overlap_dups last;
    int npc_in_zone0_count = 0;
    for( int t = 0; t < turns; ++t ) {
        keep_avatars_alive( ids );
        server_zone::step_all();
        last = compare_zones( 0, zb, strip, &c0, &cb );
        if( last.total() > 0 ) {
            ++turns_with_dups;
        }
        max_d.same_pos = std::max( max_d.same_pos, last.same_pos );
        max_d.same_object = std::max( max_d.same_object, last.same_object );
        max_d.same_npc_id = std::max( max_d.same_npc_id, last.same_npc_id );
    }
    if( with_npc && npc_id != 0 ) {
        npc_in_zone0_count = tracked_npc( npc_id );
    }
    int compared = 0;
    const int ter_bad = strip.width() > 0 ? terrain_mismatches( 0, zb, strip, p0.z(), compared ) : 0;
    mline( tag + " after_turns=" + std::to_string( turns ) + " turns_with_dups=" + std::to_string(
               turns_with_dups ) + " max: " + dups_str( max_d ) + " | last: " + dups_str( last ) +
           " | zone0 monsters=" + std::to_string( c0.monsters ) + " npcs=" + std::to_string( c0.npcs ) +
           " in_strip=" + std::to_string( c0.in_rect ) + " | zoneB monsters=" + std::to_string(
               cb.monsters ) + " npcs=" + std::to_string( cb.npcs ) + " in_strip=" + std::to_string(
                   cb.in_rect ) + " | terrain_furniture_mismatches=" + std::to_string( ter_bad ) + "/" +
           std::to_string( compared ) + ( with_npc ? " npc_in_zone0=" + std::to_string(
                       npc_in_zone0_count ) : "" ) );
    if( with_save ) {
        const measure_clock::time_point ts = measure_clock::now();
        const server_zone::save_report r = server_zone::save_all();
        const double save_ms = ms_since( ts );
        const overlap_dups ds = compare_zones( 0, zb, strip, &c0, &cb );
        mline( tag + " after_save_all ms=" + f2( save_ms ) + " disk_ok=" + ( r.disk_ok ? "yes" : "no" ) +
               " lost_zones=" + std::to_string( r.lost_zones.size() ) + " | " + dups_str( ds ) +
               " | zone0 monsters=" + std::to_string( c0.monsters ) + " npcs=" + std::to_string( c0.npcs ) +
               " in_strip=" + std::to_string( c0.in_rect ) + " | zoneB monsters=" + std::to_string(
                   cb.monsters ) + " npcs=" + std::to_string( cb.npcs ) + " in_strip=" + std::to_string(
                       cb.in_rect ) );
        if( !r.lost_zones.empty() ) {
            ids.pop_back();
            mline( tag + " zoneB lost after save_all; skipping destroy" );
            std::string first;
            const int errors = debug_log_errors_since( log_from, first );
            mline( tag + " debug_log_errors=" + std::to_string( errors ) + ( first.empty() ? "" :
                    " first='" + first + "'" ) );
            return;
        }
    }
    const measure_clock::time_point td = measure_clock::now();
    const bool destroyed = server_zone::destroy( zb, err );
    const double destroy_ms = ms_since( td );
    if( destroyed ) {
        ids.pop_back();
    }
    std::string first;
    const int errors = debug_log_errors_since( log_from, first );
    mline( tag + " destroy_ms=" + f2( destroy_ms ) + " destroyed=" + ( destroyed ? "yes" :
            "no err='" + err + "'" ) + " zone0_monsters_after=" + std::to_string( zone_monsters( 0 ) ) +
           ( with_npc ? " npc_in_zone0_after_destroy=" + std::to_string( tracked_npc( npc_id ) ) : "" ) +
           " debug_log_errors=" + std::to_string( errors ) + ( first.empty() ? "" : " first='" + first +
                   "'" ) );
}

int run_zones_measure_impl( const std::string &user_dir )
{
    std::string err;
    mline( "phase=start before_boot " + mem_str( process_memory() ) );
    const measure_clock::time_point tb = measure_clock::now();
    if( !boot( "ZonesMeasure", user_dir, true, err ) ) {
        mline( "error boot: " + err );
        shutdown();
        return 1;
    }
    const double boot_ms = ms_since( tb );
    if( !server_zone::init( err ) ) {
        mline( "error server_zone::init: " + err );
        shutdown();
        return 1;
    }
    const tripoint_abs_ms p0 = get_avatar().pos_abs();
    mline( "boot_ms=" + f2( boot_ms ) + " anchor_at=" + pos_str( p0 ) );
    mline( "memory zones=1 (after boot) " + mem_str( process_memory() ) );

    // 1. Ramp 1 -> 4 clean zones: memory, create time, step_all time.
    zone_ids_list ids{ 0 };
    clear_monsters( ids );
    report_step_all( ids, "clean", 60 );
    const std::vector<tripoint_rel_ms> offsets = {
        tripoint_rel_ms( 480, 0, 0 ), tripoint_rel_ms( 0, 480, 0 ), tripoint_rel_ms( 480, 480, 0 )
    };
    bool aborted = false;
    for( const tripoint_rel_ms &off : offsets ) {
        const measure_clock::time_point tc = measure_clock::now();
        const server_zone::zone_id z = server_zone::create( "measure" + std::to_string( ids.size() ),
                                       p0 + off, err );
        const double create_ms = ms_since( tc );
        if( z < 0 ) {
            mline( "create_failed zones=" + std::to_string( ids.size() + 1 ) + " err='" + err + "'" );
            break;
        }
        ids.push_back( z );
        const mem_sample m = process_memory();
        mline( "create zones=" + std::to_string( ids.size() ) + " zone=" + std::to_string( z ) +
               " create_ms=" + f2( create_ms ) + " spawned_monsters=" + std::to_string( zone_monsters( z ) ) );
        mline( "memory zones=" + std::to_string( ids.size() ) + " " + mem_str( m ) );
        if( m.working_set_mb > measure_ws_limit_mb ) {
            mline( "aborted ramp: working_set_mb=" + f2( m.working_set_mb ) + " limit_mb=" + f2(
                       measure_ws_limit_mb ) + " zones=" + std::to_string( ids.size() ) );
            aborted = true;
            break;
        }
        clear_monsters( ids );
        report_step_all( ids, "clean", 60 );
    }
    const int ramp_max = static_cast<int>( ids.size() );
    mline( "memory after ramp zones=" + std::to_string( ramp_max ) + " " + mem_str(
               process_memory() ) );

    // 2. save_all with N, N-1 ... 1 zones, destroying one zone between saves.
    while( true ) {
        report_save_all( ids, "monsters=clean" );
        if( ids.size() <= 1 ) {
            break;
        }
        const server_zone::zone_id z = ids.back();
        const measure_clock::time_point td = measure_clock::now();
        const bool ok = server_zone::destroy( z, err );
        const double destroy_ms = ms_since( td );
        if( !ok ) {
            mline( "destroy_failed zone=" + std::to_string( z ) + " err='" + err + "'" );
            break;
        }
        ids.pop_back();
        mline( "destroy zone=" + std::to_string( z ) + " destroy_ms=" + f2( destroy_ms ) +
               " zones_left=" + std::to_string( ids.size() ) + " " + mem_str( process_memory() ) );
    }

    // 3. Hundreds of monsters, 1 and 2 zones only (Ruling 1).
    if( ids.size() == 1 ) {
        clear_monsters( ids );
        const int placed0 = place_zombies( 300, 12 );
        mline( "monsters placed zone=0 count=" + std::to_string( placed0 ) );
        report_step_all( ids, "hundreds", 60 );
        mline( "memory zones=1 monsters=hundreds " + mem_str( process_memory() ) );
        const measure_clock::time_point tc = measure_clock::now();
        const server_zone::zone_id z = server_zone::create( "measureM", p0 + offsets[0], err );
        const double create_ms = ms_since( tc );
        if( z < 0 ) {
            mline( "create_failed (monsters phase) err='" + err + "'" );
        } else {
            ids.push_back( z );
            int placedb = 0;
            {
                server_zone::zone_scope s( z );
                g->clear_zombies();
                placedb = place_zombies( 300, 12 );
            }
            const mem_sample m = process_memory();
            mline( "create zones=2 zone=" + std::to_string( z ) + " create_ms=" + f2( create_ms ) +
                   " (second create on an already generated area) monsters placed zone=" +
                   std::to_string( z ) + " count=" + std::to_string( placedb ) );
            mline( "memory zones=2 monsters=hundreds " + mem_str( m ) );
            if( m.working_set_mb > measure_ws_limit_mb ) {
                mline( "aborted ramp: working_set_mb=" + f2( m.working_set_mb ) + " limit_mb=" + f2(
                           measure_ws_limit_mb ) + " zones=2 (monsters phase)" );
                aborted = true;
            } else {
                report_step_all( ids, "hundreds", 60 );
                report_save_all( ids, "monsters=hundreds" );
            }
            const measure_clock::time_point td = measure_clock::now();
            const bool ok = server_zone::destroy( z, err );
            const double destroy_ms = ms_since( td );
            if( ok ) {
                ids.pop_back();
            }
            mline( "destroy zone=" + std::to_string( z ) + " (with hundreds of monsters) destroy_ms=" +
                   f2( destroy_ms ) + " ok=" + ( ok ? "yes" : "no err='" + err + "'" ) );
        }
    }

    // 4. Overlap experiment (zones with avatars 140, 120, 90 and 60 tiles
    // apart), then one run with an NPC inside the strip.
    if( ids.size() == 1 ) {
        for( const int dist : {
                 140, 120, 90, 60
             } ) {
            overlap_run( dist, 30, 12, dist <= 90, false, ids );
        }
        overlap_run( 60, 30, 0, true, true, ids );
    } else {
        mline( "overlap skipped: zones alive=" + std::to_string( ids.size() ) );
    }
    const server_zone::boundary_stats bs = server_zone::get_boundary_stats();
    mline( "boundary_stats boundaries=" + std::to_string( bs.boundaries ) + " with_sounds=" +
           std::to_string( bs.boundaries_with_sounds ) + " sound_events_dropped=" + std::to_string(
               bs.sound_events_dropped ) );
    mline( "memory end " + mem_str( process_memory() ) );
    mline( std::string( "RESULT: done zones_measured=" ) + std::to_string( ramp_max ) +
           " ramp_aborted=" + ( aborted ? "yes" : "no" ) );
    shutdown();
    return 0;
}

// ---- --headless-mode-selftest (stage-1 gate, Task 2) ----
// Checks the headless_mode semantics (cached_options.h) with test_mode off:
// no windows, sounds or menus; questions get their default answer; a uilist
// is cancelled at once and logs an error; debugmsg only writes to the debug
// log; game rules (test_mode shortcuts such as Character::dispose_item) are
// not triggered; liquid_handler::handle_all_liquid ends (headless spills the
// liquid on the ground instead of looping on a cancelled menu).

const char *const hm_tag = "[headless-selftest]";
// Text logged by uilist::query() under headless_mode (src/uilist.cpp).
const char *const hm_uilist_log_text = "uilist::query called in headless mode";

void hm_line( const std::string &line )
{
    std::printf( "%s %s\n", hm_tag, line.c_str() );
    std::fflush( stdout );
}

long long hm_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

// Safety timer: a step that blocks (a menu or a popup waiting for input that
// never comes) would hang the run forever. A thread checks the deadline of the
// current step and ends the process with a clear message when it passes.
class hm_watchdog
{
    public:
        // `tag` prefixes the FAIL line (the selftest's own tag).
        explicit hm_watchdog( const char *label, const char *tag = hm_tag ) : label_( label ),
            tag_( tag ) {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~hm_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        hm_watchdog( const hm_watchdog & ) = delete;
        hm_watchdog &operator=( const hm_watchdog & ) = delete;

        void arm( int step, int seconds ) {
            step_.store( step );
            budget_s_.store( seconds );
            deadline_ms_.store( hm_now_ms() + seconds * 1000LL );
        }
        void disarm() {
            deadline_ms_.store( 0 );
        }

    private:
        void run() {
            while( !stop_.load() ) {
                const long long deadline = deadline_ms_.load();
                if( deadline != 0 && hm_now_ms() > deadline ) {
                    std::printf( "%s FAIL step %d: WATCHDOG: %s no terminó en %d s (bloqueado esperando "
                                 "entrada o colgado); se aborta el proceso\n", tag_, step_.load(), label_,
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
            }
        }

        const char *label_;
        const char *tag_;
        std::atomic<bool> stop_{ false };
        std::atomic<int> step_{ 0 };
        std::atomic<int> budget_s_{ 0 };
        std::atomic<long long> deadline_ms_{ 0 };
        std::thread thread_;
};

int hm_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\n", hm_tag, step, reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

// Occurrences of `needle` in the debug log written by setupDebug(). On Windows
// the log stream is a wrapper (debug.cpp, OutputDebugStreamA) whose flush does
// not reach the file buffer, and re-initialising the log there is unsafe (the
// wrapper keeps the first file's buffer). With MinGW's libstdc++ (BUFSIZ-sized
// filebuf buffer) a single write of 1100 bytes is larger than the buffer, so
// the filebuf writes its pending buffer together with it and everything logged
// before is on disk when the file is read. This relies on that buffer size, not
// on a general guarantee; on Linux it is harmless (there is no wrapper there
// and realDebugmsg's std::flush already reaches the file).
int hm_debug_log_count( const std::string &needle )
{
    DebugLog( D_INFO, D_MAIN ) << "headless-selftest log sync " << std::string( 1100, '.' );
    const std::string log = read_entire_file( PATH_INFO::debug().generic_u8string() );
    int n = 0;
    for( size_t at = log.find( needle ); at != std::string::npos;
         at = log.find( needle, at + needle.size() ) ) {
        ++n;
    }
    return n;
}

std::string hm_legacy_boot_file( const std::string &user_dir )
{
    return user_dir + "headless_mode_legacy_boot.txt";
}

int run_headless_mode_selftest_impl( const std::string &user_dir, const std::string &self_exe,
                                     int &step )
{
    std::string err;
    hm_watchdog watchdog( "el paso" );

    // Boot (the time is step 7). Whatever boot() did, steps 1-5 run with the
    // headless flags; step 6 checks what boot() itself set.
    step = 6;
    watchdog.arm( 6, 900 );
    const long long boot_start = hm_now_ms();
    if( !boot( "HeadlessModeSelfTest", user_dir, true, err ) ) {
        return hm_fail( 6, err );
    }
    const long long boot_ms = hm_now_ms() - boot_start;
    const bool boot_test_mode = test_mode;
    const bool boot_headless_mode = headless_mode;
    hm_line( std::string( "boot done ms=" ) + std::to_string( boot_ms ) + " test_mode=" +
             ( boot_test_mode ? "true" : "false" ) + " headless_mode=" +
             ( boot_headless_mode ? "true" : "false" ) );
    test_mode = false;
    headless_mode = true;

    // 1. debugmsg returns without blocking and reaches the debug log.
    // The "returns without blocking" half does NOT discriminate in a curses
    // build: catacurses::stdscr is null on the server, so the old debugmsg
    // already returned at once (it queued the prompt in buffered_prompts(),
    // which grew without limit). Only the "reaches the log" half can fail.
    step = 1;
    watchdog.arm( 1, 60 );
    {
        const std::string marker = "headless-selftest debugmsg marker " + std::to_string( hm_now_ms() );
        const long long t0 = hm_now_ms();
        debugmsg( "%s", marker );
        const long long ms = hm_now_ms() - t0;
        if( hm_debug_log_count( marker ) != 1 ) {
            return hm_fail( 1, "el mensaje de debugmsg no aparece en " +
                            PATH_INFO::debug().generic_u8string() );
        }
        hm_line( "step 1/7 OK debugmsg is in the debug log, returned in " + std::to_string( ms ) +
                 " ms (the no-block half does not discriminate in a curses build: without stdscr "
                 "the old debugmsg already returned)" );
    }

    // 2. query_yn returns its default answer ("no") without blocking.
    step = 2;
    watchdog.arm( 2, 60 );
    {
        const long long t0 = hm_now_ms();
        const bool answer = query_yn( "headless-selftest: ¿pregunta de prueba?" );
        const long long ms = hm_now_ms() - t0;
        if( answer ) {
            return hm_fail( 2, "query_yn respondió \"sí\"; la respuesta por defecto es \"no\"" );
        }
        hm_line( "step 2/7 OK query_yn returned the default answer (no) in " + std::to_string( ms ) +
                 " ms" );
    }

    // 3. A uilist is cancelled at once and logs the error.
    step = 3;
    watchdog.arm( 3, 60 );
    {
        const int logged_before = hm_debug_log_count( hm_uilist_log_text );
        uilist menu;
        menu.text = "headless-selftest menu";
        menu.addentry( 0, true, 'a', "option A" );
        menu.addentry( 1, true, 'b', "option B" );
        const long long t0 = hm_now_ms();
        menu.query();
        const long long ms = hm_now_ms() - t0;
        if( menu.ret != UILIST_CANCEL ) {
            return hm_fail( 3, "uilist devolvió " + std::to_string( menu.ret ) + ", se esperaba "
                            "UILIST_CANCEL (" + std::to_string( UILIST_CANCEL ) + ")" );
        }
        const int logged = hm_debug_log_count( hm_uilist_log_text ) - logged_before;
        if( logged != 1 ) {
            return hm_fail( 3, "uilist canceló pero el registro tiene " + std::to_string( logged ) +
                            " líneas nuevas \"" + hm_uilist_log_text + "\" (se esperaba 1)" );
        }
        hm_line( "step 3/7 OK uilist returned UILIST_CANCEL in " + std::to_string( ms ) +
                 " ms and logged the error" );
    }

    // 4. Character::dispose_item follows its normal path (rule site, class R):
    // it builds and queries its menu, which headless cancels (one more uilist
    // line in the log), and the item stays where it was. Under test_mode it
    // would return false at once without any menu.
    step = 4;
    watchdog.arm( 4, 60 );
    {
        avatar &u = get_avatar();
        item_location loc = u.i_add( item( itype_rock ) );
        if( !loc ) {
            return hm_fail( 4, "no se pudo dar una piedra al avatar" );
        }
        const item *const rock_ptr = loc.get_item();
        const int logged_before = hm_debug_log_count( hm_uilist_log_text );
        const bool disposed = u.dispose_item( std::move( loc ) );
        const int logged = hm_debug_log_count( hm_uilist_log_text ) - logged_before;
        if( logged != 1 ) {
            return hm_fail( 4, "dispose_item no llegó a su menú (líneas nuevas \"" +
                            std::string( hm_uilist_log_text ) + "\": " + std::to_string( logged ) +
                            "): tomó el atajo de test_mode" );
        }
        if( disposed ) {
            return hm_fail( 4, "dispose_item devolvió true con el menú cancelado" );
        }
        bool still_carried = false;
        u.visit_items( [&still_carried, rock_ptr]( const item * it, const item * ) {
            if( it == rock_ptr ) {
                still_carried = true;
                return VisitResponse::ABORT;
            }
            return VisitResponse::NEXT;
        } );
        if( !still_carried ) {
            return hm_fail( 4, "la piedra ya no está en el inventario tras cancelar" );
        }
        hm_line( "step 4/7 OK dispose_item took its normal path (menu built and cancelled, item "
                 "kept)" );
    }

    // 5. liquid_handler::handle_all_liquid ends (Ruling 6). It loops until the
    // liquid is handled and ignores handle_liquid()'s result; under headless
    // the liquid menu is cancelled every time, so without the headless-only
    // fallback (spill on the ground) the loop would never end and the
    // watchdog fires. Reached by crafting, butchery, heat sources and iuse.
    step = 5;
    watchdog.arm( 5, 60 );
    {
        avatar &u = get_avatar();
        map &here = get_map();
        const tripoint_bub_ms u_pos = u.pos_bub();
        const itype_id water( "water_clean" );
        const auto water_on_ground = [&here, &u_pos, &water]() {
            int charges = 0;
            for( const tripoint_bub_ms &p : here.points_in_radius( u_pos, 2 ) ) {
                for( const item &it : here.i_at( p ) ) {
                    if( it.typeId() == water ) {
                        charges += it.charges;
                    }
                }
            }
            return charges;
        };
        const auto water_carried = [&u, &water]() {
            int charges = 0;
            u.visit_items( [&charges, &water]( const item * it, const item * ) {
                if( it->typeId() == water ) {
                    charges += it->charges;
                }
                return VisitResponse::NEXT;
            } );
            return charges;
        };
        const item liquid( water, calendar::turn, 5 );
        if( liquid.charges != 5 ) {
            return hm_fail( 5, "el agua de prueba tiene " + std::to_string( liquid.charges ) +
                            " cargas, se esperaban 5" );
        }
        const int ground_before = water_on_ground();
        const int carried_before = water_carried();
        const long long t0 = hm_now_ms();
        liquid_handler::handle_all_liquid( liquid, 1 );
        const long long ms = hm_now_ms() - t0;
        const int ground_added = water_on_ground() - ground_before;
        const int carried_added = water_carried() - carried_before;
        if( ground_added != liquid.charges || carried_added != 0 ) {
            return hm_fail( 5, "handle_all_liquid terminó pero el agua no acabó en el suelo (suelo +" +
                            std::to_string( ground_added ) + ", personaje +" + std::to_string( carried_added ) +
                            ", se esperaba suelo +" + std::to_string( liquid.charges ) + " y personaje +0)" );
        }
        hm_line( "step 5/7 OK handle_all_liquid ended in " + std::to_string( ms ) +
                 " ms, water spilled on the ground (+" + std::to_string( ground_added ) +
                 " charges), character kept none" );
    }

    // 6. The boot itself ran with headless_mode and without test_mode, the map
    // is loaded and one world step completes.
    step = 6;
    watchdog.arm( 6, 120 );
    {
        if( boot_test_mode || !boot_headless_mode ) {
            return hm_fail( 6, std::string( "boot() dejó test_mode=" ) + ( boot_test_mode ? "true" :
                            "false" ) + " headless_mode=" + ( boot_headless_mode ? "true" : "false" ) +
                            " (se esperaba test_mode=false headless_mode=true)" );
        }
        map &here = get_map();
        const tripoint_bub_ms u_pos = get_avatar().pos_bub();
        int non_null = 0;
        for( const tripoint_bub_ms &p : here.points_in_radius( u_pos, 5 ) ) {
            if( here.ter( p ) != ter_str_id::NULL_ID().id() ) {
                ++non_null;
            }
        }
        if( non_null == 0 ) {
            return hm_fail( 6, "el mapa alrededor del avatar es t_null" );
        }
        const time_point before = calendar::turn;
        if( !server_world::step() ) {
            return hm_fail( 6, "server_world::step() devolvió false" );
        }
        const int delta = to_turns<int>( calendar::turn - before );
        if( delta != 1 ) {
            return hm_fail( 6, "un paso avanzó " + std::to_string( delta ) + " turnos" );
        }
        hm_line( "step 6/7 OK boot with test_mode=false headless_mode=true, map loaded "
                 "(non_null_tiles=" + std::to_string( non_null ) + "), one world step" );
    }
    shutdown();

    // 7. Boot time compared with the old test_mode boot (report only). The
    // old boot runs in a child process, after this engine is shut down.
    step = 7;
    watchdog.arm( 7, 960 );
    {
        if( self_exe.empty() ) {
            return hm_fail( 7, "falta la ruta del ejecutable para medir el arranque con test_mode" );
        }
        std::remove( hm_legacy_boot_file( user_dir ).c_str() );
        const std::string args = " --headless-mode-selftest-legacy-boot --user-dir \"" + user_dir + "\"";
#if defined(_WIN32)
        const std::string cmd = "\"\"" + self_exe + "\"" + args + "\"";
#else
        const std::string cmd = "\"" + self_exe + "\"" + args;
#endif
        hm_line( "measuring the old boot (test_mode) in a child process" );
        const int child_rc = std::system( cmd.c_str() );
        long long legacy_ms = -1;
        std::ifstream fin( hm_legacy_boot_file( user_dir ) );
        if( child_rc != 0 || !( fin >> legacy_ms ) || legacy_ms < 0 ) {
            return hm_fail( 7, "la medición del arranque con test_mode falló (código " +
                            std::to_string( child_rc ) + ")" );
        }
        fin.close();
        std::remove( hm_legacy_boot_file( user_dir ).c_str() );
        hm_line( "step 7/7 OK boot_ms headless_mode=" + std::to_string( boot_ms ) + " test_mode=" +
                 std::to_string( legacy_ms ) + " difference=" + std::to_string( boot_ms - legacy_ms ) +
                 " ms (report only; new world in both, the second boot reads data/ with a warm "
                 "file cache)" );
    }
    watchdog.disarm();
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

// Child of step 7: boots a new world the old way (test_mode) and writes the
// boot time in milliseconds to hm_legacy_boot_file().
int run_headless_mode_legacy_boot_impl( const std::string &user_dir )
{
    hm_watchdog watchdog( "el arranque con test_mode" );
    watchdog.arm( 7, 900 );
    std::string err;
    boot_with_test_mode = true;
    const long long t0 = hm_now_ms();
    if( !boot( "HeadlessModeSelfTestLegacy", user_dir, true, err ) ) {
        hm_line( "legacy boot failed: " + err );
        shutdown();
        return 1;
    }
    const long long ms = hm_now_ms() - t0;
    const bool flags_ok = test_mode && !headless_mode;
    shutdown();
    if( !flags_ok ) {
        hm_line( "legacy boot did not run with test_mode=true headless_mode=false" );
        return 1;
    }
    std::ofstream fout( hm_legacy_boot_file( user_dir ) );
    fout << ms << "\n";
    fout.close();
    if( !fout ) {
        hm_line( "cannot write " + hm_legacy_boot_file( user_dir ) );
        return 1;
    }
    hm_line( "legacy boot (test_mode) ms=" + std::to_string( ms ) );
    return 0;
}

// ---------------------------------------------------------------------------
// --avatars-selftest (stage-1 gate, Tasks 3-4): avatar registry, swap_avatar
// and per-avatar processing in the world step.

const char *const av_tag = "[avatars-selftest]";
constexpr int av_steps = 8;

void av_line( const std::string &line )
{
    std::printf( "%s %s\n", av_tag, line.c_str() );
    std::fflush( stdout );
}

int av_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\n", av_tag, step, reason.c_str() );
    std::fflush( stdout );
    shutdown();
    return 1;
}

// For a failure after which the accessors may return a destroyed avatar: the
// normal shutdown could touch it, so the process ends here.
[[noreturn]] void av_abort( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s (process aborted without shutdown: the accessors would "
                 "return a destroyed avatar)\n", av_tag, step, reason.c_str() );
    std::fflush( stdout );
    std::_Exit( 1 );
}

// For a failure inside a live swap_avatar scope: shutdown() frees `g` and the
// swap's destructor would then restore into the freed game, so the process
// ends here, before the scope closes.
[[noreturn]] void av_fail_in_swap( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s (process ended without shutdown: a swap_avatar scope "
                 "was still open)\n", av_tag, step, reason.c_str() );
    std::fflush( stdout );
    std::_Exit( 1 );
}

std::string av_ok( int step, const std::string &what )
{
    return "step " + std::to_string( step ) + "/" + std::to_string( av_steps ) + " OK " + what;
}

int av_item_count( const Character &c )
{
    int n = 0;
    c.visit_items( [&n]( const item *, const item * ) {
        ++n;
        return VisitResponse::NEXT;
    } );
    return n;
}

int av_count_items_of( const Character &c, const itype_id &type )
{
    int n = 0;
    c.visit_items( [&n, &type]( const item * it, const item * ) {
        if( it->typeId() == type ) {
            ++n;
        }
        return VisitResponse::NEXT;
    } );
    return n;
}

// The fields of an avatar the steps compare before and after.
struct av_snapshot {
    tripoint_abs_ms pos;
    int hp = 0;
    std::string name;
    int items = 0;
    int id = 0;
};

av_snapshot av_take( const avatar &a )
{
    av_snapshot s;
    s.pos = a.pos_abs();
    s.hp = a.get_hp();
    s.name = a.name;
    s.items = av_item_count( a );
    s.id = a.getID().get_value();
    return s;
}

std::string av_describe( const av_snapshot &s )
{
    return "pos=" + pos_str( s.pos ) + " hp=" + std::to_string( s.hp ) + " name=\"" + s.name +
           "\" items=" + std::to_string( s.items ) + " id=" + std::to_string( s.id );
}

bool av_same( const av_snapshot &a, const av_snapshot &b )
{
    return a.pos == b.pos && a.hp == b.hp && a.name == b.name && a.items == b.items &&
           a.id == b.id;
}

// Whether the three accessors all return `who`.
bool av_accessors_are( const avatar &who )
{
    const Character &c = who;
    const viewer &v = who;
    return &get_avatar() == &who && &get_player_character() == &c && &get_player_view() == &v;
}

std::string av_accessors_str()
{
    return "get_avatar()=\"" + get_avatar().name + "\" get_player_character()=\"" +
           get_player_character().name + "\"";
}

bool av_registered( const avatar *who )
{
    const std::vector<avatar *> all = g->all_avatars();
    return std::find( all.begin(), all.end(), who ) != all.end();
}

// The needs a world turn changes on its own (Character::update_body ->
// update_stomach, at every 5-minute boundary).
struct av_needs {
    int kcal = 0;
    int hunger = 0;
    int thirst = 0;
};

av_needs av_take_needs( const Character &c )
{
    av_needs n;
    n.kcal = c.get_stored_kcal();
    n.hunger = c.get_hunger();
    n.thirst = c.get_thirst();
    return n;
}

std::string av_needs_delta( const av_needs &before, const av_needs &after )
{
    return "kcal " + std::to_string( after.kcal - before.kcal ) + ", hunger " +
           std::to_string( after.hunger - before.hunger ) + ", thirst " +
           std::to_string( after.thirst - before.thirst );
}

bool av_needs_changed( const av_needs &before, const av_needs &after )
{
    return before.kcal != after.kcal || before.hunger != after.hunger ||
           before.thirst != after.thirst;
}

// The trace one server_world::step() must leave with a single avatar (the
// primary, character id `id`, no swap): the order of the single-avatar
// mirror before the registry (server_world_step.cpp at 680dc75), one tag per
// per-avatar block and per group of world blocks between them.
std::vector<std::string> av_single_avatar_trace( int id )
{
    const std::string s = ":" + std::to_string( id );
    return {
        "A:uncontrolled" + s,          // placeholder heal + set_moves( 0 )
        "W:begin",                     // is_game_over, new_game weather, gamemode
        "W:clock",                     // calendar::turn += 1
        "W:events",                    // dimensions .. hordes, nemesis
        "A:body" + s,                  // u.update_body()
        "W:weather-light-npc",         // update_weather .. perhaps_add_random_npc
        "A:activity" + s,              // u.activity.do_turn( u )
        "W:npc-sound-markers",         // NPC process_sound_markers
        "A:sounds" + s,                // process_sound_markers( &u )
        "W:reset-markers",             // sounds::reset_markers()
        "A:scent" + s,                 // scent.set + overmap_buffer.set_scent
        "W:scent-update-map",          // scent.update .. process_explosions
        "A:field" + s,                 // m.creature_in_field( u )
        "W:monsters",                  // process_sounds .. field emission
        "A:turn" + s,                  // u.process_turn() + handle_weather_effects
        "W:visibility",                // invalidate_visibility_cache
        "A:conditions" + s,            // bodytemp, wetness, wet morale, update_morale
        "W:npc-morale",                // NPC morale (1 min)
        "A:end" + s                    // check_and_recover_morale, volume, power
    };
}

std::string av_join( const std::vector<std::string> &v )
{
    std::string out;
    for( const std::string &s : v ) {
        out += ( out.empty() ? "" : " " ) + s;
    }
    return out;
}

// Turns the step trace off on every path out of a step.
struct av_trace_guard {
    explicit av_trace_guard( std::vector<std::string> *out ) {
        server_world::set_step_trace( out );
    }
    ~av_trace_guard() {
        server_world::set_step_trace( nullptr );
    }
    av_trace_guard( const av_trace_guard & ) = delete;
    av_trace_guard &operator=( const av_trace_guard & ) = delete;
};

int run_avatars_selftest_impl( const std::string &user_dir, int &step )
{
    std::string err;
    hm_watchdog watchdog( "el paso", av_tag );

    // 1. Boot: one avatar, the primary, and the three accessors return it.
    step = 1;
    watchdog.arm( 1, 900 );
    if( !boot( "AvatarsSelfTest", user_dir, true, err ) ) {
        return av_fail( 1, err );
    }
    watchdog.arm( 1, 60 );
    avatar &primary = get_avatar();
    {
        const std::vector<avatar *> all = g->all_avatars();
        if( all.size() != 1 ) {
            return av_fail( 1, "all_avatars().size() = " + std::to_string( all.size() ) +
                            " tras arrancar (se esperaba 1)" );
        }
        if( all.front() != &primary || !av_accessors_are( primary ) ) {
            return av_fail( 1, "all_avatars()[0] o los accesores no son el avatar primario" );
        }
        av_line( av_ok( 1, "boot, all_avatars().size()=1, get_avatar()/get_player_character()/"
                        "get_player_view() are the primary (" + av_describe( av_take( primary ) ) + ")" ) );
    }

    // 2. The server-side helper adds avatar B ("Juan"): two avatars, distinct
    // ID, free passable tile, primary unchanged field by field.
    step = 2;
    watchdog.arm( 2, 60 );
    const av_snapshot primary_before = av_take( primary );
    avatar *b = add_extra_avatar( "Juan", err );
    if( b == nullptr ) {
        return av_fail( 2, "add_extra_avatar: " + err );
    }
    {
        map &here = get_map();
        const std::vector<avatar *> all = g->all_avatars();
        if( all.size() != 2 || all[0] != &primary || all[1] != b ) {
            return av_fail( 2, "all_avatars() tiene " + std::to_string( all.size() ) +
                            " avatares o un orden inesperado (se esperaba {primario, Juan})" );
        }
        if( b->name != "Juan" ) {
            return av_fail( 2, "el avatar nuevo se llama \"" + b->name + "\"" );
        }
        if( !b->getID().is_valid() || b->getID() == primary.getID() ) {
            return av_fail( 2, "ID de personaje inválido o repetido: B=" +
                            std::to_string( b->getID().get_value() ) + " primario=" +
                            std::to_string( primary.getID().get_value() ) );
        }
        const tripoint_bub_ms bp = b->pos_bub();
        if( !here.inbounds( bp ) || !here.passable( bp ) || bp == primary.pos_bub() ||
            bp.z() != primary.pos_bub().z() || get_creature_tracker().creature_at<monster>( bp ) != nullptr ||
            get_creature_tracker().creature_at<npc>( bp ) != nullptr ) {
            return av_fail( 2, "la casilla de B " + pos_str( b->pos_abs() ) +
                            " no es libre y transitable (o es la del primario)" );
        }
        const av_snapshot primary_after = av_take( primary );
        if( !av_same( primary_before, primary_after ) ) {
            return av_fail( 2, "el primario cambió: antes " + av_describe( primary_before ) +
                            " después " + av_describe( primary_after ) );
        }
        if( !av_accessors_are( primary ) ) {
            return av_fail( 2, "tras añadir B los accesores ya no son el primario: " +
                            av_accessors_str() );
        }
        av_line( av_ok( 2, "add_extra_avatar(\"Juan\"): all_avatars().size()=2, B " +
                        av_describe( av_take( *b ) ) + " at distance " + std::to_string( rl_dist( bp,
                                primary.pos_bub() ) ) + ", primary unchanged (" + av_describe( primary_after ) + ")" ) );
    }

    // 3. swap_avatar: the three accessors follow the swap and come back to
    // the primary when the scope ends; nested (LIFO, also back to the primary
    // inside) and with an exception thrown inside and caught outside.
    step = 3;
    watchdog.arm( 3, 60 );
    {
        {
            swap_avatar as_b( *b );
            if( !av_accessors_are( *b ) || get_avatar().name != "Juan" ) {
                av_fail_in_swap( 3, "dentro de swap_avatar( B ): " + av_accessors_str() );
            }
        }
        if( !av_accessors_are( primary ) ) {
            return av_fail( 3, "al salir de swap_avatar( B ) no se restauró el primario: " +
                            av_accessors_str() );
        }
        {
            swap_avatar outer( *b );
            {
                swap_avatar inner( primary );
                if( !av_accessors_are( primary ) ) {
                    av_fail_in_swap( 3, "anidado: dentro de swap_avatar( primario ) " + av_accessors_str() );
                }
                {
                    swap_avatar innermost( *b );
                    if( !av_accessors_are( *b ) ) {
                        av_fail_in_swap( 3, "anidado: tercer nivel " + av_accessors_str() );
                    }
                }
                if( !av_accessors_are( primary ) ) {
                    av_fail_in_swap( 3, "anidado: al cerrar el tercer nivel " + av_accessors_str() );
                }
            }
            if( !av_accessors_are( *b ) ) {
                av_fail_in_swap( 3, "anidado: al cerrar el segundo nivel no volvió B: " +
                                 av_accessors_str() );
            }
        }
        if( !av_accessors_are( primary ) ) {
            return av_fail( 3, "anidado: al cerrar el primer nivel no volvió el primario: " +
                            av_accessors_str() );
        }
        bool caught = false;
        try {
            swap_avatar as_b( *b );
            swap_avatar again( *b ); // swapping to the current avatar is a no-op
            if( !av_accessors_are( *b ) ) {
                av_fail_in_swap( 3, "antes de la excepción: " + av_accessors_str() );
            }
            throw std::runtime_error( "avatars-selftest exception" );
        } catch( const std::runtime_error & ) {
            caught = true;
        }
        if( !caught || !av_accessors_are( primary ) ) {
            return av_fail( 3, "tras una excepción dentro de swap_avatar no se restauró el primario: " +
                            av_accessors_str() );
        }
        av_line( av_ok( 3, "swap_avatar( B ): the three accessors return \"Juan\" inside and the "
                        "primary after; nested B -> primary -> B unwinds LIFO; an exception thrown "
                        "inside restores the primary" ) );
    }

    // 4. remove_avatar() must not destroy an avatar that a live nested swap
    // will restore (Task 1 review Important #1). Without the check, the
    // removal would succeed and the end of the inner swap would put a freed
    // object back into current_avatar.
    step = 4;
    watchdog.arm( 4, 60 );
    {
        avatar *c = add_extra_avatar( "Ana", err );
        if( c == nullptr ) {
            return av_fail( 4, "add_extra_avatar( \"Ana\" ): " + err );
        }
        if( g->all_avatars().size() != 3 ) {
            return av_fail( 4, "se esperaban 3 avatares tras añadir Ana" );
        }
        // (a) swap_avatar s1( B ); swap_avatar s2( C ); remove_avatar( B ).
        {
            swap_avatar s1( *b );
            swap_avatar s2( *c );
            g->remove_avatar( *b );
            if( !av_registered( b ) ) {
                av_abort( 4, "remove_avatar( B ) destruyó a B con swap_avatar( B ) -> "
                          "swap_avatar( C ) vivos" );
            }
            if( !av_accessors_are( *c ) ) {
                av_fail_in_swap( 4, "(a) los accesores cambiaron: " + av_accessors_str() );
            }
        }
        // (b) Chain back to the primary: s1( B ); s2( primary ); remove( B ).
        // B is not current here, so a check of the current avatar alone
        // would not see it.
        {
            swap_avatar s1( *b );
            swap_avatar s2( primary );
            g->remove_avatar( *b );
            if( !av_registered( b ) ) {
                av_abort( 4, "remove_avatar( B ) destruyó a B con swap_avatar( B ) -> "
                          "swap_avatar( primario ) vivos" );
            }
        }
        if( !av_accessors_are( primary ) || b->name != "Juan" || g->all_avatars().size() != 3 ) {
            return av_fail( 4, "tras los intentos negados: " + av_accessors_str() + ", " +
                            std::to_string( g->all_avatars().size() ) + " avatares" );
        }
        // (c) Not over-broad: an avatar no live swap will restore can be
        // removed while a swap is alive.
        {
            swap_avatar s1( *b );
            g->remove_avatar( *c );
            if( av_registered( c ) || g->all_avatars().size() != 2 ) {
                av_fail_in_swap( 4, "(c) remove_avatar( C ) dentro de swap_avatar( B ) no quitó a C" );
            }
            if( !av_accessors_are( *b ) ) {
                av_fail_in_swap( 4, "(c) los accesores cambiaron: " + av_accessors_str() );
            }
        }
        if( !av_accessors_are( primary ) ) {
            return av_fail( 4, "al final: " + av_accessors_str() );
        }
        av_line( av_ok( 4, "remove_avatar( B ) refused under swap( B )->swap( C ) and under "
                        "swap( B )->swap( primary ); remove_avatar( C ) under swap( B ) allowed; "
                        "accessors valid, all_avatars().size()=2" ) );
    }

    // 5. remove_avatar( B ) outside any swap, then recreate B: the count goes
    // back to 1, IDs are not reused and the new B carries nothing of the old.
    step = 5;
    watchdog.arm( 5, 60 );
    {
        const int old_id = b->getID().get_value();
        const int rocks_before = av_count_items_of( *b, itype_rock );
        if( !b->i_add( item( itype_rock ) ) ) {
            return av_fail( 5, "no se pudo dar una piedra marcadora al viejo B" );
        }
        if( av_count_items_of( *b, itype_rock ) != rocks_before + 1 ) {
            return av_fail( 5, "la piedra marcadora no está en el inventario del viejo B" );
        }
        const av_snapshot primary_mid = av_take( primary );
        g->remove_avatar( *b );
        b = nullptr;
        const std::vector<avatar *> after_remove = g->all_avatars();
        if( after_remove.size() != 1 || after_remove.front() != &primary ) {
            return av_fail( 5, "tras remove_avatar( B ) hay " + std::to_string( after_remove.size() ) +
                            " avatares (se esperaba solo el primario)" );
        }
        const int highest_seen = g->assign_npc_id().get_value(); // also consumes one ID
        b = add_extra_avatar( "Juan", err );
        if( b == nullptr ) {
            return av_fail( 5, "add_extra_avatar( \"Juan\" ) otra vez: " + err );
        }
        const int new_id = b->getID().get_value();
        const std::vector<avatar *> all = g->all_avatars();
        if( all.size() != 2 || all[0] != &primary || all[1] != b ) {
            return av_fail( 5, "tras recrear B all_avatars() no es {primario, B nuevo}" );
        }
        if( new_id == old_id || new_id <= highest_seen ) {
            return av_fail( 5, "el ID se reutilizó o no avanza: viejo=" + std::to_string( old_id ) +
                            " nuevo=" + std::to_string( new_id ) + " último asignado=" +
                            std::to_string( highest_seen ) );
        }
        const int rocks_new = av_count_items_of( *b, itype_rock );
        if( rocks_new != rocks_before ) {
            return av_fail( 5, "el B nuevo tiene " + std::to_string( rocks_new ) +
                            " piedras (el viejo tenía " + std::to_string( rocks_before ) +
                            " + 1 marcadora): quedó rastro" );
        }
        if( !av_same( primary_mid, av_take( primary ) ) || !av_accessors_are( primary ) ) {
            return av_fail( 5, "el primario o los accesores cambiaron al quitar/recrear B" );
        }
        av_line( av_ok( 5, "remove_avatar( B ) -> 1 avatar; recreated B id=" +
                        std::to_string( new_id ) + " (old " + std::to_string( old_id ) +
                        ", not reused), no marker item, primary unchanged" ) );
    }

    // 6. What an activity of B sees while swapped in: handle_all_liquid works
    // on get_player_character() (see the inventory document), so under
    // swap_avatar( B ) the liquid lands at B's tile, not at the primary's.
    step = 6;
    watchdog.arm( 6, 60 );
    {
        map &here = get_map();
        const tripoint_bub_ms pp = primary.pos_bub();
        std::optional<tripoint_bub_ms> far_spot;
        for( const tripoint_bub_ms &p : closest_points_first( pp, SEEX * 2 ) ) {
            if( p.z() == pp.z() && rl_dist( p, pp ) >= 6 && internal::good_start_tile( here, p ) ) {
                far_spot = p;
                break;
            }
        }
        if( !far_spot ) {
            return av_fail( 6, "no hay casilla libre a 6 o más casillas del primario para B" );
        }
        b->setpos( here, *far_spot );
        const itype_id water( "water_clean" );
        const auto water_near = [&here, &water]( const tripoint_bub_ms & centre ) {
            int charges = 0;
            for( const tripoint_bub_ms &p : here.points_in_radius( centre, 2 ) ) {
                for( const item &it : here.i_at( p ) ) {
                    if( it.typeId() == water ) {
                        charges += it.charges;
                    }
                }
            }
            return charges;
        };
        const tripoint_bub_ms bp = b->pos_bub();
        const int near_b_before = water_near( bp );
        const int near_primary_before = water_near( pp );
        const item liquid( water, calendar::turn, 5 );
        {
            swap_avatar as_b( *b );
            liquid_handler::handle_all_liquid( liquid, 1 );
        }
        const int near_b = water_near( bp ) - near_b_before;
        const int near_primary = water_near( pp ) - near_primary_before;
        if( near_b != liquid.charges || near_primary != 0 ) {
            return av_fail( 6, "bajo swap_avatar( B ) el agua cayó junto a B +" +
                            std::to_string( near_b ) + " y junto al primario +" +
                            std::to_string( near_primary ) + " (se esperaba B +" +
                            std::to_string( liquid.charges ) + ", primario +0)" );
        }
        if( !av_accessors_are( primary ) ) {
            return av_fail( 6, "tras el swap: " + av_accessors_str() );
        }
        av_line( av_ok( 6, "handle_all_liquid under swap_avatar( B ) spilled at B's tile (+" +
                        std::to_string( near_b ) + " charges at distance " + std::to_string( rl_dist( bp,
                                pp ) ) + " from the primary, +0 near the primary)" ) );
    }

    // 7. Two avatars (the primary and B, 6+ tiles apart), 60 server_world::
    // step(): the calendar advances EXACTLY 60 turns (the clock is not
    // advanced once per avatar); process_avatar() completes once for each
    // avatar on every turn (counter checked after each step); a marker
    // effect loses exactly 60 turns on both (process_turn() ran once per
    // turn for each); both avatars' needs change at the 5-minute boundary
    // placed inside the window (update_body() ran for both); and nothing
    // else of either changed (position, HP, name, items, id).
    step = 7;
    watchdog.arm( 7, 600 );
    {
        const int pid = primary.getID().get_value();
        const int bid = b->getID().get_value();
        // Pre-steps (with both avatars) so that a 5-minute boundary falls
        // 30 turns into the window.
        const int period = to_turns<int>( 5_minutes );
        const int pre = ( period - ( to_turn<int>( calendar::turn ) + 30 ) % period ) % period;
        for( int i = 0; i < pre; ++i ) {
            if( !server_world::step() ) {
                return av_fail( 7, "game over en el paso previo " + std::to_string( i + 1 ) );
            }
        }
        const efftype_id marker( "took_prozac_visible" );
        primary.add_effect( marker, 3600_turns );
        b->add_effect( marker, 3600_turns );
        const time_duration marker_p_before = primary.get_effect_dur( marker );
        const time_duration marker_b_before = b->get_effect_dur( marker );
        const av_snapshot p_before = av_take( primary );
        const av_snapshot b_before = av_take( *b );
        const av_needs p_needs_before = av_take_needs( primary );
        const av_needs b_needs_before = av_take_needs( *b );
        server_world::reset_process_avatar_counts();
        const time_point t0 = calendar::turn;
        for( int k = 1; k <= 60; ++k ) {
            if( !server_world::step() ) {
                return av_fail( 7, "game over en el paso " + std::to_string( k ) );
            }
            const int cp = server_world::process_avatar_count( pid );
            const int cb = server_world::process_avatar_count( bid );
            if( cp != k || cb != k ) {
                return av_fail( 7, "tras " + std::to_string( k ) + " pasos process_avatar se completó " +
                                std::to_string( cp ) + " veces para el primario y " + std::to_string( cb ) +
                                " para B (se esperaba " + std::to_string( k ) + " para cada uno)" );
            }
        }
        const int advanced = to_turns<int>( calendar::turn - t0 );
        if( advanced != 60 ) {
            return av_fail( 7, "el calendario avanzó " + std::to_string( advanced ) +
                            " turnos en 60 pasos (se esperaba exactamente 60)" );
        }
        const int marker_p = to_turns<int>( marker_p_before - primary.get_effect_dur( marker ) );
        const int marker_b = to_turns<int>( marker_b_before - b->get_effect_dur( marker ) );
        if( marker_p != 60 || marker_b != 60 ) {
            return av_fail( 7, "el efecto marcador perdió " + std::to_string( marker_p ) +
                            " turnos en el primario y " + std::to_string( marker_b ) +
                            " en B (se esperaba 60 en cada uno: process_turn() una vez por turno)" );
        }
        const av_needs p_needs_after = av_take_needs( primary );
        const av_needs b_needs_after = av_take_needs( *b );
        if( !av_needs_changed( p_needs_before, p_needs_after ) ||
            !av_needs_changed( b_needs_before, b_needs_after ) ) {
            return av_fail( 7, "las necesidades no cambiaron en el límite de 5 minutos: primario (" +
                            av_needs_delta( p_needs_before, p_needs_after ) + "), B (" +
                            av_needs_delta( b_needs_before, b_needs_after ) + ")" );
        }
        // HP is not compared for equality: the policy heals both to their
        // CURRENT max at the start of every step and the max itself is
        // recalculated during the turn (observed: the primary 981 -> 1002),
        // so it is a turn effect. Both must be alive.
        const av_snapshot p_after = av_take( primary );
        const av_snapshot b_after = av_take( *b );
        const bool both_alive = p_after.hp > 0 && b_after.hp > 0 && !primary.is_dead_state() &&
                                !b->is_dead_state();
        av_snapshot p_cmp = p_after;
        av_snapshot b_cmp = b_after;
        p_cmp.hp = p_before.hp;
        b_cmp.hp = b_before.hp;
        if( !both_alive || !av_same( p_before, p_cmp ) || !av_same( b_before, b_cmp ) ) {
            return av_fail( 7, "cambió algo más que los efectos del turno: primario antes " +
                            av_describe( p_before ) + " después " + av_describe( p_after ) + "; B antes " +
                            av_describe( b_before ) + " después " + av_describe( b_after ) );
        }
        if( !av_accessors_are( primary ) || g->all_avatars().size() != 2 ) {
            return av_fail( 7, "tras los pasos: " + av_accessors_str() + ", " +
                            std::to_string( g->all_avatars().size() ) + " avatares" );
        }
        av_line( av_ok( 7, "2 avatars, " + std::to_string( pre ) + " pre-steps + 60 step(): calendar +" +
                        std::to_string( advanced ) + ", process_avatar completed k times for each "
                        "avatar after every step k (primary " + std::to_string(
                            server_world::process_avatar_count( pid ) ) + ", B " + std::to_string(
                            server_world::process_avatar_count( bid ) ) + "), marker effect -" +
                        std::to_string( marker_p ) + "/-" + std::to_string( marker_b ) +
                        " turns, needs at the 5-minute boundary: primary (" +
                        av_needs_delta( p_needs_before, p_needs_after ) + "), B (" +
                        av_needs_delta( b_needs_before, b_needs_after ) +
                        "), position/name/items/id unchanged and alive for both (hp primary " +
                        std::to_string( p_before.hp ) + "->" + std::to_string( p_after.hp ) + ", B " +
                        std::to_string( b_before.hp ) + "->" + std::to_string( b_after.hp ) + ")" ) );
    }

    // 8. One avatar: the world step is the pre-registry one. The state of a
    // single-avatar run cannot be compared with a run of the old code (the
    // old step() is gone from the binary, the world cannot be rewound in
    // process, and a second process boots a different random world), so the
    // executed calls are compared instead: after remove_avatar( B ), each of
    // 60 step() must leave exactly av_single_avatar_trace() (the old order,
    // every per-avatar block once, on the primary, never inside a swap), the
    // counter reaches 60 and the marker effect loses 60 turns.
    step = 8;
    watchdog.arm( 8, 300 );
    {
        g->remove_avatar( *b );
        b = nullptr;
        if( g->all_avatars().size() != 1 || !av_accessors_are( primary ) ) {
            return av_fail( 8, "tras remove_avatar( B ) no queda solo el primario" );
        }
        const int pid = primary.getID().get_value();
        const std::vector<std::string> expected = av_single_avatar_trace( pid );
        const efftype_id marker( "took_prozac_visible" );
        const time_duration marker_before = primary.get_effect_dur( marker );
        server_world::reset_process_avatar_counts();
        const time_point t0 = calendar::turn;
        std::vector<std::string> trace;
        {
            av_trace_guard tracing( &trace );
            for( int k = 1; k <= 60; ++k ) {
                trace.clear();
                if( !server_world::step() ) {
                    return av_fail( 8, "game over en el paso " + std::to_string( k ) );
                }
                if( trace != expected ) {
                    return av_fail( 8, "paso " + std::to_string( k ) + ": llamadas ejecutadas [" +
                                    av_join( trace ) + "] distintas de las de un solo avatar [" +
                                    av_join( expected ) + "]" );
                }
            }
        }
        const int advanced = to_turns<int>( calendar::turn - t0 );
        const int count = server_world::process_avatar_count( pid );
        const int marker_lost = to_turns<int>( marker_before - primary.get_effect_dur( marker ) );
        if( advanced != 60 || count != 60 || marker_lost != 60 ) {
            return av_fail( 8, "calendario +" + std::to_string( advanced ) + ", process_avatar " +
                            std::to_string( count ) + " veces, efecto marcador -" +
                            std::to_string( marker_lost ) + " (se esperaba 60, 60 y 60)" );
        }
        av_line( av_ok( 8, "1 avatar, 60 step(): every step executed exactly the " +
                        std::to_string( expected.size() ) + " single-avatar blocks in the pre-registry "
                        "order, no swap_avatar (" + av_join( expected ) + "); calendar +60, "
                        "process_avatar 60, marker effect -60" ) );
    }

    watchdog.arm( 8, 120 );
    shutdown();
    watchdog.disarm();
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace

int run_avatars_selftest( const std::string &user_dir )
{
    int step = 0;
    try {
        return run_avatars_selftest_impl( user_dir, step );
    } catch( const std::exception &e ) {
        return av_fail( step, std::string( "excepción: " ) + e.what() );
    }
}

int run_headless_mode_selftest( const std::string &user_dir, const std::string &self_exe )
{
    int step = 0;
    try {
        return run_headless_mode_selftest_impl( user_dir, self_exe, step );
    } catch( const std::exception &e ) {
        return hm_fail( step, std::string( "excepción: " ) + e.what() );
    }
}

int run_headless_mode_legacy_boot( const std::string &user_dir )
{
    try {
        return run_headless_mode_legacy_boot_impl( user_dir );
    } catch( const std::exception &e ) {
        hm_line( std::string( "legacy boot exception: " ) + e.what() );
        shutdown();
        return 1;
    }
}

int run_zones_measure( const std::string &user_dir )
{
    try {
        return run_zones_measure_impl( user_dir );
    } catch( const std::exception &e ) {
        mline( std::string( "error exception: " ) + e.what() );
        shutdown();
        return 1;
    }
}

int run_zones_selftest_phase2( const std::string &user_dir, const std::string &expect )
{
    try {
        return run_zones_phase2_impl( user_dir, expect );
    } catch( const std::exception &e ) {
        return zones_reload_fail( std::string( "excepción: " ) + e.what() );
    }
}

int run_zones_selftest( const std::string &user_dir, const std::string &self_exe )
{
    int step = 0;
    try {
        return run_zones_selftest_impl( user_dir, self_exe, step );
    } catch( const std::exception &e ) {
        return zones_fail( step, std::string( "excepción: " ) + e.what() );
    }
}

int run_world_selftest( const std::string &user_dir )
{
    int step = 0;
    try {
        return run_world_selftest_impl( user_dir, step );
    } catch( const std::exception &e ) {
        return world_fail( step, std::string( "excepción: " ) + e.what() );
    }
}

int run_selftest( const std::string &user_dir, const std::string &self_exe )
{
    int step = 0;
    try {
        return run_selftest_impl( user_dir, self_exe, step );
    } catch( const std::exception &e ) {
        return selftest_fail( step, std::string( "excepción: " ) + e.what() );
    }
}

int run_selftest_phase2( const std::string &user_dir, int expected_turn,
                         const std::string &marker_spec )
{
    try {
        return run_phase2_impl( user_dir, expected_turn, marker_spec );
    } catch( const std::exception &e ) {
        return reload_fail( std::string( "excepción: " ) + e.what() );
    }
}

} // namespace server_headless
