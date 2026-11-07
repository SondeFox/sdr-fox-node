#!/bin/sh
# SPDX-License-Identifier: MIT OR Apache-2.0
#
# Flash the X1 over USB serial DFU (Adafruit nRF52 bootloader):
#   tools/flash.sh build/sdr-fox-node-x1.zip [/dev/cu.usbmodemXXXX]
# A running node (or Meshtastic) is touched at 1200 baud first; the
# bootloader then comes up as a serial port that may have a different name,
# which adafruit-nrfutil's own --touch does not follow.
set -eu
ZIP=$1
PORT=${2:-$(ls /dev/cu.usbmodem* 2>/dev/null | head -1)}
NRFUTIL=${NRFUTIL:-"python3 $HOME/.platformio/packages/tool-adafruit-nrfutil/adafruit-nrfutil.py"}
[ -n "$PORT" ] || { echo "no /dev/cu.usbmodem* port: is the X1 plugged in?"; exit 1; }
echo "touching $PORT at 1200 baud"
python3 -c "import serial,sys; s=serial.Serial(sys.argv[1], 1200); s.dtr=False; s.close()" "$PORT" || true
# Wait for the port to go away and a bootloader port to appear.
i=0
while [ $i -lt 40 ]; do
    sleep 0.25
    i=$((i + 1))
    NEW=$(ls /dev/cu.usbmodem* 2>/dev/null | head -1 || true)
    [ -n "$NEW" ] && [ $i -ge 8 ] && break
done
[ -n "${NEW:-}" ] || { echo "no bootloader port appeared"; exit 1; }
echo "bootloader on $NEW"
$NRFUTIL --verbose dfu serial --package "$ZIP" -p "$NEW" -b 115200 --singlebank
