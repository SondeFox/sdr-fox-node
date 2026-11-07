#!/bin/sh
# SPDX-License-Identifier: MIT OR Apache-2.0
#
# Bring-up checks for a freshly flashed MeshTracker X1, over the USB link:
#   firmware-nrf52/tools/x1_check.sh [seconds]
# 1. the node answers at 192.168.7.1 and reports its LR2021 ROM (must be 1.24)
# 2. a settings save survives a restart
# 3. rtl_tcp at 250 kS/s for N seconds (default 60) with FIFO losses counted
#    before and after
# 4. the 20 kHz step-tuning check around the chip's 928 MHz harmonic
set -eu
HOST=192.168.7.1
SECS=${1:-60}
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)

field() { # json-path from /api/status, e.g. lr2021.losses
    curl -s --max-time 3 "http://$HOST/api/status" |
        python3 -c "import json,sys; d=json.load(sys.stdin); v=d
for k in sys.argv[1].split('.'): v=v[k]
print(v)" "$1"
}

echo "== waiting for $HOST"
i=0
until curl -s --max-time 2 "http://$HOST/api/status" >/dev/null; do
    i=$((i + 1))
    [ $i -gt 30 ] && { echo "no answer from $HOST after 60 s"; exit 1; }
    sleep 2
done
echo "node up: $(field board), firmware $(field version), last reset: $(field reset_reason)"
ROM=$(field lr2021.rom)
OK=$(field frontend_ok)
echo "LR2021 ROM $ROM, front end ok: $OK ($(field frontend_error)), session set-up $(field lr2021.session_ms) ms"
if [ "$ROM" != "1.24" ]; then
    echo "STOP: the raw route 0x0290 is only known on ROM 1.24"
    curl -s "http://$HOST/api/log" | tail -20
    exit 2
fi

echo "== settings survive a restart"
OLD=$(curl -s "http://$HOST/api/config" | python3 -c "import json,sys; print(json.load(sys.stdin)['lr_gain_step'])")
NEW=$([ "$OLD" = 11 ] && echo 12 || echo 11)
curl -s -X POST --data "lr_gain_step=$NEW" "http://$HOST/api/config"; echo
curl -s -X POST "http://$HOST/api/reboot"; echo
sleep 6
i=0
until curl -s --max-time 2 "http://$HOST/api/status" >/dev/null; do
    i=$((i + 1)); [ $i -gt 30 ] && { echo "node did not come back"; exit 1; }; sleep 2
done
GOT=$(curl -s "http://$HOST/api/config" | python3 -c "import json,sys; print(json.load(sys.stdin)['lr_gain_step'])")
echo "gain step saved $NEW, after restart $GOT"
curl -s -X POST --data "lr_gain_step=$OLD" "http://$HOST/api/config" >/dev/null
sleep 2

echo "== rtl_tcp ${SECS} s at 250 kS/s"
L0=$(field lr2021.losses); S0=$(field lr2021.sessions)
python3 "$TOP/tools/rtltcp_probe.py" --host "$HOST" --rate 250000 --freq 906875000 --seconds "$SECS"
L1=$(field lr2021.losses); S1=$(field lr2021.sessions)
echo "FIFO losses during the run: $((L1 - L0)), new sessions: $((S1 - S0)), cpu $(field cpu.total) (reader $(field cpu.reader), convert $(field cpu.convert)), measured rate $(field iq_in_rate)"

echo "== step tuning around 928 MHz"
python3 "$HERE/tone_steps.py" --host "$HOST" --line 928000000
