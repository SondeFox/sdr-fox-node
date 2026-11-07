/* SPDX-License-Identifier: MIT OR Apache-2.0
 *
 * Seeed SenseCAP MeshTracker X1 (nRF52840), application under the Adafruit
 * nRF52 bootloader with the S140 7.3.0 SoftDevice present but never enabled.
 *
 * Flash:  0x00000 MBR, 0x01000 S140 7.3.0, 0x27000 application (this),
 *         0xEC000 one settings page (store.c), 0xF4000 bootloader,
 *         0xFE000 MBR parameters, 0xFF000 bootloader settings.
 *         Meshtastic links the X1 at the same 0x27000.
 * RAM:    the SoftDevice is never enabled, so all 256 KB are ours. It is split
 *         by AHB slave so that the SPIM3 transmit buffers sit alone in RAM7
 *         (nRF52840 anomaly 198: SPIM3 TX data can be corrupted when the CPU
 *         or another EasyDMA master uses the same RAM block during a
 *         transfer).
 *           RAM_LO  0x20000000-0x2000DFFF  RAM0-RAM6: large DMA/sample buffers
 *           RAM_SPI 0x2000E000-0x2000FFFF  RAM7: SPIM3 TXD only
 *           RAM     0x20010000-0x2003FFFF  RAM8: .data, .bss, heap, stack
 */
SEARCH_DIR(.)

MEMORY
{
  FLASH (rx)    : ORIGIN = 0x27000, LENGTH = 0xEC000 - 0x27000
  RAM_LO (rwx)  : ORIGIN = 0x20000000, LENGTH = 0xE000
  RAM_SPI (rwx) : ORIGIN = 0x2000E000, LENGTH = 0x2000
  RAM (rwx)     : ORIGIN = 0x20010000, LENGTH = 0x30000
}

SECTIONS
{
  .ram_lo (NOLOAD) :
  {
    . = ALIGN(4);
    *(.ram_lo .ram_lo.*)
    . = ALIGN(4);
  } > RAM_LO

  .spim3_tx (NOLOAD) :
  {
    . = ALIGN(4);
    *(.spim3_tx .spim3_tx.*)
    . = ALIGN(4);
  } > RAM_SPI

  /* Back to main RAM: nrf_common.ld places .sbss, .tbss and .heap at the
     current location ("."), which the two sections above moved. */
  . = ADDR(.bss) + SIZEOF(.bss);
} INSERT AFTER .bss;

INCLUDE "nrf_common.ld"
