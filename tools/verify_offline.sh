#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
#
# Offline validation of the SX127x resynthesis path against real recordings,
# decoded by an independent decoder (libsonde's `sonde_replay`).
#
#   tools/verify_offline.sh /path/to/libsonde
#
# Needs: a checkout of https://github.com/SondeFox/libsonde, built
# (cmake -S . -B build && cmake --build build: build/cli/sonde_replay), with
# its testdata/; python3 + numpy. A SondeFox checkout with a built
# build/native/cli/sonde_replay works as well. Nothing here is copied into
# this repository; the recordings and decoder stay where they are.
set -euo pipefail

SF=${1:?usage: $0 /path/to/libsonde}
HERE=$(cd "$(dirname "$0")/.." && pwd)
if [ -f "$SF/include/sonde.h" ]; then
    REPLAY="$SF/build/cli/sonde_replay"
    TD="$SF/testdata"
else
    REPLAY="$SF/build/native/cli/sonde_replay"
    TD="$SF/native/libsonde/testdata"
fi
[ -x "$REPLAY" ] || { echo "missing $REPLAY (build the checkout first)"; exit 1; }
make -s -C "$HERE/host" all >/dev/null
SIM="$HERE/host/build/foxsim"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

python3 -I - "$TD" "$TMP" <<'EOF'
import numpy as np, sys
td, out = sys.argv[1], sys.argv[2]
(np.fromfile(td + "/rs41_real_fm96k_i16.bin", dtype="<i2").astype(np.float32) / 1e4).tofile(out + "/rs41.f32")
EOF

count() { "$REPLAY" "$@" 2>&1 | grep -c '\[telemetry\]' || true; }
rs41() { "$SIM" render --in "$TMP/rs41.f32" --fmt fm-f32 --in-rate 96000 --out "$TMP/r.cf32" "$@" 2>/dev/null
         count --input "$TMP/r.cf32" --sample-rate 250000 --center 403500000; }
dfm()  { "$SIM" render --in "$TD/dfm_real_iq250k_i16.bin" --fmt cs16 --in-rate 250000 --tune 1190 --out "$TMP/d.cf32" "$@" 2>/dev/null
         count --input "$TMP/d.cf32" --sample-rate 250000 --center 405801190 --bandwidth 12000; }

fail=0
check() { # name got want
    if [ "$2" -ge "$3" ]; then echo "  ok   $1: $2 (want >= $3)"; else echo "  FAIL $1: $2 (want >= $3)"; fail=1; fi
}

echo "RS41 (real capture, 2 frames) through emulated SX127x + resynthesis:"
for bw in 6250 12500 20800; do check "rxbw $bw" "$(rs41 --rxbw $bw)" 2; done
check "rxbw 12500, LO error +2 kHz, AFC" "$(rs41 --rxbw 12500 --lo-error 2000 --afc)" 2
echo "DFM (real IQ, 9 records):"
for bw in 5200 7800 12500; do check "rxbw $bw" "$(dfm --rxbw $bw)" 9; done
for e in 3000 -3000 6000; do check "rxbw 12500, LO error $e Hz, AFC" "$(dfm --rxbw 12500 --lo-error $e --afc)" 9; done
echo "  info rxbw 12500, LO error 3000 Hz, AFC off: $(dfm --rxbw 12500 --lo-error 3000)/9 (shows why AFC is on by default)"
exit $fail
