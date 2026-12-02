# SPDX-License-Identifier: MIT OR Apache-2.0
cmake_minimum_required(VERSION 3.16)

# The portable core (rtl_tcp protocol, edge ring, resynthesizer, AFC, IQ
# conversion) lives outside the firmware so the host tools build the same code.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../foxcore")

# Optional: tracker mode (main/tracker.h), decoding on the node with libsonde,
# SondeFox's decoder core. libsonde is not in this repository and has its own
# licence; point FOXNODE_LIBSONDE_DIR at SondeFox's native/libsonde to build
# with it:
#   cmake -DFOXNODE_LIBSONDE_DIR=/path/to/SondeFox/native/libsonde ...
#   FOXNODE_LIBSONDE_DIR=/path/to/SondeFox/native/libsonde pio run -e meshnology-w16
# Without it the firmware is the plain rtl_tcp source.
if(NOT FOXNODE_LIBSONDE_DIR AND DEFINED ENV{FOXNODE_LIBSONDE_DIR})
    set(FOXNODE_LIBSONDE_DIR "$ENV{FOXNODE_LIBSONDE_DIR}" CACHE PATH "SondeFox native/libsonde (tracker mode)")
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
