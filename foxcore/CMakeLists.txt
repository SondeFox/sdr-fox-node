# SPDX-License-Identifier: MIT OR Apache-2.0
# ESP-IDF component wrapper for the portable core. The host build uses
# host/Makefile instead.
idf_component_register(
    SRCS "src/rtltcp.c" "src/synth.c" "src/afc.c" "src/bits.c" "src/iqconv.c"
    INCLUDE_DIRS "include")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
