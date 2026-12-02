add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/third-party)

# third-party adds two Windows SDK libraries (for snmalloc) on every platform;
# elsewhere the linker cannot find them, so drop them outside Windows.
if (NOT WIN32)
    get_target_property(_third_party_libs third-party INTERFACE_LINK_LIBRARIES)
    list(REMOVE_ITEM _third_party_libs Synchronization.lib WindowsApp.lib)
    set_property(TARGET third-party PROPERTY INTERFACE_LINK_LIBRARIES ${_third_party_libs})
endif ()

set(MAIN_CPP ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp)
set(MESSAGES_CPP ${CMAKE_CURRENT_SOURCE_DIR}/messages.cpp)
set(RESOURCE_RC ${CMAKE_CURRENT_SOURCE_DIR}/resource.rc)

if (WIN32)
    set(RSRC_RC_DEP "${CMAKE_SOURCE_DIR}/data/cataicon.ico")
    set(RSRC_RC_DEP "${RSRC_RC_DEP};${CMAKE_SOURCE_DIR}/data/application_manifest.xml")
    set_source_files_properties(
            ${RESOURCE_RC}
            PROPERTIES
            OBJECT_DEPENDS "${RSRC_RC_DEP}")
endif ()

file(GLOB CATACLYSM_DDA_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cata_allocator_c.c)

if (MSVC)
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/mapgen.cpp
        PROPERTIES COMPILE_OPTIONS "/bigobj"
    )
endif()

# game.h forward-declares server_world::step() (engine header) and
# server_world_step.h declares it again; -Wredundant-decls (enabled outside
# Windows) flags that. Keep the warning visible but do not fail the build.
if (NOT WIN32)
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/server_headless.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/server_main.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/server_world_step.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/server_zone.cpp
        PROPERTIES COMPILE_OPTIONS "-Wno-error=redundant-decls"
    )
endif ()

if (NOT WARN_STALE_DATA)
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/flexbuffer_cache.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/options.cpp
        PROPERTIES COMPILE_DEFINITIONS NO_STALE_DATA_WARN
    )
endif()

set(SERVER_MAIN_CPP ${CMAKE_CURRENT_SOURCE_DIR}/server_main.cpp)
# Server-side net sources (no game headers, no flatbuffers)
set(NET_SERVER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/net_server.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/net_client.cpp)

# Client-side net sources (depend on game headers — only for game targets)
set(NET_CLIENT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/net_coop.cpp)

set(NET_SOURCES ${NET_SERVER_SOURCES} ${NET_CLIENT_SOURCES})

# PostgreSQL and join-ticket modules of the dedicated server (-DDB=ON): they
# include libpq-fe.h / OpenSSL headers, so they never go into the engine
# object library; only cataclysm-server compiles them, and only with DB=ON.
set(SERVER_DB_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/server_db.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_ticket.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_character_spike.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_characters.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_characters_selftest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_db_writer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_admission.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_admission_selftest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_persistence.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/server_persistence_selftest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/net_ticket_client.cpp)

# Headless test client of the ticket handshake (I3, Task 11): its own target,
# never part of the engine object library.
set(PROBE_MAIN_CPP ${CMAKE_CURRENT_SOURCE_DIR}/probe_main.cpp)

list(REMOVE_ITEM CATACLYSM_DDA_SOURCES ${MAIN_CPP} ${MESSAGES_CPP} ${SERVER_MAIN_CPP} ${PROBE_MAIN_CPP})
list(REMOVE_ITEM CATACLYSM_DDA_SOURCES ${NET_SOURCES})
list(REMOVE_ITEM CATACLYSM_DDA_SOURCES ${SERVER_DB_SOURCES})

file(GLOB CATACLYSM_DDA_HEADERS ${CMAKE_CURRENT_SOURCE_DIR}/*.h)

# Get GIT version strings
add_custom_target(
        get_version
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/version.h
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_custom_command(
        OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/version.h
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/version.cmake
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Inject networking sources into game targets when NET=ON
if (NET)
    list(APPEND CATACLYSM_DDA_SOURCES ${NET_SOURCES})  # server + client side
endif ()

# Build tiles version if requested
if (TILES)
    add_library(
            cataclysm-tiles-common OBJECT
            ${CATACLYSM_DDA_SOURCES}
            ${CATACLYSM_DDA_HEADERS})
    target_include_directories(cataclysm-tiles-common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

    target_link_libraries(cataclysm-tiles-common PUBLIC third-party)
    if (NET)
        target_link_libraries(cataclysm-tiles-common PUBLIC enet)
    endif ()

    if (WIN32)
        add_definitions(-DUSE_WINMAIN)
        add_executable(
                cataclysm-tiles WIN32
                ${MAIN_CPP}
                ${MESSAGES_CPP}
                ${RESOURCE_RC})
        if(MSYS2)
            set(_KEEP $<$<CONFIG:RelWithDebInfo,Debug>:objcopy
            --only-keep-debug
            $<TARGET_FILE:cataclysm-tiles>
            $<TARGET_FILE:cataclysm-tiles>.debug
            >)
            set(_STRIP $<$<CONFIG:RelWithDebInfo,Debug>:objcopy
            --strip-unneeded
            --add-gnu-debuglink=$<TARGET_FILE:cataclysm-tiles>.debug
            $<TARGET_FILE:cataclysm-tiles>
            >)
            add_custom_command(TARGET cataclysm-tiles POST_BUILD
                COMMAND "${_KEEP}"
                COMMAND "${_STRIP}"
                COMMAND_EXPAND_LISTS
            )
        else()
            # Use only our RT_MANIFEST from resource.rc
            target_link_options(cataclysm-tiles PRIVATE
                "LINKER:/MANIFEST:NO"
            )
        endif()
    else ()
        add_executable(cataclysm-tiles
                ${MAIN_CPP}
                ${MESSAGES_CPP})
    endif ()

    add_dependencies(cataclysm-tiles-common get_version)

    target_link_libraries(cataclysm-tiles PRIVATE cataclysm-tiles-common)
    target_compile_definitions(cataclysm-tiles-common PUBLIC TILES )
    if(NOT "${CMAKE_EXPORT_COMPILE_COMMANDS}")
        target_precompile_headers(cataclysm-tiles-common PUBLIC
            "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/pch/main-pch.hpp>")
    endif ()
    if (LOCALIZE)
        target_include_directories(cataclysm-tiles-common PUBLIC
                ${LIBINTL_INCLUDE_DIR}
                ${ICONV_INCLUDE_DIR})
        target_link_libraries(cataclysm-tiles-common PUBLIC
                ${LIBINTL_LIBRARIES}
                ${ICONV_LIBRARIES})
    endif ()

    if (CMAKE_USE_PTHREADS_INIT)
        target_compile_options(cataclysm-tiles-common PUBLIC "-pthread")
    endif ()

    if (CMAKE_THREAD_LIBS_INIT)
        target_link_libraries(cataclysm-tiles-common PUBLIC ${CMAKE_THREAD_LIBS_INIT})
    endif ()

    if (NOT DYNAMIC_LINKING)
        target_link_libraries(cataclysm-tiles-common PUBLIC
            SDL2::SDL2-static
            SDL2_image::SDL2_image-static
            SDL2_ttf::SDL2_ttf-static
        )
    else()
        target_link_libraries(cataclysm-tiles-common PUBLIC
            SDL2::SDL2
            SDL2_image::SDL2_image
            SDL2_ttf::SDL2_ttf
        )
    endif ()
    if (SOUND)
        if (NOT DYNAMIC_LINKING)
            target_link_libraries(cataclysm-tiles-common PUBLIC
                SDL2_mixer::SDL2_mixer-static
            )
        else()
            target_link_libraries(cataclysm-tiles-common PUBLIC
                SDL2_mixer::SDL2_mixer
            )
        endif()
        add_definitions(-DSDL_SOUND)
    endif ()

    if (WIN32)
        # Global settings for Windows targets (at end)
        target_link_libraries(cataclysm-tiles-common PUBLIC gdi32.lib)
        target_link_libraries(cataclysm-tiles-common PUBLIC winmm.lib)
        target_link_libraries(cataclysm-tiles-common PUBLIC imm32.lib)
        target_link_libraries(cataclysm-tiles-common PUBLIC ole32.lib)
        target_link_libraries(cataclysm-tiles-common PUBLIC oleaut32.lib)
        target_link_libraries(cataclysm-tiles-common PUBLIC version.lib)
        target_link_libraries(cataclysm-tiles-common PUBLIC setupapi.lib)
        if (SOUND)
            target_link_libraries(cataclysm-tiles-common PUBLIC shlwapi.lib)
            target_link_libraries(cataclysm-tiles-common PUBLIC dwrite.lib)
        endif()
        if (BACKTRACE)
            target_link_libraries(cataclysm-tiles-common PUBLIC dbghelp.lib)
            if (LIBBACKTRACE)
                target_link_libraries(cataclysm-tiles-common PUBLIC backtrace)
            endif ()
        endif ()
    elseif (APPLE)
        target_link_libraries(cataclysm-tiles-common PUBLIC "-framework CoreFoundation")
    endif ()

    if (LIBBACKTRACE)
        target_link_libraries(cataclysm-tiles-common PUBLIC backtrace)
    endif ()

    if (RELEASE)
        install(TARGETS cataclysm-tiles RUNTIME)
    endif ()

    if (TARGET ZLIB::ZLIB)
        target_link_libraries(cataclysm-tiles-common PUBLIC ZLIB::ZLIB)
    else()
        target_link_libraries(cataclysm-tiles-common PUBLIC ${ZLIB_LIBRARIES})
    endif()

endif ()

# Build curses version if requested
if (CURSES)
    add_library(cataclysm-common OBJECT
            ${CATACLYSM_DDA_SOURCES}
            ${CATACLYSM_DDA_HEADERS})
    target_include_directories(cataclysm-common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(cataclysm-common PUBLIC third-party)
    if (NET)
        target_link_libraries(cataclysm-common PUBLIC enet)
    endif ()

    if (WIN32)
        add_executable(cataclysm
                ${MAIN_CPP}
                ${MESSAGES_CPP}
                ${RESOURCE_RC})
        if(NOT MINGW)
            # Use only our RT_MANIFEST from resource.rc
            target_link_options(cataclysm PRIVATE
                "LINKER:/MANIFEST:NO"
            )
        endif()
    else ()
        add_executable(cataclysm
                ${MAIN_CPP}
                ${MESSAGES_CPP})
    endif ()

    add_dependencies(cataclysm-common get_version)
    target_link_libraries(cataclysm PRIVATE cataclysm-common)

    if (LOCALIZE)
        target_include_directories(cataclysm-common PUBLIC
                ${LIBINTL_INCLUDE_DIR}
                ${ICONV_INCLUDE_DIR})
        target_link_libraries(cataclysm-common PUBLIC
                ${LIBINTL_LIBRARIES}
                ${ICONV_LIBRARIES})
    endif ()

    target_include_directories(cataclysm-common PUBLIC
        ${CURSES_INCLUDE_DIR} ${NCURSES_INCLUDE_DIRS}
    )
    target_link_libraries(cataclysm-common PUBLIC ${CURSES_LIBRARIES})

    if (CMAKE_USE_PTHREADS_INIT)
        target_compile_options(cataclysm-common PUBLIC "-pthread")
    endif ()

    if (CMAKE_THREAD_LIBS_INIT)
        target_link_libraries(cataclysm-common PUBLIC ${CMAKE_THREAD_LIBS_INIT})
    endif ()

    if (WIN32)
        # Global settings for Windows targets (at end)
        if(USE_PDCURSES)
            target_compile_definitions(cataclysm-common PUBLIC USE_PDCURSES)
        endif()
        target_link_libraries(cataclysm-common PUBLIC gdi32.lib)
        target_link_libraries(cataclysm-common PUBLIC winmm.lib)
        target_link_libraries(cataclysm-common PUBLIC imm32.lib)
        target_link_libraries(cataclysm-common PUBLIC ole32.lib)
        target_link_libraries(cataclysm-common PUBLIC oleaut32.lib)
        target_link_libraries(cataclysm-common PUBLIC version.lib)
        if (BACKTRACE)
            target_link_libraries(cataclysm-common PUBLIC dbghelp.lib)
        endif ()
    elseif (APPLE)
        target_link_libraries(cataclysm-common PUBLIC "-framework CoreFoundation")
    endif ()

    if (LIBBACKTRACE)
        target_link_libraries(cataclysm-common PUBLIC backtrace)
    endif ()

    if (RELEASE)
        install(TARGETS cataclysm RUNTIME)
    endif ()

    if (TARGET ZLIB::ZLIB)
        target_link_libraries(cataclysm-common PUBLIC ZLIB::ZLIB)
    else()
        target_link_libraries(cataclysm-common PUBLIC ${ZLIB_LIBRARIES})
    endif()
endif ()

# Dedicated co-op server (requires -DNET=ON). Runs the full engine headless,
# so it links the engine object library; net_*.cpp and server_headless.cpp
# come in through CATACLYSM_DDA_SOURCES.
if (NET)
    if (TARGET cataclysm-common)
        set(SERVER_ENGINE_TARGET cataclysm-common)
    elseif (TARGET cataclysm-tiles-common)
        set(SERVER_ENGINE_TARGET cataclysm-tiles-common)
    else ()
        message(FATAL_ERROR
            "NET=ON requires an engine target: enable CURSES or TILES to build cataclysm-server")
    endif ()

    add_executable(cataclysm-server
        ${SERVER_MAIN_CPP}
        ${MESSAGES_CPP})

    add_dependencies(cataclysm-server get_version)
    target_include_directories(cataclysm-server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_features(cataclysm-server PRIVATE cxx_std_17)
    target_compile_definitions(cataclysm-server PRIVATE NET_ENABLED)
    target_link_libraries(cataclysm-server PRIVATE ${SERVER_ENGINE_TARGET} enet)

    if (CMAKE_THREAD_LIBS_INIT)
        target_link_libraries(cataclysm-server PRIVATE ${CMAKE_THREAD_LIBS_INIT})
    endif ()

    if (DB)
        # PostgreSQL (libpq) and OpenSSL, for cataclysm-server ONLY: every
        # source, definition, include and library below is PRIVATE to this
        # target, so the engine object library and the client are not rebuilt.
        if (NOT DYNAMIC_LINKING)
            set(OPENSSL_USE_STATIC_LIBS TRUE)
        endif ()
        find_package(OpenSSL REQUIRED)

        # libpq: located through pkg-config (MSYS2's
        # mingw-w64-ucrt-x86_64-postgresql ships libpq.pc) or, without it, in
        # $MSYSTEM_PREFIX / C:/msys64/ucrt64.
        if (PKG_CONFIG_FOUND)
            pkg_check_modules(CATA_PQ QUIET libpq)
        endif ()
        set(CATA_PQ_HINTS ${CATA_PQ_LIBRARY_DIRS})
        if (DEFINED ENV{MSYSTEM_PREFIX})
            list(APPEND CATA_PQ_HINTS "$ENV{MSYSTEM_PREFIX}")
        endif ()
        list(APPEND CATA_PQ_HINTS "C:/msys64/ucrt64")
        find_path(CATA_LIBPQ_INCLUDE_DIR libpq-fe.h
            HINTS ${CATA_PQ_INCLUDE_DIRS} ${CATA_PQ_HINTS} PATH_SUFFIXES include include/postgresql)
        if (WIN32 AND NOT DYNAMIC_LINKING)
            # The engine links statically (-static), but libpq goes through
            # its IMPORT library (libpq.dll at run time): the static libpq.a
            # carries its own pthread emulation (pthread-win32.c), which
            # clashes with winpthread (std::thread) at link time ("multiple
            # definition of pthread_mutex_lock"), and its libpq.pc static
            # list is incomplete (pgcommon_shlib, libiconv) and would put a
            # system -lzstd ahead of the engine's bundled zstd. The DLL
            # brings its own dependencies (OpenSSL, libintl...).
            # (Own cache variable per kind, so switching DYNAMIC_LINKING
            # never reuses the other kind's cached path; no NO_CACHE, which
            # needs CMake 3.21 while the project declares 3.20.)
            find_library(CATA_LIBPQ_IMPORT_LIBRARY NAMES libpq.dll.a
                HINTS ${CATA_PQ_HINTS} PATH_SUFFIXES lib)
            set(CATA_LIBPQ_LIBRARY ${CATA_LIBPQ_IMPORT_LIBRARY})
        else ()
            find_library(CATA_LIBPQ_PLAIN_LIBRARY NAMES pq libpq
                HINTS ${CATA_PQ_HINTS} PATH_SUFFIXES lib)
            set(CATA_LIBPQ_LIBRARY ${CATA_LIBPQ_PLAIN_LIBRARY})
        endif ()
        if (NOT CATA_LIBPQ_INCLUDE_DIR OR NOT CATA_LIBPQ_LIBRARY)
            message(FATAL_ERROR
                "DB=ON: libpq not found (libpq-fe.h / libpq library). \
                 On MSYS2 UCRT64: pacman -S --needed mingw-w64-ucrt-x86_64-postgresql")
        endif ()
        set(CATA_LIBPQ_LIBRARIES ${CATA_LIBPQ_LIBRARY})
        set(CATA_LIBPQ_INCLUDE_DIRS ${CATA_LIBPQ_INCLUDE_DIR})
        if (CATA_PQ_VERSION)
            set(CATA_LIBPQ_VERSION ${CATA_PQ_VERSION})
        else ()
            set(CATA_LIBPQ_VERSION "unknown")
        endif ()

        # Do not pass the compiler's own system include directory again as
        # -I (it would reorder the system headers); keep only extra ones.
        set(CATA_LIBPQ_EXTRA_INCLUDES "")
        foreach (dir IN LISTS CATA_LIBPQ_INCLUDE_DIRS)
            get_filename_component(real_dir "${dir}" REALPATH)
            set(is_implicit FALSE)
            foreach (implicit IN LISTS CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
                get_filename_component(real_implicit "${implicit}" REALPATH)
                if (real_dir STREQUAL real_implicit)
                    set(is_implicit TRUE)
                endif ()
            endforeach ()
            if (NOT is_implicit)
                list(APPEND CATA_LIBPQ_EXTRA_INCLUDES "${real_dir}")
            endif ()
        endforeach ()

        target_sources(cataclysm-server PRIVATE ${SERVER_DB_SOURCES})
        target_compile_definitions(cataclysm-server PRIVATE CATA_SERVER_DB)
        if (CATA_LIBPQ_EXTRA_INCLUDES)
            target_include_directories(cataclysm-server SYSTEM PRIVATE ${CATA_LIBPQ_EXTRA_INCLUDES})
        endif ()
        target_link_libraries(cataclysm-server PRIVATE ${CATA_LIBPQ_LIBRARIES} OpenSSL::Crypto)

        message(STATUS "Co-op database: ENABLED — cataclysm-server links libpq "
            "${CATA_LIBPQ_VERSION} and OpenSSL ${OPENSSL_VERSION}")
    else ()
        message(STATUS "Co-op database: disabled (DB=OFF) — cataclysm-server without libpq/OpenSSL")
    endif ()

    if (WIN32)
        target_link_libraries(cataclysm-server PRIVATE ws2_32 winmm)
    endif ()

    if (RELEASE)
        install(TARGETS cataclysm-server RUNTIME)
    endif ()

    # cataclysm-probe (I3, Task 11): ticket-handshake test client. No engine
    # objects, no SDL, no libpq/OpenSSL: only ENet, the ticket client and the
    # wire headers (net_protocol*.h). Built with NET=ON whatever DB is.
    add_executable(cataclysm-probe
        ${PROBE_MAIN_CPP}
        ${CMAKE_CURRENT_SOURCE_DIR}/net_ticket_client.cpp)
    target_include_directories(cataclysm-probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_features(cataclysm-probe PRIVATE cxx_std_17)
    target_link_libraries(cataclysm-probe PRIVATE enet)
    if (CMAKE_THREAD_LIBS_INIT)
        target_link_libraries(cataclysm-probe PRIVATE ${CMAKE_THREAD_LIBS_INIT})
    endif ()
    if (WIN32)
        target_link_libraries(cataclysm-probe PRIVATE ws2_32 winmm)
    endif ()

    message(STATUS "Co-op networking: ENABLED — building cataclysm-server and cataclysm-probe")
endif ()

if (MINGW AND NOT RELEASE)
    # Try to Install shared libraries for dev builds
    # Note: It is specific to MSYS2 and uses hardcoded versions so
    # probably it will fail if you run it :)

    # GCC-specific libraries and zlib
    find_library(RuntimeLib_GCC_S_DW2_1  "gcc_s_dw2-1")
    find_library(RuntimeLib_STDC_PP_6    "stdc++-6")
    find_library(RuntimeLib_WINPTHREAD_1 "winpthread-1")
    find_library(RuntimeLib_zlib  "zlib1")

    set(RuntimeLib_GCC_ALL
            ${RuntimeLib_GCC_S_DW2_1}
            ${RuntimeLib_STDC_PP_6}
            ${RuntimeLib_WINPTHREAD_1}
            ${RuntimeLib_zlib})
    if (TILES)
        # SDL2 can have a varius deps. Here you are the MSYS2 ones...
        find_library(RuntimeLib_SDL2  "SDL2")
        find_library(RuntimeLib_SDL2_IMG  "SDL2_image")
        find_library(RuntimeLib_png  "libpng16-16")
        find_library(RuntimeLib_jpeg  "libjpeg-8")
        find_library(RuntimeLib_jbig  "libjbig-0")
        find_library(RuntimeLib_tiff  "libtiff-5")
        find_library(RuntimeLib_webp  "libwebp-5")
        find_library(RuntimeLib_lzma  "liblzma-5")
        find_library(RuntimeLib_bz2  "libbz2-1")
        find_library(RuntimeLib_hb  "libharfbuzz-0")
        find_library(RuntimeLib_SDL2_TTF  "SDL2_ttf")
        find_library(RuntimeLib_ft  "libfreetype-6")
        find_library(RuntimeLib_glib  "libglib-2.0-0")
        set(RuntimeLib_SDL
                ${RuntimeLib_SDL2}
                ${RuntimeLib_SDL2_IMG}
                ${RuntimeLib_png}
                ${RuntimeLib_jpeg}
                ${RuntimeLib_jbig}
                ${RuntimeLib_tiff}
                ${RuntimeLib_webp}
                ${RuntimeLib_lzma}
                ${RuntimeLib_bz2}
                ${RuntimeLib_hb}
                ${RuntimeLib_SDL2_TTF}
                ${RuntimeLib_ft}
                ${RuntimeLib_glib})
        if (SOUND)
            find_library(RuntimeLib_SDL_SND  "SDL2_mixer")
            find_library(RuntimeLib_flac  "libFLAC-8")
            find_library(RuntimeLib_ogg  "libogg-0")
            find_library(RuntimeLib_flu  "libfluidsynth-1")
            find_library(RuntimeLib_port  "libportaudio-2")
            find_library(RuntimeLib_snd  "libsndfile-1")
            find_library(RuntimeLib_vorb  "libvorbis-0")
            find_library(RuntimeLib_vorb_enc  "libvorbisenc-2")
            find_library(RuntimeLib_vorb_f  "libvorbisfile-3")
            find_library(RuntimeLib_mod  "libmodplug-1")
            find_library(RuntimeLib_mpeg  "smpeg2")
            set(RuntimeLib_SDL_SOUND
                    ${RuntimeLib_SDL_SND}
                    ${RuntimeLib_flac}
                    ${RuntimeLib_ogg}
                    ${RuntimeLib_flu}
                    ${RuntimeLib_port}
                    ${RuntimeLib_snd}
                    ${RuntimeLib_vorb}
                    ${RuntimeLib_vorb_enc}
                    ${RuntimeLib_vorb_f}
                    ${RuntimeLib_mod}
                    ${RuntimeLib_mpeg})
        endif ()
    endif ()
    install(FILES ${RuntimeLib_GCC_ALL}
            ${RuntimeLib_LOCALIZE}
            ${RuntimeLib_SDL}
            ${RuntimeLib_SDL_SOUND}
            TYPE BIN)
endif ()
