# Aura for Mac OS 9 (Retro68, PowerPC). Builds Aura.bin (MacBinary, for
# tools/guest-push.sh), Aura.dsk (an HFS disk image) and Aura.APPL.
# AppearanceLib supplies the Appearance Manager (Preferences window).
# Open Transport (net_ot.c) comes from OpenTransportLib and
# OpenTptInternetLib.
# The 'vers' resources of Aura and of the installer come from AU_VERSION in
# src/browser/credits.h, which the About box also reads: "0.3.0" becomes
# 0x00, 0x30 (major, then minor and bug fix as one BCD digit each). A
# minor or bug-fix part above 9 does not fit its digit and is given as 9
# ("0.10.0" is 0x00, 0x99); the version strings, which the Finder shows,
# keep the exact version. The .r files are generated, so a version change
# rebuilds them.
file(STRINGS ${CMAKE_SOURCE_DIR}/src/browser/credits.h aura_version_line REGEX "^#define AU_VERSION ")
string(REGEX REPLACE "^#define AU_VERSION \"([^\"]*)\".*$" "\\1" AURA_VERSION "${aura_version_line}")
if(NOT AURA_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "AU_VERSION \"${AURA_VERSION}\" is not MAJOR.MINOR.FIX")
endif()
set(AURA_VERS_MAJOR ${CMAKE_MATCH_1})
set(aura_vers_minor ${CMAKE_MATCH_2})
set(aura_vers_fix ${CMAKE_MATCH_3})
if(aura_vers_minor GREATER 9)
    set(aura_vers_minor 9)
    set(aura_vers_fix 9)
elseif(aura_vers_fix GREATER 9)
    set(aura_vers_fix 9)
endif()
set(AURA_VERS_MINOR ${aura_vers_minor}${aura_vers_fix})
if(AURA_VERS_MAJOR LESS 10)
    set(AURA_VERS_MAJOR 0${AURA_VERS_MAJOR})
endif()
if(AURA_VERSION MATCHES "^0\\.")
    set(AURA_VERS_STAGE development)
else()
    set(AURA_VERS_STAGE release)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/browser/credits.h)
configure_file(aura_vers.r.in ${CMAKE_CURRENT_BINARY_DIR}/aura_vers.r @ONLY)

include(${CMAKE_SOURCE_DIR}/third_party/faad2.cmake)
include(${CMAKE_SOURCE_DIR}/third_party/h264bsd.cmake)
include(${CMAKE_SOURCE_DIR}/third_party/opus.cmake)

# memcpy and memmove in place of newlib's (fastmem.c). The flags keep the
# compiler from turning its loops back into calls to memcpy.
add_library(aura_fastmem OBJECT fastmem.c)
target_compile_options(aura_fastmem PRIVATE -O2 -fno-builtin -fno-tree-loop-distribute-patterns)

add_application(Milla main.c browserwin.c listwin.c devwin.c sysinfo_mac.c prefswin.c storage.c text.c aboutbox.c contextmenu.c internetconfig.c coro_mac.c platform_mac.c clock_mac.c
                network.c downloads_mac.c net_ot.c entropy.c blocking_mac.c prefs_blocking.c qt_mac.c rec_mac.c updater_mac.c github_mac.c debug_log_mac.c
                rec/rec_player.c rec/media/mp4_demux.c rec/media/webm_demux.c rec/media/stream_buf.c
                rec/media/vid_dec.c rec/media/vid_blit.c rec/media/aud_dec.c rec/media/aud_mac.c
                aura.r aura_icon.r
                ${CMAKE_CURRENT_BINARY_DIR}/aura_vers.r
                CREATOR AURA)
target_sources(Milla PRIVATE $<TARGET_OBJECTS:aura_fastmem>)
target_include_directories(Milla PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/rec)
target_compile_options(Milla PRIVATE -O2)
# The shell's blocks live as long as the application (src/core/core.h, "Zones").
target_compile_definitions(Milla PRIVATE AU_HEAP_ZONE=1 RECORDILLA_MACOS9=1)
target_link_libraries(Milla aura_engine rec_faad2 rec_h264bsd rec_opus AppearanceLib OpenTransportLib OpenTptInternetLib ThreadsLib m)
add_subdirectory(nettest)
add_subdirectory(jstest)
add_subdirectory(sea)
