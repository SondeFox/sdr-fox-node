# SPDX-License-Identifier: MIT OR Apache-2.0
cmake_minimum_required(VERSION 3.16)

# The portable core (rtl_tcp protocol, edge ring, resynthesizer, AFC, IQ
# conversion) lives outside the firmware so the host tools build the same code.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../foxcore")

# Explicit version: do not depend on `git describe` (fresh clones, tarballs).
set(PROJECT_VER "0.1.0")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sdr-fox-node)
