#!/bin/sh
# SPDX-License-Identifier: MIT OR Apache-2.0
#
# Build one ESP32 environment and write firmware/dist/sdr-fox-node-<env>-merged.bin,
# a single image to flash at 0x0.
#
#   tools/make_dist.sh <env>            # lilygo-t3 | tbeam | heltec-v2 | meshnology-w12 | meshnology-w16
#   tools/make_dist.sh --no-build <env> # merge an existing firmware/.pio/build/<env>
#
# Needs PlatformIO (pio) for the build and esptool (pip install esptool) for the
# merge. Offsets: bootloader 0x1000 on the ESP32, 0x0 on the ESP32-S3; partition
# table 0x8000; app 0x10000.
set -eu

build=1
if [ "${1:-}" = "--no-build" ]; then
    build=0
    shift
fi
env=${1:?usage: tools/make_dist.sh [--no-build] <env>}

case "$env" in
lilygo-t3 | tbeam | heltec-v2) chip=esp32 boot=0x1000 freq=40m size=4MB ;;
meshnology-w12 | meshnology-w16) chip=esp32s3 boot=0x0 freq=80m size=16MB ;;
*)
    echo "unknown env: $env" >&2
    exit 2
    ;;
esac

top=$(cd "$(dirname "$0")/.." && pwd)
fw="$top/firmware"
b="$fw/.pio/build/$env"

if [ "$build" = 1 ]; then
    (cd "$fw" && pio run -e "$env")
fi

# PlatformIO writes the .bin files; fall back to converting the ELFs (again
# whenever an ELF is newer than the .bin a previous run converted).
if [ ! -f "$b/bootloader.bin" ] && { [ ! -f "$b/bootloader/bootloader.bin" ] ||
    [ "$b/bootloader/bootloader.elf" -nt "$b/bootloader/bootloader.bin" ]; }; then
    esptool --chip "$chip" elf2image --flash-mode dio --flash-freq "$freq" --flash-size "$size" \
        -o "$b/bootloader/bootloader.bin" "$b/bootloader/bootloader.elf"
fi
if [ ! -f "$b/firmware.bin" ] && { [ ! -f "$b/sdr-fox-node.bin" ] ||
    [ "$b/sdr-fox-node.elf" -nt "$b/sdr-fox-node.bin" ]; }; then
    esptool --chip "$chip" elf2image --flash-mode dio --flash-freq "$freq" --flash-size "$size" \
        --elf-sha256-offset 0xb0 -o "$b/sdr-fox-node.bin" "$b/sdr-fox-node.elf"
fi
bl=$b/bootloader.bin
[ -f "$bl" ] || bl=$b/bootloader/bootloader.bin
pt=$b/partitions.bin
[ -f "$pt" ] || pt=$b/partition_table/partition-table.bin
app=$b/firmware.bin
[ -f "$app" ] || app=$b/sdr-fox-node.bin

mkdir -p "$fw/dist"
out="$fw/dist/sdr-fox-node-$env-merged.bin"
esptool --chip "$chip" merge-bin -o "$out" --flash-mode dio --flash-freq "$freq" --flash-size "$size" \
    "$boot" "$bl" 0x8000 "$pt" 0x10000 "$app"
echo "wrote $out"
