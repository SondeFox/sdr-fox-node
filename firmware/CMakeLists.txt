# SPDX-License-Identifier: MIT OR Apache-2.0
cmake_minimum_required(VERSION 3.16)

# The portable core (rtl_tcp protocol, edge ring, resynthesizer, AFC, IQ
# conversion) lives outside the firmware so the host tools build the same code.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../foxcore")

# Optional: tracker mode (main/tracker.h), decoding on the node with libsonde,
# SondeFox's decoder core. libsonde is not in this repository and has its own
# licence. It is found, in this order:
#   1. -DFOXNODE_LIBSONDE_DIR=/path/to/libsonde
#   2. the environment variable of the same name (PlatformIO builds)
#   3. a libsonde checkout beside this repository (../libsonde)
#   4. a SondeFox checkout beside this repository (../SondeFox/native/libsonde)
# Without one the firmware is the plain rtl_tcp source. To leave the decoder
# out although a checkout is there: -DFOXNODE_LIBSONDE_DIR= (empty).
# Only the -D form is remembered in the build directory; 2 and 3 are looked
# up at every configure (plain variables, not cache entries), so a build
# directory does not keep a decoder its environment no longer names.
if(NOT DEFINED FOXNODE_LIBSONDE_DIR)
    if(DEFINED ENV{FOXNODE_LIBSONDE_DIR})
        set(FOXNODE_LIBSONDE_DIR "$ENV{FOXNODE_LIBSONDE_DIR}")
    else()
        foreach(foxnode_beside "libsonde" "SondeFox/native/libsonde")
            get_filename_component(foxnode_sibling_libsonde
                                   "${CMAKE_CURRENT_LIST_DIR}/../../${foxnode_beside}" ABSOLUTE)
            if(EXISTS "${foxnode_sibling_libsonde}/include/sonde.h")
                set(FOXNODE_LIBSONDE_DIR "${foxnode_sibling_libsonde}")
                break()
            endif()
        endforeach()
    endif()
endif()
if(FOXNODE_LIBSONDE_DIR)
    message(STATUS "Tracker mode: libsonde at ${FOXNODE_LIBSONDE_DIR}")
else()
    message(STATUS "Tracker mode: off (no libsonde)")
endif()
if(FOXNODE_LIBSONDE_DIR)
    if(NOT EXISTS "${FOXNODE_LIBSONDE_DIR}/include/sonde.h")
        message(FATAL_ERROR "FOXNODE_LIBSONDE_DIR=${FOXNODE_LIBSONDE_DIR} has no include/sonde.h")
    endif()
    list(APPEND EXTRA_COMPONENT_DIRS "${FOXNODE_LIBSONDE_DIR}")
endif()

# Optional, with tracker mode: SondeHub upload (main/sondehub.h) and the GPS
# (main/gnss.h), through SondeFox's app library libsonde_app, which holds its
# uploader and its NMEA parser. It is not in this repository either: it is
# looked for beside libsonde, under that name (a checkout of its own next to
# a libsonde checkout, or native/libsonde_app in a SondeFox checkout). Without
# it both are stubs.
#   -DFOXNODE_SONDEHUB_NAME=...       the software_name sent to SondeHub.
#                                     Without one the firmware does not upload.
#   -DFOXNODE_SONDEHUB_VERSION=X.Y.Z  the software_version, for a source tree
#                                     with no git. Otherwise it is found at
#                                     every build (tools/sondehub_version.py):
#                                     the tag of a tree that is exactly a
#                                     release tag (vX.Y.Z) with clean libsonde
#                                     and libsonde_app checkouts; any other
#                                     build has none and
#                                     does not upload either.
#   -DFOXNODE_SONDEHUB_TYPES=RS41,DFM the sonde types it may upload (default:
#                                     all that SondeFox's uploader sends)
#   -DFOXNODE_SONDEHUB_MOCK=host:port a build that uploads to a stand-in
#                                     server over plain HTTP, never SondeHub
set(FOXNODE_LIBSONDE_APP_DIR "")
if(FOXNODE_LIBSONDE_DIR)
    get_filename_component(foxnode_app "${FOXNODE_LIBSONDE_DIR}/../libsonde_app" ABSOLUTE)
    if(EXISTS "${foxnode_app}/include/sonde_app/sondehub_queue.h")
        set(FOXNODE_LIBSONDE_APP_DIR "${foxnode_app}")
        list(APPEND EXTRA_COMPONENT_DIRS "${foxnode_app}")
    endif()
endif()
if(FOXNODE_LIBSONDE_APP_DIR)
    if(FOXNODE_SONDEHUB_MOCK)
        message(STATUS "SondeHub upload: STAND-IN SERVER ${FOXNODE_SONDEHUB_MOCK} (test build, never SondeHub)")
    else()
        message(STATUS "SondeHub upload: libsonde_app at ${FOXNODE_LIBSONDE_APP_DIR}")
        if(NOT FOXNODE_SONDEHUB_NAME)
            message(STATUS "SondeHub upload: this build will NOT upload: no -DFOXNODE_SONDEHUB_NAME (docs/SONDEHUB.md)")
        endif()
    endif()
else()
    message(STATUS "SondeHub upload: off (no libsonde_app)")
endif()

# Explicit version: do not depend on `git describe` (fresh clones, tarballs).
set(PROJECT_VER "0.1.0")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sdr-fox-node)

# Bring-up aid: -DFOXNODE_STAGE_PROFILE=1 adds libsonde's per-stage cycle
# counters to GET /api/tracker ("stage_cycles").
if(FOXNODE_LIBSONDE_DIR AND FOXNODE_STAGE_PROFILE)
    idf_build_set_property(COMPILE_DEFINITIONS "SONDE_STAGE_PROFILE=1" APPEND)
endif()
