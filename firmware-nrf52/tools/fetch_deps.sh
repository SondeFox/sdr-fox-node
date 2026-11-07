#!/bin/sh
# SPDX-License-Identifier: MIT OR Apache-2.0
#
# Fetch the third-party sources the X1 firmware builds against, at pinned
# commits, into firmware-nrf52/deps/. Nothing from them is vendored here.
#   TinyUSB (MIT)       USB device stack: CDC-NCM network device + CDC-ACM console
#   lwIP (BSD-3)        TCP/IP, NO_SYS, plus its mDNS responder
#   nrfx (BSD-3)        nRF52840 MDK (registers, startup, linker include) and HAL headers
#   CMSIS_5 (Apache-2.0) Cortex-M core headers only (sparse checkout of CMSIS/Core/Include)
set -eu
cd "$(dirname "$0")/.."
mkdir -p deps

fetch() { # name url commit
    if [ -d "deps/$1/.git" ] && [ "$(git -C "deps/$1" rev-parse HEAD)" = "$3" ]; then
        echo "deps/$1 at $3"
        return
    fi
    rm -rf "deps/$1"
    mkdir -p "deps/$1"
    git -C "deps/$1" init -q
    git -C "deps/$1" remote add origin "$2"
    git -C "deps/$1" fetch -q --depth 1 origin "$3"
    git -C "deps/$1" checkout -q FETCH_HEAD
    echo "deps/$1 at $3"
}

# TinyUSB master 2026-11-06: NCM driver with the NTB-divisor and bounds fixes
# and the NTB_INPUT_SIZE capability the macOS/iOS 26 hosts need.
fetch tinyusb https://github.com/hathach/tinyusb.git 8692556e335a0bf3b0a054a959efd2a3ee677cb6
# lwIP STABLE-2_2_1_RELEASE
fetch lwip https://github.com/lwip-tcpip/lwip.git 77dcd25a72509eb83f72b033d219b1d40cd8eb95
# nrfx 3.14, the revision TinyUSB's tools/get_deps.py pins for the nrf family
fetch nrfx https://github.com/NordicSemiconductor/nrfx.git 11f57e578c7feea13f21c79ea0efab2630ac68c7

# CMSIS_5 at TinyUSB's nrf pin; only the core headers (the full tree is large).
CMSIS_COMMIT=2b7495b8535bdcb306dac29b9ded4cfb679d7e5c
if [ -d deps/cmsis/.git ] && [ "$(git -C deps/cmsis rev-parse HEAD)" = "$CMSIS_COMMIT" ]; then
    echo "deps/cmsis at $CMSIS_COMMIT"
else
    rm -rf deps/cmsis
    mkdir -p deps/cmsis
    git -C deps/cmsis init -q
    git -C deps/cmsis remote add origin https://github.com/ARM-software/CMSIS_5.git
    git -C deps/cmsis sparse-checkout set CMSIS/Core/Include
    git -C deps/cmsis fetch -q --depth 1 --filter=blob:none origin "$CMSIS_COMMIT"
    git -C deps/cmsis checkout -q FETCH_HEAD
    echo "deps/cmsis at $CMSIS_COMMIT (CMSIS/Core/Include)"
fi
