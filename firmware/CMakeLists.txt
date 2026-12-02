# SPDX-License-Identifier: MIT OR Apache-2.0
cmake_minimum_required(VERSION 3.16)

# The portable core (rtl_tcp protocol, edge ring, resynthesizer, AFC, IQ
# conversion) lives outside the firmware so the host tools build the same code.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../foxcore")

# Optional: tracker mode (main/tracker.h), decoding on the node with libsonde,
# SondeFox's decoder core. libsonde is not in this repository and has its own
# licence. It is found, in this order:
#   1. -DFOXNODE_LIBSONDE_DIR=/path/to/SondeFox/native/libsonde
#   2. the environment variable of the same name (PlatformIO builds)
#   3. a SondeFox checkout beside this repository (../SondeFox)
# Without one the firmware is the plain rtl_tcp source. To leave the decoder
# out although a checkout is there: -DFOXNODE_LIBSONDE_DIR= (empty).
# Only the -D form is remembered in the build directory; 2 and 3 are looked
# up at every configure (plain variables, not cache entries), so a build
# directory does not keep a decoder its environment no longer names.
if(NOT DEFINED FOXNODE_LIBSONDE_DIR)
    get_filename_component(foxnode_sibling_libsonde
                           "${CMAKE_CURRENT_LIST_DIR}/../../SondeFox/native/libsonde" ABSOLUTE)
    if(DEFINED ENV{FOXNODE_LIBSONDE_DIR})
        set(FOXNODE_LIBSONDE_DIR "$ENV{FOXNODE_LIBSONDE_DIR}")
    elseif(EXISTS "${foxnode_sibling_libsonde}/include/sonde.h")
        set(FOXNODE_LIBSONDE_DIR "${foxnode_sibling_libsonde}")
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

# Explicit version: do not depend on `git describe` (fresh clones, tarballs).
set(PROJECT_VER "0.1.0")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sdr-fox-node)

# Bring-up aid: -DFOXNODE_STAGE_PROFILE=1 adds libsonde's per-stage cycle
# counters to GET /api/tracker ("stage_cycles").
if(FOXNODE_LIBSONDE_DIR AND FOXNODE_STAGE_PROFILE)
    idf_build_set_property(COMPILE_DEFINITIONS "SONDE_STAGE_PROFILE=1" APPEND)
endif()
