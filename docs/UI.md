# On-device UI (button + OLED)

Design specification for the status and settings UI on boards with a button and a 128x64 OLED (first: Meshnology W12). It was written before the code (three competing designs, judged against hardware research) and the code follows it; where they differ, the code and tests win and this file is updated. Licence: MIT OR Apache-2.0.

### 0. Decisions at a glance

- **Gestures.** One button (BOOT, GPIO0).
  - *Tap*: released before 500 ms.
  - *Hold*: released between 800 ms and 3999 ms. It fires on release, and row 1 first shows what letting go will do.
  - A release at 500-799 ms does nothing and says `hold until bar fills`.
  - A release at 4-10 s cancels.
  - A release at 10-20 s opens **Recovery**.
  - A press longer than 20 s counts as stuck and is ignored.
  - There is no double click.
- **Carousel.** A tap moves HOME → WI-FI → JOIN QR → USB → RADIO → NODE → TRACKER → HOME.
  - JOIN QR is hidden while the AP is down.
  - USB is hidden without USB OTG.
  - TRACKER is hidden unless the node decodes by itself (§6.8). It is last, so the tap counts to the other pages never change.
- **Hold actions.**
  - A hold on HOME turns the screen off, so HOME absorbs pocket holds.
  - A hold on TRACKER does the same: the page only shows, it has no menu.
  - A hold on any other page opens that page's menu.
- **The default is safe.** A hold that follows no tap on the current screen never removes a link, restarts, changes a credential, or changes the USB mode or the front end.
  - Confirm screens open on *Cancel*.
  - Edit screens open on the current value.
  - Restart prompts open on *Later*.
- **Live vs restart.**
  - Applied live: Wi-Fi AP on/off, channel, password and screen timeout. The AP is reconfigured as stop → set_config → start.
  - Applied at the next restart: USB port mode and front end.
- **One link rule.** It is enforced in one function used by both the web and the device: a network link must exist now *and* after the next boot.
  - At boot, the AP is forced on for that boot whenever USB will not be a network device.
- **New password.** 12 characters from `abcdefghjkmnpqrstuvwxyz23456789` (31 symbols, about 59 bits), drawn with `esp_random()` while the AP radio is on.
  - Large text shows it in groups of 4 with narrow visual gaps that are not characters.
  - The QR payload is 41 bytes and encodes as version 3 at 2x.
- **Display.**
  - An own SSD1315 driver over `i2c_master` at 400 kHz, run by a UI task on core 0 at priority 2.
  - Dirty pages only.
  - Orientation A1/C8, contrast 0x7F, screen off after 60 s by default.
- **Fonts.** misc-fixed 5x7 on a 6x8 grid (21 x 8 text cells), and misc-fixed 9x15 for one large line. Both are public domain.
- **Test hooks.**
  - `GET /api/screen` (PBM/raw/txt).
  - `GET /api/ui` (JSON).
  - `POST /api/ui/press`: injects presses through the real debouncer, or posts classified events.

### 1. Hardware, tasks and real-time rules (W12)

| Item | Fact | Rule |
|---|---|---|
| Panel | SSD1315, 128x64, I2C 0x3C, or 0x3D if SA0 is high. SDA GPIO17, SCL GPIO18. Bicolour: physical rows 0-15 yellow, 16-63 blue. 400 kHz is the controller's maximum. | `I2C_NUM_0`, 400 kHz, created from the UI task on core 0, so the I2C ISR lands on core 0. Every transfer times out after 50 ms. Never use -1. |
| Panel power | VEXT_EN = GPIO45, active LOW, through a P-FET into a TLV75733 LDO (start-up about 550 µs). GPIO45 is a strapping pin with a weak pull-down, so the rail is already on from reset. | Set the level to 0 *before* making the pin an output (no high glitch), only after boot (in the UI task), then wait 50 ms before the first I2C write. The only time it goes HIGH is the last-resort power cycle (§2.6). |
| Panel control lines | The OLED is a module on J6. GPIO21 = OLED CS, GPIO47 = OLED RST, GPIO6 = D/C (SA0), plus GPIO5 and GPIO15. | **Never touch** GPIO21, GPIO47, GPIO6, GPIO5 or GPIO15 on the W12. There is no reset pulse: the full init table is sent instead. |
| Button | GPIO0, 10k external pull-up (R13), no debounce capacitor. It is the boot strap. | Input, internal pull-up on, pull-down off, no interrupt. Never an output, never `gpio_hold_en`. Polled every 10 ms. Read only after boot. Holding it at reset enters ROM download mode, so no on-screen text ever says to hold it at power-up. |
| Battery | GPIO1 = ADC1_CH0 through 390k/100k (x4.9). GPIO2 HIGH enables the divider (about 8.6 µA). | §3. |
| UI task | — | `xTaskCreatePinnedToCore(ui_task, "ui", 6144, NULL, 2, &h, 0)`. Priority 2 is below rtl_tcp (7/6), httpd/TinyUSB (5) and lwIP/Wi-Fi, and equal to `lr2021_stats`. 10 ms loop with `vTaskDelayUntil`. Every time comes from `esp_timer_get_time()/1000`. |
| Core 1 | Engine plus the LR2021 SPI reader (GPTimer ISR every 600 µs; a 1 ms stall loses FIFO data). | The UI never calls a front end. It reads `engine_get_status()`, `fe_lr2021_stats()`, `rtltcp_server_stats()`, `net_usb_get_status()`, `net_ap_up()`, `net_ssid()` and `net_station_count()` every 500 ms, and for the TRACKER page `tracker_status()`, `sondehub_status()`, `gnss_status()` and `net_clock_source()`. Each is a short copy. |
| Flash writes | Every NVS commit stalls core 1 for the length of the write. | The UI writes NVS **only** when the user commits a change, and only if the value differs. It never stores pages, counters or timers. `esp_wifi_set_storage(WIFI_STORAGE_RAM)` stops Wi-Fi's own NVS writes. One FIFO loss per commit during streaming is accepted and counted. |
| Classic boards | LilyGO T3 v1.6, T-Beam and Heltec V2 have no USB OTG. | The T-Beam and T3 builds run the UI (OLED on I2C 21/22; T-Beam: middle button IO38, battery through the PMU; T3: BOOT, battery GPIO35 x2). The USB page is skipped, as on any board without USB OTG. Heltec V2 builds with `BOARD_HAS_OLED 0` and `BOARD_HAS_BUTTON 0`: `ui_start()` returns `ESP_ERR_NOT_SUPPORTED`, and the UI endpoints return 404 `{"ok":false,"note":"no display"}`. See §12.3. |

### 2. Display driver (`firmware/main/oled.c`, own driver, not esp_lcd)

The driver is about 150 lines over `esp_driver_i2c`. It does not use esp_lcd, for these reasons:

- esp_lcd's SSD1306 init relies on reset defaults, but the panel may not have been reset: VEXT stays up across `esp_restart`, a Meshtastic image may have run before, and nothing drives RES#.
- esp_lcd has no contrast call.
- It sleeps 100 ms on every on/off.
- It waits forever by default.

#### 2.1 Bring-up

All of this runs in the UI task.

1. VEXT:
   - `gpio_set_level(45, 0)`
   - `gpio_config` with output mode, no pulls
   - `vTaskDelay(50 ms)`
2. Create the bus with `i2c_new_master_bus` and these settings:
   - `i2c_port = I2C_NUM_0`, `sda_io_num = 17`, `scl_io_num = 18`
   - `clk_source = I2C_CLK_SRC_DEFAULT`, `glitch_ignore_cnt = 7`
   - `intr_priority = 1`, `trans_queue_depth = 0` (synchronous; async mode busy-waits in the ISR)
   - `flags.enable_internal_pullup = 1`, as a fallback only
3. `i2c_master_probe(bus, 0x3C, 50)`, then 0x3D. If neither answers, the UI runs **headless** (§2.6).
4. `i2c_master_bus_add_device` with 7-bit addressing, the found address, `scl_speed_hz = 400000`.
5. Send the init table as **one** write with control byte 0x00:

   `00 AE D5 80 A8 3F D3 00 40 8D 14 20 00 A1 C8 DA 12 81 7F D9 F1 DB 20 2E A4 A6`

   | Bytes | Meaning |
   |---|---|
   | AE | Display off |
   | D5 80 | Clock |
   | A8 3F | Multiplex 64 |
   | D3 00 | Display offset 0 |
   | 40 | Start line 0 |
   | 8D 14 | Charge pump 7.5 V |
   | 20 00 | Horizontal addressing |
   | A1 C8 | Segment remap and COM scan reversed: upright, yellow band on top |
   | DA 12 | COM pins |
   | 81 7F | Contrast |
   | D9 F1 | Pre-charge |
   | DB 20 | VCOMH |
   | 2E | Stop scroll |
   | A4 | Display follows RAM |
   | A6 | Normal (not inverted) |

   Never send ADh (IREF) or another charge-pump value.
6. Clear GDDRAM in two writes: `00 21 00 7F 22 00 07`, then `i2c_master_multi_buffer_transmit({0x40}, {zero[1024]})`.
7. `00 AF`. Pixels appear about 100 ms later; do not block for it.

**Orientation.** `board.h` `OLED_FLIP` (default 0) replaces `A1 C8` with `A0 C0`. The hardware check in §15.8 confirms the yellow band is at logical rows 0-15. A0/A1 only affects data written afterwards, so a flip change redraws the whole frame.

#### 2.2 Frame flush

- The renderer produces the canonical frame `ui_fb_t` (§5.8). The driver builds the panel frame from it by applying the pixel shift (§5.9).
- The driver keeps a `shadow[1024]` of what the panel holds.
- For each page p (0-7) whose 128 bytes differ from the shadow:
  1. Window: `00 21 00 7F 22 p p`
  2. Data: `i2c_master_multi_buffer_transmit({0x40}, {frame + 128p, 128})`
  3. Copy the page into the shadow.

  That is about 2.9 ms per page.
- With 6 or more dirty pages, send one full-frame window (`22 00 07`) and 1024 bytes instead (about 25 ms).
- On a transfer error, mark every page dirty.
- Keep the frame and shadow in static internal RAM.

#### 2.3 Power and contrast

| Operation | Bytes |
|---|---|
| `oled_power(false)` | `00 AE 8D 10` |
| `oled_power(true)` | `00 8D 14 AF` |
| `oled_contrast(c)` | `00 81 c` |

- GDDRAM survives power-off, so waking needs no re-init. Sleep draws ≤ 10 µA per rail. VEXT stays on.
- Contrast levels: normal `0x7F`, dimmed `0x08`. These are the only two values.

#### 2.4 API (`oled.h`)

```c
esp_err_t oled_init(void);                    // §2.1; ESP_ERR_NOT_FOUND = no panel
esp_err_t oled_flush(const uint8_t frame[1024]); // §2.2, dirty pages only
esp_err_t oled_power(bool on);
esp_err_t oled_contrast(uint8_t c);
void oled_invalidate(void);                   // mark all pages dirty
uint8_t oled_addr(void);                      // 0 = absent
uint32_t oled_errors(void);                   // transfer errors since boot
```

#### 2.5 Throughput budget

- Status pages re-render every 50 ms, but values change at 2 Hz, so typically 1-3 dirty pages go out at 2 Hz (under 1% bus time).
- During a hold only row 1 (page 1) changes, at up to 20 Hz.
- A pixel-shift step sends one full frame per minute.

#### 2.6 Errors and headless mode

- Three consecutive transfer errors mark the panel *lost*. The UI keeps running headless: the state machine, the button, `/api/screen` and `/api/ui` all keep working.
- Every 30 s the driver retries:
  1. `i2c_master_bus_reset`.
  2. A probe and the full init at 400 kHz.
  3. If that fails, the same at 100 kHz: remove the device and add it again with `scl_speed_hz = 100000`.
- After 3 failed retries, power-cycle VEXT, at most once every 10 minutes:
  1. Delete the bus.
  2. Set SDA and SCL as inputs with pulls disabled, so the module is not back-powered.
  3. GPIO45 HIGH for 200 ms.
  4. GPIO45 LOW, then wait 50 ms.
  5. Bring-up from step 2 of §2.1.
- A panel never found at boot is retried the same way (every 30 s, no power cycle).

### 3. Battery (`firmware/main/battery.c`)

- **Init** (in the UI task):
  1. GPIO2 output HIGH, left HIGH while running.
  2. `adc_oneshot_new_unit(ADC_UNIT_1)`.
  3. `adc_oneshot_config_channel(ADC_CHANNEL_0, {.atten = ADC_ATTEN_DB_2_5, .bitwidth = ADC_BITWIDTH_DEFAULT})`.
  4. `adc_cali_create_scheme_curve_fitting({ADC_UNIT_1, ADC_CHANNEL_0, ADC_ATTEN_DB_2_5, ADC_BITWIDTH_DEFAULT})`.
  5. If calibration returns `ESP_ERR_NOT_SUPPORTED`, use `mv = raw * 1100 / 4095` and set `battery_calibrated() = false`.
  6. First read 50 ms after enabling.
- **Reading** (every 10 s):
  1. Average 32 calibrated readings.
  2. `mv_bat = mv_pin * BAT_MULT_X1000 / 1000` (4900 on the W12).
  3. Smooth with an EMA: `v = v + 0.25 * (new - v)`. The first reading seeds it.
- **Percent.** `ui_batt_pct(mv)` is portable and lives in `ui_view.c`. It interpolates linearly over this open-circuit table:

  | mV | 4190 | 4050 | 3990 | 3890 | 3800 | 3720 | 3630 | 3530 | 3420 | 3300 | 3100 |
  |---|---|---|---|---|---|---|---|---|---|---|---|
  | % | 100 | 90 | 80 | 70 | 60 | 50 | 40 | 30 | 20 | 10 | 0 |

  - Above 4200 mV is shown as `chg` (charging or external power).
  - Below 2600 mV means no battery, shown as `--`.
  - "Low" means 15% or less. A cell on charge is never shown as low.
- **Charging.** `battery_charging()` is the charger's own state where the board has one that reports it (the T-Beam's PMU), sampled with the voltage every 10 s; it shows as `chg` at any voltage, because a cell on charge reads high (4.10 V at about 80%). Boards with only a divider return false and keep the 4200 mV rule.
- **T-Beam** (`BOARD_HAS_PMU`): no ESP32 ADC. `battery_read()` takes the AXP2101/AXP192 battery-voltage ADC, false when the PMU reports no cell; no smoothing (the PMU averages). `battery_calibrated()` is true. Measured on a v1.2 with an 18650: 4.10 V `chg` on USB; on unplugging, the next sample read 4.00 V, 81%, with no reset; on replugging, `chg` again within 2 s. The AXP2101's own fuel gauge (0xA4) read 12% at the same time, so it is not used.
- **RNG.** ADC reads make `esp_random()` less random. `battery.c` owns a mutex, `battery_adc_lock()`/`battery_adc_unlock()`, which is a no-op without a battery. It wraps each 32-sample burst and every web-side password generation (§13.1). The UI's own candidate is generated inside the UI task, so it never overlaps a burst.
- **API** (`battery.h`):
  - `esp_err_t battery_init(void);`
  - `bool battery_read(int *mv)`: false means no reading.
  - `bool battery_calibrated(void);`
  - `bool battery_charging(void);`
  - `void battery_adc_lock(void);` / `void battery_adc_unlock(void);`

### 4. Button and gestures (`firmware/main/ui_button.[ch]`, portable, rewritten)

The existing `ui_button.[ch]` (the cfg struct and the HOLD_LONG/HOLD_VLONG events) is replaced by the API below. The file names stay the same.

#### 4.1 Constants (`ui_button.h`)

```c
#define UI_BTN_SAMPLE_MS      10
#define UI_BTN_DEBOUNCE_MS    30     // 3 equal samples
#define UI_BTN_TAP_MAX_MS    500     // SHORT      : held <  500
#define UI_BTN_LONG_MS       800     // TOO_SHORT  : 500 <= held < 800
                                     // LONG       : 800 <= held < 4000
#define UI_BTN_CANCEL_MS    4000     // CANCEL     : 4000 <= held < 10000
#define UI_BTN_VLONG_MS    10000     // VLONG      : 10000 <= held < 20000 (on release)
#define UI_BTN_STUCK_MS    20000     // held >= 20000: no event; disarmed
#define UI_BTN_REARM_MS      500     // released this long to re-arm
```

#### 4.2 Classifier

| Event | Condition | Fires |
|---|---|---|
| `UI_BTN_DOWN` | Debounced press accepted while armed | On press |
| `UI_BTN_SHORT` | Released, held < 500 ms | On release |
| `UI_BTN_TOO_SHORT` | Released, 500-799 ms | On release |
| `UI_BTN_LONG` | Released, 800-3999 ms | On release |
| `UI_BTN_CANCEL` | Released, 4000-9999 ms | On release |
| `UI_BTN_VLONG` | Released, 10000-19999 ms | On release |
| (none) | Still held at 20000 ms: the classifier disarms itself | — |

**Debounce.** The debounced level changes only after the raw level has held the new value for 30 ms, that is on its third equal sample (each sample stands for its 10 ms period; re-arming likewise takes 50 released samples). The edge is timestamped at the *first* sample of the new level, so durations carry no debounce bias. Glitches shorter than 30 ms are ignored on both edges.

**Arming.**
- `ui_btn_init(b, raw, now)` starts *disarmed* when `raw` is pressed.
- A disarmed classifier emits nothing, not even DOWN.
- It re-arms after the raw level has been released for 500 ms in a row.
- `ui_btn_disarm()` drops the current press. The firmware calls it after any effect that blocked the loop (§8.6) while the button is down.

**API.**

```c
typedef enum { UI_BTN_NONE, UI_BTN_DOWN, UI_BTN_SHORT, UI_BTN_TOO_SHORT, UI_BTN_LONG,
               UI_BTN_CANCEL, UI_BTN_VLONG } ui_btn_event_t;
typedef enum { UI_HOLD_NONE, UI_HOLD_BAR, UI_HOLD_LONG, UI_HOLD_CANCEL, UI_HOLD_VLONG,
               UI_HOLD_STUCK } ui_hold_phase_t;
typedef struct { ui_hold_phase_t phase; uint16_t permille; uint8_t secs_left; uint32_t held_ms; } ui_hold_t;

void ui_btn_init(ui_btn_t *b, bool raw_pressed, uint32_t now_ms);
ui_btn_event_t ui_btn_feed(ui_btn_t *b, bool raw_pressed, uint32_t now_ms); // every sample, <= 1 event
ui_hold_t ui_btn_hold(const ui_btn_t *b, uint32_t now_ms);  // phase NONE when up or disarmed
void ui_btn_disarm(ui_btn_t *b);
```

**Phases.** Times are milliseconds held.

| Held | Phase | Extra fields |
|---|---|---|
| < 500 | NONE | — |
| 500-799 | BAR | `permille = (held - 500) * 1000 / 300` |
| 800-3999 | LONG | — |
| 4000-9999 | CANCEL | `secs_left = ceil((10000 - held) / 1000)`, so 6..1 |
| 10000-19999 | VLONG | — |
| ≥ 20000 | STUCK | — |

#### 4.3 Wake and swallow

- **Waking.** If the screen is OFF when DOWN arrives, the screen turns on and that press is *swallowed*: its SHORT, TOO_SHORT, LONG or CANCEL does nothing.
- **A press belongs to the screen it starts on.** A release only ever acts on the state its DOWN arrived in (I7). So a press is also swallowed when:
  - it starts during BOOT, APPLYING or RESTARTING, which take no input and end by themselves;
  - the state it started in goes while it is held: a note or toast times out, BOOT ends, an effect finishes, or a model change closes a prompt (§7.7) or hides the page.
- **Why.** Otherwise a release acts on whatever came next. A hold meant to dismiss the `Wi-Fi is off.` toast, still held when the toast ends at 1.5 s, would land on `Wi-Fi AP off` in the menu and turn Wi-Fi on again.
- **Recovery still works blind.** A swallowed press still delivers VLONG.
- **Dimmed is not off.** A dimmed screen is readable, so a press on it is not swallowed.

#### 4.4 Feedback while held: row 1, the *interaction line*

| Phase | Row 1 | Example |
|---|---|---|
| NONE | Normal row 1, so quick taps never flash | `tap:next hold:Wi-Fi` |
| BAR | `hold [` + 14 cells + `]`, filled `round(permille * 14 / 1000)` cells | `hold [#########     ]` |
| LONG | Whole row inverted: `let go: ` + the action label (≤ 13 chars, §8.7) | `let go: Wi-Fi setup` |
| CANCEL | `let go: cancel  rec N` | `let go: cancel  rec 6` |
| VLONG | Whole row inverted: `let go: RECOVERY` | |
| STUCK | `stuck? let go` | |

- A swallowed press shows the normal row 1 until 4 s, then CANCEL, then VLONG.
- A press that started on a note or toast keeps the note's feedback (the bar, then `let go: ok`) for as long as it is held, even after the note has timed out under it: its release only ever dismisses the note.
- On JOIN QR, row 1 is part of the QR field. Once a press reaches BAR, and for as long as an event line (§5.4) shows, the screen draws the WI-FI page instead, so row 1 can carry it; the QR comes back when it ends.
- After release, the event line (§5.4) shows for 1.5 s:
  - `hold until bar fills` after TOO_SHORT;
  - `cancelled` after CANCEL.

#### 4.5 Why these numbers

| Choice | Reason |
|---|---|
| Tap < 500 ms | Covers slow and gloved taps. Meshtastic uses a 500 ms long press. |
| Dead zone 500-799 ms | An ambiguous press does nothing, and the bar appears exactly when a tap is no longer possible. |
| Hold fires on release, with the outcome shown first | Holding longer cancels it. |
| No double click | It would delay every tap by about 300 ms, gloves cannot do it reliably, and it is the easiest gesture to fire in a pocket. |
| Recovery on release at 10-20 s, nothing after 20 s | A button pinned in a bag fires nothing. |

### 5. Screen conventions

#### 5.1 Grid and fonts

- **Small font: misc-fixed 5x7.** `firmware/main/fonts/font5x7.h` (generated by `tools/bdf2c.py`, sha256 `fb8e75b4599b922c88c585ddbd8010a06e28dd51afb3d208f135f7c896a3517e`). Public domain (X.Org misc-misc 1.1.3, "Public domain font. Share and enjoy.").
  - Drawn in **6x8 cells**: advance 6, line 8. Glyph rows 0-6, with row 7 blank.
  - That gives **21 columns x 8 rows**, x 0-125. Columns 126-127 hold no text; they are the pixel-shift margin.
  - `ui_font_t UI_FONT_SMALL = {5, 7, 6, 8, ' ', '~', 1, font5x7}`.
- **Large font: misc-fixed 9x15.** `firmware/main/fonts/font9x15.h` (generated by `tools/bdf2c.py`, sha256 `a43360dc32d48175111facbe897446a2a96eb6cd510e861106479d4857ef9775`). Public domain.
  - At most one *large line* per screen, 14 characters at most (9 px advance, 126 px).
  - It covers two text rows, r and r+1, with r from 2 to 6. It never covers rows 0-1, so it never crosses the yellow/blue seam.
  - Drawn at y = 8r, centred in x 0-125, never inverted.
  - `ui_font_t UI_FONT_LARGE = {9, 15, 9, 16, ' ', '~', 2, font9x15}`.
  - Both fonts already match `ui_fb_t`'s column-major, bit-0-on-top layout, so `ui_fb_text()` draws them unchanged.
- **Grouped passwords.** When the large text is a password of exactly 12 characters, all from the generator alphabet, it is drawn in groups of 4 with a 4 px gap after characters 4 and 8 (12 x 9 + 2 x 4 = 116 px). The gaps are not characters. Small text never groups.
- **Licences.**
  - `firmware/main/fonts/COPYING` is the X.Org misc-misc COPYING file.
  - The generator is `tools/bdf2c.py` (MIT OR Apache-2.0).
  - Add both to `PROVENANCE.md`.

#### 5.2 Colour bands

- Rows 0-1 are yellow (Y0, Y1); rows 2-7 are blue (B2-B7).
- Inverted rows appear only for the menu cursor, the LONG/VLONG hold line, and warnings.

#### 5.3 Header (row 0) on status pages

| Columns | Content |
|---|---|
| 0-10 | Page title, padded |
| 11 | Wi-Fi: `W` AP up; `W` *inverted* when one or more phones have joined; `-` AP down |
| 12 | USB: `U` network device with an awake host; `u` network device with no host or a sleeping host; `S` serial console (setting or one-boot); `!` network start failed; blank without OTG |
| 13 | `>` while an rtl_tcp client streams |
| 14 | `R` inverted while a saved change waits for a restart |
| 15-16 | blank |
| 17-20 | Battery, right-aligned: ` 79%`, `100%`, ` chg`, `  --`. Inverted at 15% or less. Blank without battery hardware. |

Menus, edits, confirmations and notes use row 0 as a title of up to 21 characters, with no indicators.

#### 5.4 Row 1, the interaction line

The first of these that applies is shown:
1. Hold feedback (§4.4).
2. The *event line*, shown for 5 s after an event: `+ client 192.168.7.2`, `- client left`, `+ phone joined Wi-Fi`, `- phone left Wi-Fi`, `USB host attached`, `USB host left`, `cancelled`, `hold until bar fills`. The last two last 1.5 s.
3. The screen's hint.

NOTE, APPLYING, RESTARTING and BOOT have a fixed row 1. JOIN QR shows items 1 and 2 on the WI-FI page (§4.4).

#### 5.5 Body rules

- **Menus:** the cursor `>` sits in column 0 and the whole selected row is inverted. Values end at column 20. A value that waits for a restart ends in `*`. Row 7 is a help line for the selected item.
- **Truncation:** a string longer than its field is cut to field - 1 characters plus `~`.
- **Paired values on status pages** (`ch 6`, `ok`) are right-aligned to column 20. The text on their left is cut with `~` to leave at least one space.

#### 5.6 Numbers

| Value | Format |
|---|---|
| Frequency | `%.4f MHz` |
| Rate | `250k` (rate/1000) |
| Throughput | `%.2f Mbit/s` |
| Level | `%.0f` + `dBFS` (native IQ) or `dBm` (SX) |
| SNR | `%.1f` (`%.0f` on the SX127x RADIO row 5, which has no room for a decimal) |
| Uptime | `Nd HH:MM`, or `HH:MM` under a day |
| Heap | `K` = KiB |
| PSRAM | `M` = MiB with one decimal |
| Count on TRACKER (frames, uploaded) | Exact while it fits its field (5 characters for frames, 4 for uploaded), then whole thousands `123k`, millions `12M`, billions `4G`, rounded down: `99999`, `100k`, `9999k`, `10M` |
| Altitude | `12345 m`, whole metres; `>99999 m` and `<-9999 m` beyond those; nothing without one |
| Age | `N s ago` under 100 s, `N min ago` under 100 min, then `N h ago`, all rounded down; `>999 h ago` from 1000 h |

#### 5.7 JOIN QR geometry

- **Field.** Columns 0-10, x 0-64 by y 0-63, are lit; x = 65 is a dark gap. Text uses columns 11-20 (x 66-125).
- **Polarity.** Normal: a lit field with **unlit modules**.
- **Encoding.** `qrcodegen_encodeText(payload, tmp, qr, qrcodegen_Ecc_LOW, 1, 9, qrcodegen_Mask_AUTO, true)`.
  - Buffers are `qrcodegen_BUFFER_LEN_FOR_VERSION(9)` (353 B each), static.
  - `boostEcl = true` raises the ECC level for free when there is room.
  - Version 9 holds every legal SSID and password, including the worst case with every character escaped (208 B; v9-L holds 230 B), so encoding never fails for valid settings.
- **Scale.**
  - Size n ≤ 29 (version ≤ 3): scale 2. Origin `x = (65 - 2n) / 2` and `y = ((64 - 2n) / 2) & ~1`. For version 3 that is **(3, 2)**: modules span x 3-60 and y 2-59.
    - Module boundaries fall on even rows, so the 15/16 seam lies between modules.
    - Quiet zones: 3/4 px left/right, 2/4 px top/bottom.
  - n > 29 (versions 4-9, long passwords set from the web): scale 1, centred: `x = (65 - n) / 2`, `y = (64 - n) / 2`.
- **Payload.**
  - With a password: `WIFI:T:WPA;S:<ssid>;P:<pass>;;`.
  - Open network (empty password): `WIFI:T:nopass;S:<ssid>;;`.
  - `\ ; , : "` are escaped with `\`.
  - The existing `ui_wifi_qr_payload()` builds both.
- **Sizes.**

  | Password | Payload | Code |
  |---|---|---|
  | `sondefox` | 37 B | 3-M |
  | Generated (12 characters) | 41 B | 3-M |
  | 16 characters | 45 B | 3-L |

- **Caching.** The code is re-encoded only when the payload changes (§12.1, `ui_qr_cache_t`).

#### 5.8 Canonical frame, dump and mockup notation

- **Canonical frame.** `ui_raster()` draws a canonical frame with no pixel shift. `/api/screen` and the raster goldens use it.
- **Golden dump.** `ui_dump()` writes the text form:
  - **8 lines** of `|` + exactly 21 characters + `|`.
  - Then one attribute line: `@ inv=<list> big=<r|rg|-> qr=<0|1> on=<0|1> dim=<0|1>`.
    - `<list>` is a comma-separated list sorted by row then column, `-` if empty.
    - Its items are `r:*` (whole row), `r:c` (one cell) or `r:c1-c2` (a cell range).
    - `rg` means a grouped large line at row r.
  - Character 0x7F is a solid cell: a bar cell, drawn as a filled 5x7 block. It is dumped as `#`.
  - In columns 0-10 of a QR screen, `#` stands for the QR field.
  - A large line is dumped as its text, left-aligned, on its first row; its second row is blank. Group gaps are dumped as one space.
- **Mockups.** The mockups in §6-§7 are those dumps, with a row label and the attributes written after the row:
  - `inv`: whole row.
  - `inv@11`: cell 11.
  - `inv@17-20`: cells 17-20.
  - `big`: large line.
  - `big,grouped`: grouped large line.
  - Every mockup is a golden fixture (§15.3).

```
   |012345678901234567890|
```

**Fixture**, used for every mockup unless the mockup says otherwise:

| Field | Value |
|---|---|
| SSID | `SDRFOX-1A2B` |
| Password | `sondefox` (the default) |
| Channel | 6 |
| Wi-Fi | AP enabled and up, 1 phone joined |
| USB | network device, host attached |
| Client | 192.168.7.2 over USB, 4.00 Mbit/s |
| Front end | LR2021 at 403.0000 MHz, 250 kS/s (in 250012 S/s), -61 dBFS, SNR 18.4 dB, gain step 12, no losses or errors, CPU 41% |
| Battery | 3.98 V = 79% |
| Node | fw `0.1.0`, up 1d 02:13, heap 212K, PSRAM 7.6M, last reset `sw` |
| Generated password | `k7mqx3vd9tfa` |
| Tracker | none (`has_tracker` false: no TRACKER page). The §6.8 mockups add theirs. |

#### 5.9 Burn-in and power

| Condition | Behaviour |
|---|---|
| Status page idle for 30 s | Contrast 0x08 (dim). |
| Status page idle for `screen_off` x 10 s (default 60 s) | Screen off. |
| Screen turns off | The page becomes HOME, so the next wake (often in a pocket) lands where a hold only turns the screen off again. |
| Menus, edits, confirmations, notes | Never dim or turn off. They time out to their page after 30 s first. |
| JOIN QR idle for 60 s | Returns to WI-FI. The lit field is the largest burn-in risk on the panel. |
| Pixel shift | Every 60 s the panel frame moves 0, 1, 2, 1 px to the right (cycle). There is no vertical shift, which would push yellow rows into the blue band. |
| Link event | Client up/down, phone joined/left, USB host attach/detach: wakes an OFF screen for 15 s and sets the event line. |

### 6. Status pages

#### 6.1 BOOT splash

Shown from `ui_start()` until the first model arrives, at least 1.0 s and at most 5.0 s. Input is ignored.

Rows 1 (board) and 7 (firmware version) come from `ui_set_identity()`, which the UI task calls right after `ui_init()`. The model cannot supply them: it is first built after `ui_set_ready()` (§12.4), usually after the 1 s minimum. Once a model arrives, its `board` and `fw` are used.

```
Y0 |SDR-FOX node         |
Y1 |Meshnology W12       |
B2 |                     |
B3 |starting...          |
B4 |                     |
B5 |tap: next            |
B6 |hold 1 s: open/select|
B7 |fw 0.1.0             |
```

The first page after BOOT is HOME. On the one-boot serial boot it is USB.

#### 6.2 HOME (hold: screen off)

The large word is the first of these that applies:
1. `NO RADIO`: `fe_ok` is false.
2. `NO LINK`: the AP is down and no USB host is mounted.
3. `TEST SIGNAL`: the front end is a test generator.
4. `STREAMING`: a client is connected.
5. `READY`.

Streaming:
```
Y0 |HOME       WU>    79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |STREAMING            |  big
B3 |                     |
B4 |to 192.168.7.2 (USB) |
B5 |4.00 Mbit/s  250 kS/s|
B6 |403.0000 MHz SNR 18.4|
B7 |-61dBFS loss 0 drop 0|
```

- **Row 4:** `to <peer> (USB|WiFi)`. The link comes from `rtltcp_stats_t.link` (§13.3), not from the peer's address. The parentheses are dropped if the row would be longer than 21 characters.
- **Row 5, client rate too high:** when the client asked for more than the node can feed (`rate_too_high`, e.g. SDR++'s default 2.4 MS/s from the LR2021's 250 kS/s), row 5 is inverted `rate 2400k: use 250k` instead of throughput and rate (golden `home_rate_high`). Most of such a stream is lost: core 1 cannot upsample that fast and USB or Wi-Fi carry about 0.5 MS/s.
- **Row 7, LR2021:** level, FIFO `loss` (`fe_lr2021_stats` losses), network `drop` (`blocks_dropped`). SX127x: `-98dBm lost 0 drop 0`, where `lost` is edge overflows.

Ready (no client, no phone joined, USB with no host):
```
Y0 |HOME       Wu     79%|
Y1 |tap:next hold:scr off|
B2 |READY                |  big
B3 |                     |
B4 |W SDRFOX-1A2B    ch 6|
B5 |  pw sondefox        |
B6 |  192.168.4.1:1234   |
B7 |U no host (plug USB) |
```

- **Rows 4-6:** `W off` replaces them when the AP is down. A password longer than 16 characters reads `  pw: see WI-FI page`. An open network reads `  open, no password`.
- **Row 7:**
  - `U 192.168.7.1:1234` with a host mounted
  - `U host asleep` when suspended
  - `U serial console` in serial mode
  - `U serial (1 boot)` on the flashing boot
  - `U start failed` when the network device failed to start
  - empty without OTG

No link:
```
Y0 |HOME       -u     79%|
Y1 |tap:next hold:scr off|
B2 |NO LINK              |  big
B3 |                     |
B4 |Wi-Fi is off and no  |
B5 |USB host is attached.|
B6 |Plug in USB. To turn |
B7 |Wi-Fi on: tap hold x2|
```

No radio (USB host attached, no phone joined):
```
Y0 |HOME       WU     79%|
Y1 |tap:next hold:scr off|
B2 |NO RADIO             |  big
B3 |                     |
B4 |LR2021 did not answer|
B5 |(see /api/log). Links|
B6 |still work:          |
B7 |W 192.168.4.1:1234   |
```

- **Row 4** names the configured chip (`SX1276 did not answer`).
- **Row 7** shows the first working link: `W 192.168.4.1:1234`, else `U 192.168.7.1:1234`.

Test signal:
```
Y0 |HOME       WU>    79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |TEST SIGNAL          |  big
B3 |                     |
B4 |to 192.168.7.2 (USB) |
B5 |4.00 Mbit/s  250 kS/s|
B6 |synthetic IQ, no RF  |  inv
B7 |radio: RADIO > hold  |
```

- Row 6 reads `synthetic FSK, no RF` for the edge generator.
- With no client, rows 4-5 are the READY rows 4-5.

Low battery (only the header changes):
```
Y0 |HOME       WU>    12%|  inv@11,inv@17-20
```

#### 6.3 WI-FI (hold: Wi-Fi setup)

Default password (flagged):
```
Y0 |WI-FI      WU>    79%|  inv@11
Y1 |tap:next hold:Wi-Fi  |
B2 |SDRFOX-1A2B      ch 6|
B3 |sondefox             |  big
B4 |                     |
B5 |default pw: change it|  inv
B6 |192.168.4.1  1 joined|
B7 |rtl_tcp :1234 web :80|
```

Generated password:
```
Y0 |WI-FI      WU>    79%|  inv@11
Y1 |tap:next hold:Wi-Fi  |
B2 |SDRFOX-1A2B      ch 6|
B3 |k7mq x3vd 9tfa       |  big,grouped
B4 |                     |
B5 |WPA2, type no spaces |
B6 |192.168.4.1  1 joined|
B7 |rtl_tcp :1234 web :80|
```

Other passwords:
- **Custom, 8-14 characters:** a large line, not grouped. Row 5 reads `WPA2 password`.
- **Custom, longer than 14 characters:** small text wrapped at 21 over rows 3-5, holding up to 63 characters. If it fits in rows 3-4, row 5 reads `WPA2 password`.
  ```
  Y0 |WI-FI      WU>    79%|  inv@11
  Y1 |tap:next hold:Wi-Fi  |
  B2 |My-Fox-Node     ch 11|
  B3 |correct-horse-battery|
  B4 |-staple-41           |
  B5 |WPA2 password        |
  B6 |192.168.4.1  1 joined|
  B7 |rtl_tcp :1234 web :80|
  ```
- **Open network** (empty password, set from the web only): a large line `OPEN`, and row 5 inverted `no password: anyone`.

Forced on: the setting is off, but no USB network runs this boot (here the port is serial, with 1 phone joined), so the AP was started anyway. This replaces the row-5 default-password warning.
```
Y0 |WI-FI      WS     79%|  inv@11
Y1 |tap:next hold:Wi-Fi  |
B2 |SDRFOX-1A2B      ch 6|
B3 |sondefox             |  big
B4 |                     |
B5 |on for this boot only|  inv
B6 |192.168.4.1  1 joined|
B7 |(no USB network now) |
```

AP off. The page stays in the carousel, because its menu is where Wi-Fi is turned back on. The menu opens with its cursor on *Wi-Fi AP* (§7.1).
```
Y0 |WI-FI      -U>    79%|
Y1 |tap:next hold:Wi-Fi  |
B2 |Wi-Fi OFF            |  big
B3 |                     |
B4 |USB is the only link.|
B5 |SDRFOX-1A2B      ch 6|
B6 |pw sondefox          |
B7 |turn on: hold, hold  |
```

#### 6.4 JOIN QR (hold: Wi-Fi setup; only while the AP is up)

Default password:
```
Y0 |###########JOIN WI-FI|
Y1 |###########or type:  |
B2 |###########SDRFOX-   |
B3 |###########1A2B      |
B4 |###########password  |
B5 |###########sondefox  |
B6 |###########ch 6  WPA2|
B7 |###########hold:setup|
```

Generated password: the first 8 characters, then the last 4.
```
Y0 |###########JOIN WI-FI|
Y1 |###########or type:  |
B2 |###########SDRFOX-   |
B3 |###########1A2B      |
B4 |###########password  |
B5 |###########k7mqx3vd  |
B6 |###########9tfa  ch 6|
B7 |###########hold:setup|
```

Text rules:
- **SSID**, rows 2-3: wrapped at 10, breaking after the last `-`, `_` or space within the first 10 characters when there is one. At most 20 characters are shown, with `~` if cut.
- **Password**:
  - Up to 10 characters: row 5, with row 6 `ch N  WPA2` (`ch 11 WPA2` for two digits).
  - Generated (12 characters): 8 + 4 as shown.
  - Other passwords of 11-20 characters: wrapped at 10 over rows 5-6.
  - Longer: row 5 `see WI-FI`, row 6 `page`.
- **Open network:** row 4 `open net:`, row 5 `no pass`, row 6 `ch N`.
- **Version 4-9 codes** are drawn at 1x with the same text.

#### 6.5 USB (hold: USB setup; boards with USB OTG only)

Network device, host attached:
```
Y0 |USB        WU>    79%|  inv@11
Y1 |tap:next hold:USB    |
B2 |port: network (NCM)  |
B3 |host: attached       |
B4 |node 192.168.7.1     |
B5 |rtl_tcp :1234 web :80|
B6 |rx 1204    tx 98211  |
B7 |tx drop 0   retry 3  |
```

- **Row 2** uses `net_usb_status_t.mode` in capitals (`NCM`/`ECM`).
- **Row 3:** `host: asleep/locked` when suspended, `host: none - plug in` when not mounted.
- **Row 7:** inverted `serial after restart` while the saved mode is serial and the running mode is network.

Serial console (the setting):
```
Y0 |USB        WS     79%|  inv@11
Y1 |tap:next hold:USB    |
B2 |port: serial console |
B3 |USB-Serial-JTAG: logs|
B4 |and esptool. No USB  |
B5 |network this boot.   |
B6 |                     |
B7 |Wi-Fi is the link.   |
```

Row 7 reads inverted `network after restart` when the saved mode is network.

One-boot serial, for flashing:
```
Y0 |USB        WS     79%|  inv@11
Y1 |tap:next hold:USB    |
B2 |port: serial, 1 boot |
B3 |flash with esptool   |
B4 |now. Next boot: USB  |
B5 |network again.       |
B6 |                     |
B7 |Wi-Fi is the link.   |
```

Start failed (the setting is network, but `net_usb_start` failed):
```
Y0 |USB        W!     79%|  inv@11
Y1 |tap:next hold:USB    |
B2 |port: network FAILED |  inv
B3 |see /api/log. Wi-Fi  |
B4 |is on for this boot. |
B5 |                     |
B6 |                     |
B7 |                     |
```

#### 6.6 RADIO (hold: radio setup)

LR2021:
```
Y0 |RADIO      WU>    79%|  inv@11
Y1 |tap:next hold:radio  |
B2 |LR2021 raw IQ      ok|
B3 |ctr 403.0000 MHz     |
B4 |250k  in 250012 S/s  |
B5 |-61dBFS  SNR 18.4 dB |
B6 |FIFO loss 0  err 0   |
B7 |gain 12 drop 0 cpu41%|
```

SX127x (edge path; for boards enabled later):
```
Y0 |RADIO      WU>    79%|  inv@11
Y1 |tap:next hold:radio  |
B2 |SX1276 resynth     ok|
B3 |lsn 403.0012 MHz fol |
B4 |250k  prof RS41      |
B5 |-98dBm fl -112 SNR 14|
B6 |AFC +1240 Hz duty 50%|
B7 |edges 4800/s  lost 0 |
```

Row 4 reads inverted `rate 2400k: use 250k` while the client's rate is too high, as on HOME (golden `radio_rate_high`).

Other front-end states:
- **Test generator:** row 2 inverted, `TEST GEN IQ - NO RF` or `TEST GEN FSK - NO RF`; rows 3-7 as for the generator's path.
- **Missing chip:** row 2 inverted `LR2021 NOT FOUND`, row 3 `check /api/log`, rows 4-7 blank.

#### 6.7 NODE (hold: node menu)

```
Y0 |NODE       WU>    79%|  inv@11
Y1 |tap:next hold:node   |
B2 |battery 3.98 V   79% |
B3 |up 1d 02:13          |
B4 |Meshnology W12       |
B5 |fw 0.1.0    reset: sw|
B6 |heap 212K psram 7.6M |
B7 |screen off after 60 s|
```

- **Row 2:** `battery 4.21 V   chg` (above 4.2 V, or whenever the charger reports charging: `battery 4.09 V   chg` on a T-Beam), or `battery: none`. A trailing `?` marks an uncalibrated ADC.
- **Row 5**, reset name: `power`, `sw`, `panic`, `wdt`, `brown`, `deep`, `other`.
- **Row 7:**
  - `screen always on` when `screen_off == 0`.
  - Inverted `restart for USB port` (`restart for radio`, `restart for USB+radio`) while a change waits. (`restart pending: USB+radio` would not fit in 21 columns.)

#### 6.8 TRACKER (hold: screen off; only while the node decodes by itself)

- **When.** The page is in the carousel only while `m.has_tracker`: the firmware has the decoder and its task runs on this board, which is fixed per boot. It is the last page.
- **Read-only.** It shows the decoder, the sonde heard last, the upload to SondeHub, and the GPS or the clock. Every tracker setting stays on the web page (§16).
- **Hold.** There is no menu to open, so a hold turns the screen off, exactly as on HOME (the same transition, hint and label), and the page absorbs pocket holds the same way.
- **No large line, no wake.** Nothing on this page wakes the screen or keeps it on (§5.9): a sonde heard is not a link event.

Fixture for these mockups: the §5.8 one without its client, plus the tracker decoding 404.0000 MHz (one frequency in its list), 1234 frames, load 35%; an RS41 `X1234567` at 12345 m heard 3 s ago; upload ready with 120 frames uploaded and 2 waiting; a GPS fix with 7 satellites.

Decoding one frequency (golden `tracker_decoding`):
```
Y0 |TRACKER    WU     79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |decoding 404.0000 MHz|
B3 |1234 frames  load 35%|
B4 |X1234567         RS41|
B5 |12345 m       3 s ago|
B6 |uploaded 120   wait 2|
B7 |GPS fix        7 sats|
```

Three frequencies in turn, nothing heard yet, upload off, a board without a GPS (`tracker_multi`):
```
Y0 |TRACKER    WU     79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |decoding      3 freqs|
B3 |0 frames     load 61%|
B4 |no sonde heard yet   |
B5 |                     |
B6 |upload off           |
B7 |clock: time server   |
```

Overloaded: input is being dropped (`tracker_overload`; four frequencies, load 100%):
```
Y0 |TRACKER    WU     79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |decoding      4 freqs|
B3 |OVERLOAD: input lost |  inv
B4 |X1234567         RS41|
B5 |12345 m       3 s ago|
B6 |uploaded 120   wait 2|
B7 |GPS fix        7 sats|
```

A recording played into the decoder: an amateur payload heard 150 s ago, the upload held back, the GPS without a fix (`tracker_recording`):
```
Y0 |TRACKER    WU     79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |decoding a recording |
B3 |87 frames     load 8%|
B4 |4FSKTEST-V2  Horus v2|
B5 |31520 m     2 min ago|
B6 |upload: error, retry |
B7 |GPS searching        |
```

Paused by the fixture's SDR client; 123456 frames so far, the last sonde sent no serial and no position 2 h 5 min ago; no route to SondeHub, no GPS module answering (`tracker_paused`):
```
Y0 |TRACKER    WU>    79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |paused: SDR client   |
B3 |123k frames   load 0%|
B4 |no serial yet     DFM|
B5 |              2 h ago|
B6 |upload: no uplink    |
B7 |GPS: no module       |
```

Switched off, with the fixture's client streaming; no callsign for the upload, GPS switched off (`tracker_off`). Rows 3-5 are blank whatever was decoded before:
```
Y0 |TRACKER    WU>    79%|  inv@11
Y1 |tap:next hold:scr off|
B2 |off (set on web page)|
B3 |                     |
B4 |                     |
B5 |                     |
B6 |upload: no callsign  |
B7 |GPS off              |
```

Row 1 while held 0.8-4 s (single-row golden `tracker_hold`):
```
Y1 |let go: screen off   |  inv
```

- **Row 2**, by `trk_state`:

  | `trk_state` | Row 2 |
  |---|---|
  | `UI_TRK_OFF` | `off (set on web page)` |
  | `UI_TRK_IDLE` | `on: nothing to decode` |
  | `UI_TRK_CLIENT` | `paused: SDR client` |
  | `UI_TRK_REPLAY` | `decoding a recording` |
  | `UI_TRK_DECODING` | `decoding` and, right-aligned, `trk_freq_hz` as `404.0000 MHz`; with `trk_n_freqs > 1` the count instead: `3 freqs` |

  A frequency of 1000 MHz or more leaves 7 columns for the label, which is cut by §5.5: `decodi~ 2400.0000 MHz`.
- **Row 3:** `N frames` (`1 frame`) and, right-aligned, `load P%`: the decoder task's share of its core. The count takes 5 characters at most (§5.6); from 100% the load closes up (`load100%`), so the row always fits: `99999 frames load100%`. While `trk_overload` the row reads `OVERLOAD: input lost`, inverted.
- **Rows 4-5**, the sonde heard last:
  - Nothing heard (`!trk_sonde`): row 4 `no sonde heard yet`, row 5 blank.
  - Row 4: the serial and, right-aligned, the type name (10 characters at most). Without a serial: `no serial yet`. A 15-character serial fits next to a type of up to 5 characters; next to a longer one it is cut by §5.5 (`ABCDEFGHIJK~ Horus v2`).
  - Row 5: the altitude (blank without one, `trk_alt_m == INT32_MIN`) and, right-aligned, the age (§5.6).
- **Rows 3-5 are blank while the tracker is off**: nothing is being decoded. Rows 6-7 still show.
- **Row 6**, by `up_state`:

  | `up_state` | Row 6 |
  |---|---|
  | `UI_UP_NONE` (no upload in this firmware) | blank |
  | `UI_UP_OFF` | `upload off` |
  | `UI_UP_NO_CALLSIGN` | `upload: no callsign` |
  | `UI_UP_NO_CLOCK` | `upload: no clock` |
  | `UI_UP_NO_UPLINK` | `upload: no uplink` |
  | `UI_UP_WAITING` | `upload: error, retry` |
  | `UI_UP_BLOCKED` | `upload: not in build` |
  | `UI_UP_READY` | `uploaded N` and, right-aligned, `wait W` |

  N takes 4 characters at most (§5.6): `uploaded 9999 wait 99`, `uploaded 10k  wait 99`. With 100 or more waiting the label is `sent`, which is what fits: `sent 123k    wait 256`.
- **Row 7:** the GPS; on a board without one (`gps_state == UI_GPS_NONE`) the source of the clock.

  | State | Row 7 |
  |---|---|
  | `UI_GPS_OFF` | `GPS off` |
  | `UI_GPS_NO_MODULE` | `GPS: no module` |
  | `UI_GPS_SEARCH` | `GPS searching` |
  | `UI_GPS_FIX` | `GPS fix` and, right-aligned, `7 sats` (`1 sat`) |
  | no GPS, `UI_CLK_NONE` | `clock not set` |
  | no GPS, `UI_CLK_SERVER` | `clock: time server` |
  | no GPS, `UI_CLK_GPS` | `clock: GPS` |
  | no GPS, `UI_CLK_HAND` | `clock: set by hand` |

- A value outside its enum is drawn as the first one (off, none, no GPS, clock not set).
- No row can overflow. With every value at its largest (4294967295 frames, load 255%, a 15-character serial, ±2 billion m, 4294967295 s, 65535 waiting, 255 satellites) nothing in rows 3 and 5-7 is cut: their numbers shorten or stop at a limit (§5.6). Row 2 cuts only the text on the left (§5.5). Row 4 keeps the serial or callsign whole and cuts the type instead, to 5 columns at least (`ABCDEFGHIJKLMNO Horu~`).

### 7. Menus, edits, confirmations, recovery and notes

- Every menu ends in `Back`. Taps move the cursor down and wrap.
- Row 1 hints: `tap:move hold:select` in menus, confirmations and recovery; `tap:change hold:set` in edits; `press: OK` in notes.
- The default cursor is item 0, except for the WI-FI menu while the AP is down.

#### 7.1 WI-FI SETUP (from WI-FI or JOIN QR)

| # | Item | Value | Shown when | LONG does |
|---|---|---|---|---|
| 0 | New password | — | always | AP up: NEWPASS. AP down: note `WI-FI IS OFF`. |
| 1 | Wi-Fi AP | `on` / `off` / `forced` | the board has USB OTG | `on`: the link rule check, then CONFIRM(WIFI_OFF). `off` or `forced`: `UI_FX_SET_AP(1)` at once. Turning on only adds a link, so it needs no confirmation. |
| 2 | Channel | `N` | always | EDIT(CHANNEL) |
| 3 | Back | — | always | PAGE(origin) |

The default cursor is item 1 while the AP is down, otherwise item 0. On a board without OTG the list is New password, Channel, Back.

```
Y0 |WI-FI SETUP          |
Y1 |tap:move hold:select |
B2 |>New password        |  inv
B3 | Wi-Fi AP          on|
B4 | Channel            6|
B5 | Back                |
B6 |                     |
B7 |random 12 chars + QR |
```

AP down: the cursor starts on Wi-Fi AP.
```
Y0 |WI-FI SETUP          |
Y1 |tap:move hold:select |
B2 | New password        |
B3 |>Wi-Fi AP         off|  inv
B4 | Channel            6|
B5 | Back                |
B6 |                     |
B7 |on: applies now      |
```

Help lines (row 7):

| Item | Help |
|---|---|
| New password | `random 12 chars + QR` |
| Wi-Fi AP, on | `off: USB-only, live` |
| Wi-Fi AP, off | `on: applies now` |
| Wi-Fi AP, forced | `forced on: hold=keep` |
| Channel | `1, 6, 11; applies now` |
| Back | (empty) |

#### 7.2 USB SETUP (from USB)

| # | Item | Value | Shown when | LONG does |
|---|---|---|---|---|
| 0 | Port mode | `network` / `serial`, plus `*` while pending | always | EDIT(USB_MODE) |
| 1 | Serial for flashing | — | the network device runs this boot | CONFIRM(SERIAL_ONCE) |
| 2 | Back | — | always | PAGE(origin) |

```
Y0 |USB SETUP            |
Y1 |tap:move hold:select |
B2 |>Port mode    network|  inv
B3 | Serial for flashing |
B4 | Back                |
B5 |                     |
B6 |                     |
B7 |applies at restart   |
```

- With a pending change, the value reads `serial*` and row 6 reads `* = after restart`.
- Help for Serial for flashing: `1 boot, for esptool`. Back has no help.

#### 7.3 RADIO SETUP (from RADIO)

| # | Item | Shown when | LONG does |
|---|---|---|---|
| 0 | Front end `LR2021` | always | EDIT(FRONTEND) |
| 1 | Rescan | `listen_mode == LISTEN_SCAN` | `UI_FX_RESCAN`, then the toast `rescanning`, then PAGE(RADIO) |
| 2 | Back | always | PAGE(origin) |

```
Y0 |RADIO SETUP          |
Y1 |tap:move hold:select |
B2 |>Front end     LR2021|  inv
B3 | Rescan              |
B4 | Back                |
B5 |                     |
B6 |                     |
B7 |applies at restart   |
```

- Help for Rescan: `sweep the span again`.
- Front-end values are the chips the board has, in this order:
  - W12: `LR2021`, `TEST IQ`, `TEST FSK`.
  - SX127x boards: `SX1276`, `TEST FSK`, `TEST IQ`.

#### 7.4 NODE (from NODE)

| # | Item | LONG does |
|---|---|---|
| 0 | Restart | CONFIRM(RESTART) |
| 1 | Screen off `60 s` | EDIT(SCREEN) |
| 2 | Back | PAGE(origin) |

```
Y0 |NODE                 |
Y1 |tap:move hold:select |
B2 |>Restart             |  inv
B3 | Screen off      60 s|
B4 | Back                |
B5 |                     |
B6 |                     |
B7 |clients drop ~3 s    |
```

- Help for Restart while a change is pending: `applies: USB port` (`radio`, `USB+radio`).
- Help for Screen off: `any press wakes it`.

#### 7.5 Edit screens

Each opens on the **current saved** value. A tap moves to the next value, wrapping round. A hold on an unchanged value returns to the menu and does nothing. While the value equals the current one, row 5 reads `now X - hold: keep`, or `now X - keep` where that does not fit in 21 columns (`now network - keep`).

| Edit | Values (tap order) |
|---|---|
| CHANNEL | Ascending over {1, 6, 11} plus the current channel if it is another of 1-11. Channels 12-13 are not allowed anywhere (device, web or stored settings): ESP-IDF's default Wi-Fi country `01` (world safe mode, which this firmware never changes) allows only 1-11, and `esp_wifi_set_config()` refuses 12-13 with `ESP_ERR_INVALID_ARG`, so the AP would not come up. |
| USB_MODE | network ↔ serial |
| FRONTEND | The board's list (§7.3) |
| SCREEN | 30 s (3), 60 s (6), 5 min (30), never (0), plus the current value if it is none of these. The label is `N s` up to 60 s (and for any value that is not whole minutes), otherwise `N min`. |

Channel, after one tap (6 → 11):
```
Y0 |WI-FI CHANNEL        |
Y1 |tap:change hold:set  |
B2 |                     |
B3 |ch 11                |  big
B4 |                     |
B5 |now 6  (1, 6 or 11)  |
B6 |1 phone drops, then  |
B7 |rejoins by itself.   |
```
With no phone joined, rows 6-7 read `no phone joined now` and blank.

USB port mode:
```
Y0 |USB PORT MODE        |
Y1 |tap:change hold:set  |
B2 |                     |
B3 |SERIAL               |  big
B4 |                     |
B5 |now: network         |
B6 |logs + esptool, no   |
B7 |USB network. Restart.|
```
For `NETWORK`, rows 6-7 read `USB network device` and `192.168.7.1. Restart.`.

Front end:
```
Y0 |FRONT END            |
Y1 |tap:change hold:set  |
B2 |                     |
B3 |TEST IQ              |  big
B4 |                     |
B5 |now: LR2021          |
B6 |synthetic IQ, no RF: |
B7 |tests link + client  |
```
`TEST FSK` rows 6-7: `synthetic sonde FSK,` and `no RF. Restart.`. The radio itself (`LR2021`): `real radio. Restart.`.

Screen timeout:
```
Y0 |SCREEN OFF AFTER     |
Y1 |tap:change hold:set  |
B2 |                     |
B3 |5 min                |  big
B4 |                     |
B5 |now: 60 s            |
B6 |any press wakes it;  |
B7 |dims after 30 s      |
```
For `never`, rows 6-7 read `never: dims + shifts` and `to limit burn-in`.

#### 7.6 Confirmations

The cursor starts on Cancel; a tap toggles it and a hold selects.

Turn Wi-Fi off. It is shown only when the link rule allows it.
```
Y0 |TURN WI-FI OFF?      |
Y1 |tap:move hold:select |
B2 |1 phone joined; a    |
B3 |client on Wi-Fi will |
B4 |drop. USB stays up.  |
B5 |                     |
B6 |>Cancel              |  inv
B7 | Turn Wi-Fi off      |
```
With no USB host mounted, rows 2-5 read `No USB host now: no`, `link until you plug`, `in USB.`, and blank.

New password. The candidate is generated as the screen opens and shown before anything changes:
```
Y0 |NEW WI-FI PASSWORD   |
Y1 |tap:move hold:select |
B2 |new:                 |
B3 |k7mq x3vd 9tfa       |  big,grouped
B4 |                     |
B5 |1 phone will drop    |
B6 |>Cancel              |  inv
B7 | Use it, show QR     |
```
- With no phone joined, row 5 reads `old password stops`.
- Every entry to this screen generates a fresh candidate. A candidate is never stored unless it is used.

Serial for flashing:
```
Y0 |SERIAL FOR FLASHING? |
Y1 |tap:move hold:select |
B2 |Restart with USB as a|
B3 |serial port for one  |
B4 |boot (esptool). USB +|
B5 |Wi-Fi clients drop.  |
B6 |>Cancel              |  inv
B7 | Restart to serial   |
```
While `ap_enabled == 0`, row 5 reads `Wi-Fi on for it.`.

Restart:
```
Y0 |RESTART?             |
Y1 |tap:move hold:select |
B2 |Clients drop; back in|
B3 |about 3 s.           |
B4 |Applies: USB port =  |
B5 |serial.              |
B6 |>Cancel              |  inv
B7 | Restart now         |
```
Rows 4-5 are blank when nothing is pending, or read `Applies: front end =` and `TEST IQ.`.

#### 7.7 Restart to apply

Shown after saving a restart-class setting. The cursor starts on **Later**.
```
Y0 |RESTART TO APPLY     |
Y1 |tap:move hold:select |
B2 |Saved: USB port mode |
B3 |= serial. It runs    |
B4 |after a restart; now |
B5 |still network.       |
B6 |>Later               |  inv
B7 | Restart now         |
```
For the front end: `Saved: front end =`, `TEST IQ. It runs`, `after a restart; now`, `still LR2021.`.

- The prompt is about the setting just saved, and shows its saved value as the model reports it, so a web change to another pending value shows at once.
- If that setting is set back from the web while the prompt is open (its pending bit clears), nothing waits for a restart any more: the prompt closes with the toast `change cancelled`, then MENU, so *Restart now* cannot restart for nothing. A press held meanwhile is used up (§4.3). Another setting changing, or a front-end change that still waits, leaves the prompt as it is.
- CONFIRM(RESTART) does not close when its pending change goes away: a restart is still a legitimate choice there, and rows 4-5 simply drop the `Applies:` line.

#### 7.8 Recovery

Opened by a release after 10-20 s, from any state except BOOT, APPLYING and RESTARTING. The cursor starts on **Links on**, which only enables.
```
Y0 |RECOVERY             |
Y1 |tap:move hold:select |
B2 |>Links on            |  inv
B3 | Exit                |
B4 |                     |
B5 |Wi-Fi AP on now, USB |
B6 |network at restart,  |
B7 |ch 1-11, pw kept.    |
```
- With the cursor on Exit, rows 5-7 read `back to the page`, blank, blank.
- Without OTG, rows 5-7 read `Wi-Fi AP on, channel`, `1-11, pw kept.`, blank.

#### 7.9 Notes, toasts and transient screens

- A **note** lasts 4 s; a **toast** lasts 1.5 s. A SHORT, TOO_SHORT or LONG dismisses either early, and the press is used up.
- The dismissing press is used up even if the note times out while it is still held: its release then does nothing on the screen that follows, and row 1 keeps `let go: ok` (§4.3). A release after 10-20 s still opens Recovery.

Refusal (note):
```
Y0 |CAN'T TURN WI-FI OFF |
Y1 |press: OK            |
B2 |It would leave no    |
B3 |network link: the USB|
B4 |port is set to serial|
B5 |console. Set USB port|
B6 |mode to network      |
B7 |first.               |
```
When the USB network device is not running this boot (serial-once or start failed), rows 3-7 read `network link: USB is`, `not a network device`, `this boot. Restart`, `first.`, blank.

Other notes use the same layout:

| Title | Body rows 2-4 |
|---|---|
| `CAN'T USE SERIAL` | `Wi-Fi is off, so USB` / `is the only link.` / `Turn Wi-Fi on first.` |
| `WI-FI IS OFF` | `Turn the Wi-Fi AP on` / `first: a new password` / `applies to the AP.` |
| `FAILED` | `<esp_err_to_name>` / `Nothing was changed.` / (blank) |
| `LINKS ON` | `Wi-Fi AP is on.` / `USB port: network` / `after a restart.` (the last two rows only when the USB mode changed) |

Applying (while an effect runs; button events are dropped):
```
Y0 |WI-FI SETUP          |
Y1 |                     |
B2 |                     |
B3 |applying...          |
B4 |                     |
B5 |                     |
B6 |                     |
B7 |                     |
```
Row 0 is the title of the screen that started the effect.

Toast after a live change:
```
Y0 |WI-FI SETUP          |
Y1 |                     |
B2 |                     |
B3 |Wi-Fi is off.        |
B4 |USB: 192.168.7.1     |
B5 |                     |
B6 |                     |
B7 |                     |
```
Other toast bodies:

| After | Body |
|---|---|
| Wi-Fi on | `Wi-Fi on:` / `SDRFOX-1A2B` |
| Channel | `channel 11` / `phones rejoin` |
| Screen timeout | `screen off after` / `5 min` |
| Pending setting set back | `change cancelled` |
| Rescan (title `RADIO SETUP`, then PAGE(RADIO)) | `rescanning` |

Restarting:
```
Y0 |RESTARTING           |
Y1 |                     |
B2 |back in about 3 s    |
B3 |                     |
B4 |W SDRFOX-1A2B        |
B5 |U 192.168.7.1        |
B6 |                     |
B7 |                     |
```
Rows 4-5 show only the links that will exist after the restart.

Restarting to serial:
```
Y0 |RESTARTING TO SERIAL |
Y1 |                     |
B2 |USB is a serial port |
B3 |for this boot. Flash:|
B4 |esptool --chip       |
B5 |esp32s3 write-flash  |
B6 |Next boot: network   |
B7 |device again.        |
```

Hold-feedback and event-line rows (row 1 only):
```
Y1 |hold [#########     ]|
Y1 |let go: Wi-Fi setup  |  inv
Y1 |hold until bar fills |
Y1 |let go: cancel  rec 6|
Y1 |let go: RECOVERY     |  inv
Y1 |stuck? let go        |
Y1 |cancelled            |
Y1 |+ client 192.168.7.2 |
```

#### 7.10 Press counts from HOME (Wi-Fi up, OTG board)

| Task | Gestures |
|---|---|
| See the password | tap |
| Show the join QR | tap, tap |
| Screen off | hold |
| New password | tap, hold, hold, tap, hold |
| Wi-Fi off (link rule allows) | tap, hold, tap, hold, tap, hold |
| Wi-Fi on (while off; the carousel then has no QR page) | tap, hold, hold |
| Channel 6 → 11 | tap, hold, tap, tap, hold, tap, hold |
| USB serial + restart | tap x3, hold, hold, tap, hold, tap, hold |
| Serial for flashing | tap x3, hold, tap, hold, tap, hold |
| Recovery: links on | hold 10-20 s, release, hold 1 s |

### 8. State machine (`firmware/main/ui.[ch]`, portable)

The state machine is pure C. It has no clock: every call carries `now_ms`. Effects leave as `ui_fx_t` values for the firmware to run.

#### 8.1 Interfaces

```c
// ui.h
typedef enum { UI_PG_HOME, UI_PG_WIFI, UI_PG_QR, UI_PG_USB, UI_PG_RADIO, UI_PG_NODE, UI_PG_TRACKER,
               UI_PG_COUNT } ui_page_t; // the carousel order
typedef enum { UI_LINK_NONE, UI_LINK_WIFI, UI_LINK_USB } ui_link_t;
// The TRACKER page (§6.8): decoding on the node, its upload, and the GPS or clock.
typedef enum { UI_TRK_OFF, UI_TRK_IDLE, UI_TRK_CLIENT, UI_TRK_DECODING, UI_TRK_REPLAY } ui_trk_t;
typedef enum { UI_UP_NONE, UI_UP_OFF, UI_UP_NO_CALLSIGN, UI_UP_NO_CLOCK, UI_UP_NO_UPLINK, UI_UP_WAITING,
               UI_UP_READY, UI_UP_BLOCKED } ui_up_t;
typedef enum { UI_GPS_NONE, UI_GPS_OFF, UI_GPS_NO_MODULE, UI_GPS_SEARCH, UI_GPS_FIX } ui_gps_t;
typedef enum { UI_CLK_NONE, UI_CLK_SERVER, UI_CLK_GPS, UI_CLK_HAND } ui_clk_t;

typedef struct {                 // rebuilt by the firmware every 500 ms
    // capabilities (fixed per boot)
    bool has_usb_otg, has_battery;
    uint8_t fe_choices[4], n_fe; // frontend_id_t values this board offers
    const char *board, *fw, *default_pass;
    // saved settings, and the snapshot taken at boot
    uint8_t ap_enabled, ap_channel, usb_mode, frontend, listen_mode, screen_off;
    uint8_t boot_usb_mode, boot_frontend;
    char ssid[33], pass[65];
    // live: Wi-Fi
    bool ap_up, ap_forced; uint8_t stations;
    // live: USB
    bool usb_net_running, usb_host, usb_suspended, usb_serial_once, usb_failed;
    const char *usb_kind;        // "ncm" / "ecm"
    uint32_t usb_rx, usb_tx, usb_tx_drops, usb_tx_retries;
    // live: client
    bool client; ui_link_t client_link; char peer[24]; float mbit_s;
    // live: radio
    const char *fe_label;        // "LR2021 raw IQ", "SX1276 resynth", ...
    const char *chip;            // "LR2021" / "SX1276"
    bool fe_ok, native_iq, testgen;
    uint32_t center_hz, listen_hz, rate_hz; double in_rate;
    float level, floor, snr_db; int32_t afc_hz; float duty; const char *profile, *mode;
    uint32_t fifo_losses, fifo_errors, edge_overflows, edges_per_s, blocks_dropped;
    uint8_t gain_step; float cpu_load;
    // node
    int bat_mv; bool bat_cal;    // bat_mv < 0: no reading
    bool bat_charging;           // the charger says so (PMU boards); shown as chg
    uint32_t uptime_s, heap_free, psram_free; const char *reset;
    // tracker: decoding on the node (the TRACKER page, §6.8)
    bool has_tracker;            // this firmware decodes on this board (fixed per boot)
    uint8_t trk_state;           // ui_trk_t
    uint8_t trk_n_freqs;         // frequencies in its list
    uint8_t trk_load_pct;        // decoder task, percent of its core
    bool trk_overload;           // input is being dropped
    bool trk_sonde;              // a sonde was heard: serial, type, altitude and age are valid
    uint32_t trk_freq_hz;        // the frequency (the first of the tune it is on)
    uint32_t trk_frames;         // frames decoded
    char trk_serial[16];         // the sonde heard last; may be empty (no serial yet)
    const char *trk_type;        // "RS41", "DFM", "Horus v2", ...: static text
    int32_t trk_alt_m;           // INT32_MIN: no altitude
    uint32_t trk_age_s;          // seconds since it was heard
    // ... its upload to SondeHub
    uint8_t up_state;            // ui_up_t (UI_UP_NONE: not in this firmware)
    uint16_t up_wait;            // frames waiting
    uint32_t up_sent;            // frames uploaded
    // ... and the GPS, or without one the clock
    uint8_t gps_state;           // ui_gps_t (UI_GPS_NONE: no GPS on this board)
    uint8_t gps_sats;
    uint8_t clock_src;           // ui_clk_t
} ui_model_t;                    // held three times in internal RAM: keep the types small

typedef enum { UI_FX_NONE, UI_FX_SET_AP, UI_FX_SET_CHANNEL, UI_FX_SET_PASS, UI_FX_SET_SCREEN,
               UI_FX_SET_USB_MODE, UI_FX_SET_FRONTEND, UI_FX_RESCAN, UI_FX_RESTART,
               UI_FX_SERIAL_ONCE, UI_FX_RECOVER_LINKS } ui_fx_kind_t;
typedef struct { ui_fx_kind_t kind; int32_t arg; char pass[13]; } ui_fx_t;

void ui_init(ui_t *u, uint32_t (*rand32)(void), uint32_t now_ms);
void ui_set_identity(ui_t *u, const char *board, const char *fw); // BOOT rows 1 and 7 (§6.1); in ui_private.h
void ui_set_model(ui_t *u, const ui_model_t *m, uint32_t now_ms);
void ui_event(ui_t *u, ui_btn_event_t ev, uint32_t now_ms);
void ui_tick(ui_t *u, uint32_t now_ms);
bool ui_take_fx(ui_t *u, ui_fx_t *fx);       // true once per effect; at most one outstanding
void ui_fx_done(ui_t *u, bool ok, const char *err, uint32_t now_ms);
void ui_test_home(ui_t *u, uint32_t now_ms); // test API reset
// view queries the firmware needs
bool ui_screen_on(const ui_t *u); bool ui_dimmed(const ui_t *u); uint8_t ui_shift(const ui_t *u);
const char *ui_state_name(const ui_t *u);    // "page:wifi", "page:tracker", "menu:usb", "edit:channel", ...
```

The page names in `ui_state_name()` (`page:<name>`) and in `/api/ui` (`"page"`, `"origin"`) are `home`, `wifi`, `qr`, `usb`, `radio`, `node` and `tracker`.

```c
// ui_view.h
typedef struct {
    char row[8][22];             // dump characters, 0x7F = solid cell
    uint8_t inv_rows;            // bit r: row r inverted
    uint32_t inv_cells[8];       // bit c: cell c of row r inverted
    int8_t big_row;              // -1 = none
    char big[15]; bool big_grouped;
    bool qr; char qr_payload[224];
    bool screen_on, dimmed; uint8_t shift;
} ui_screen_t;
void ui_view(const ui_t *u, ui_hold_t hold, uint32_t now_ms, ui_screen_t *out);
size_t ui_dump(const ui_screen_t *s, char *out, size_t cap);  // §5.8 format
int ui_batt_pct(int mv);                                     // -1 = none, 101 = chg
// ui_raster.h
typedef struct { char payload[224]; uint8_t qr[353], tmp[353]; bool ok; } ui_qr_cache_t;
void ui_raster(const ui_screen_t *s, ui_qr_cache_t *qc, ui_fb_t *fb); // canonical, unshifted
```

#### 8.2 Context (`ui_t`)

| Group | Fields |
|---|---|
| State | `st`, `page`, `origin` (the page a menu was opened from), `menu`, `cursor`, `taps` (SHORTs since entering `st`) |
| Edit | `edit_kind`, `edit_val` |
| Confirm | `confirm_kind`, `ccur` |
| New password | `cand[13]` |
| Note/toast | `msg_id`, `msg_arg[24]`, `msg_until`, `msg_next` (state + page) |
| Effect | `fx` (pending), `fx_taken`, `after_ok`, `after_fail` |
| Timers | `t_enter`, `t_input`, `t_wake_until`, `t_shift` |
| Screen | `screen_on`, `dimmed`, `shift_idx` |
| Press | `pressing` (a DOWN arrived, no release yet), `press_note` (it arrived in NOTE), `swallow` (the press is used up) |
| Row 1 | `event_text[22]`, `event_until` |
| Model | `m` (current), `prev` (for edge detection), `have_model` |

**States:** `BOOT`, `OFF`, `PAGE`, `MENU`, `EDIT`, `CONFIRM`, `NEWPASS`, `RESTART_PROMPT`, `RECOVERY`, `APPLYING`, `NOTE`, `RESTARTING`.

**Visible pages:** HOME, WI-FI, RADIO and NODE always; QR while `m.ap_up`; USB while `m.has_usb_otg`; TRACKER while `m.has_tracker`.

**Pending restart:** `usb_mode != boot_usb_mode || frontend != boot_frontend`. Because it is derived from the model, a pending change saved from the web shows the same way.

**Link rule:** the UI calls `settings_links_ok()` (§11.3) with the model's values.

#### 8.3 Global rules (checked before the state table, in this order)

| # | Rule |
|---|---|
| G1 | `UI_BTN_VLONG` in any state except BOOT, APPLYING or RESTARTING: screen on, undim, `swallow = 0`, then RECOVERY(ccur 0, origin = current page). |
| G2 | `UI_BTN_DOWN`: `t_input = now`, `pressing = 1`, `press_note = 1` in NOTE (else 0), `swallow = 1` in OFF, BOOT, APPLYING or RESTARTING (else 0). In BOOT, APPLYING or RESTARTING: nothing more. If dimmed, undim. In OFF: screen on, then PAGE(page). In NOTE: nothing more (the release dismisses the note). Every release (any other event) first clears `pressing` and `press_note`. |
| G3 | SHORT, TOO_SHORT, LONG or CANCEL while `swallow`: clear `swallow`, nothing else. |
| G4 | In BOOT, APPLYING or RESTARTING, every other button event is dropped (a DOWN there only does G2). |
| G5 | TOO_SHORT outside NOTE → event line `hold until bar fills` for 1.5 s. CANCEL in any state → `cancelled` for 1.5 s. No transition. |
| G6 | Every SHORT increments `taps`. Entering any state sets `taps = 0` and `t_enter = now`; entering one while `pressing` (a tick, a model or an effect result moved the UI on under a held press) also sets `swallow = 1`, so a release only ever acts on the state its DOWN arrived in (I7). |
| G7 | `ui_set_model()`: store `prev = m`, then `m = new`. If the current page is no longer visible, go to PAGE(HOME), or PAGE(WIFI) when QR disappeared. Detect edges: client up/down, stations up/down, USB host mount/unmount. On an edge, set the event line for 5 s and set `t_wake_until = now + 15000`. If OFF: screen on, then PAGE(page). If dimmed: undim. |

#### 8.4 Transitions

| State | Event / guard | Effect | Next |
|---|---|---|---|
| BOOT | tick, `have_model && now - t_enter >= 1000`, or `now - t_enter >= 5000` | — | PAGE(`usb_serial_once` ? USB : HOME) |
| OFF | DOWN (G2) | — | PAGE(page) |
| PAGE(p) | SHORT | — | PAGE(next visible after p) |
| PAGE(HOME or TRACKER) | LONG | screen off, page = HOME | OFF |
| PAGE(WIFI or QR) | LONG | — | MENU(WIFI, cursor = `ap_up` ? 0 : index of Wi-Fi AP, origin = WIFI) |
| PAGE(USB, RADIO or NODE) | LONG | — | MENU(that menu, 0, origin = p) |
| PAGE(QR) | tick, `now - t_input >= 60000` | — | PAGE(WIFI) |
| PAGE(*) | tick, `!dimmed && now - t_input >= 30000 && now >= t_wake_until` | dim | same |
| PAGE(*) | tick, `screen_off > 0 && now - t_input >= screen_off * 10000 && now >= t_wake_until` | screen off, page = HOME | OFF |
| PAGE(*) | tick, `now - t_shift >= 60000` | `shift_idx = (shift_idx + 1) % 4`, `t_shift = now` | same |
| MENU | SHORT | cursor = (cursor + 1) mod n | same |
| MENU | LONG | §8.5 | §8.5 |
| MENU, EDIT, CONFIRM, NEWPASS, RESTART_PROMPT, RECOVERY | tick, `now - t_input >= 30000` | — (edit value and candidate dropped; RESTART_PROMPT counts as Later) | PAGE(origin) |
| EDIT(k, v) | SHORT | v = next(k, v) | same |
| EDIT(k, v) | LONG, v == current(k) | — | MENU (same cursor) |
| EDIT(USB_MODE, SERIAL) | LONG, `!settings_links_ok(next with usb_mode = SERIAL)` | — | NOTE(`CAN'T USE SERIAL`) → MENU |
| EDIT(CHANNEL, v) | LONG | `SET_CHANNEL(v)` | APPLYING(ok → TOAST(channel) → MENU) |
| EDIT(SCREEN, v) | LONG | `SET_SCREEN(v)` | APPLYING(ok → TOAST(screen) → MENU) |
| EDIT(USB_MODE or FRONTEND, v) | LONG | `SET_USB_MODE(v)` / `SET_FRONTEND(v)` | APPLYING(ok → *that setting* pending ? RESTART_PROMPT(0) : TOAST(`change cancelled`) → MENU). Only the edited setting counts, because the prompt (§7.7) describes it: setting USB back while a front-end change waits is `change cancelled`, and the header keeps its `R`. |
| CONFIRM(k, c) | SHORT | c ^= 1 | same |
| CONFIRM(k, 0) | LONG | — | MENU (same cursor) |
| CONFIRM(WIFI_OFF, 1) | LONG | `SET_AP(0)` | APPLYING(ok → TOAST(Wi-Fi off) → MENU) |
| CONFIRM(SERIAL_ONCE, 1) | LONG | `SERIAL_ONCE` | RESTARTING |
| CONFIRM(RESTART, 1) | LONG | `RESTART` | RESTARTING |
| NEWPASS(c) | SHORT | c ^= 1 | same |
| NEWPASS(0) | LONG | — | MENU |
| NEWPASS(1) | LONG | `SET_PASS(cand)` | APPLYING(ok → PAGE(QR), `t_input = now`) |
| RESTART_PROMPT(c) | SHORT | c ^= 1 | same |
| RESTART_PROMPT(0) | LONG | — | MENU |
| RESTART_PROMPT(1) | LONG | `RESTART` | RESTARTING |
| RESTART_PROMPT | `ui_set_model()`, the setting it is about (`edit_kind`) no longer pending | — | TOAST(`change cancelled`) → MENU (§7.7) |
| RECOVERY(c) | SHORT | c ^= 1 | same |
| RECOVERY(0) | LONG | `RECOVER_LINKS` | APPLYING(ok → NOTE(`LINKS ON`) → PAGE(WIFI); fail → NOTE(FAILED) → PAGE(origin)) |
| RECOVERY(1) | LONG | — | PAGE(origin) |
| APPLYING | `fx_done(ok)` | — | after_ok |
| APPLYING | `fx_done(!ok, err)` | — | NOTE(`FAILED`, err) → after_fail (MENU, or PAGE(origin) from RECOVERY) |
| NOTE | SHORT, TOO_SHORT or LONG of a press that began in it, or tick `now >= msg_until` | — | msg_next |
| RESTARTING | — | — (terminal; the firmware restarts) | — |

#### 8.5 Menu activation (LONG in MENU)

| Item | Guard | Effect | Next |
|---|---|---|---|
| New password | `ap_up` | `ui_wifi_gen_pass(cand, 12, rand32)` | NEWPASS(0) |
| New password | `!ap_up` | — | NOTE(`WI-FI IS OFF`) → MENU |
| Wi-Fi AP (`ap_enabled == 1`) | `!settings_links_ok(ap_enabled = 0)` | — | NOTE(`CAN'T TURN WI-FI OFF`, variant) → MENU |
| Wi-Fi AP (`ap_enabled == 1`) | rule allows | — | CONFIRM(WIFI_OFF, 0) |
| Wi-Fi AP (`ap_enabled == 0`) | — | `SET_AP(1)` | APPLYING(ok → TOAST(Wi-Fi on) → MENU) |
| Channel, Port mode, Front end, Screen off | — | — | EDIT(item, v = current) |
| Serial for flashing | — | — | CONFIRM(SERIAL_ONCE, 0) |
| Rescan | — | `RESCAN` | APPLYING(ok → TOAST(`rescanning`) → PAGE(RADIO)) |
| Restart | — | — | CONFIRM(RESTART, 0) |
| Back | — | — | PAGE(origin) |

#### 8.6 Firmware side of an effect

1. The UI task renders and flushes the frame *after* `ui_event()`, so the APPLYING, RESTARTING or NOTE screen is on the glass first.
2. Then it calls `ui_take_fx()` and runs the effect synchronously (§9).
3. Then it calls `ui_fx_done()`.
4. If the button is down afterwards, it calls `ui_btn_disarm()`.

#### 8.7 Hold labels (≤ 13 characters, shown after `let go: `)

| Context | Label |
|---|---|
| HOME, TRACKER | `screen off` |
| WI-FI, QR | `Wi-Fi setup` |
| USB | `USB setup` |
| RADIO | `radio setup` |
| NODE | `node menu` |
| Menu: New password | `new password` |
| Menu: Wi-Fi AP (on / off, forced) | `Wi-Fi off...` / `Wi-Fi on` |
| Menu: Channel | `edit channel` |
| Menu: Port mode | `edit USB port` |
| Menu: Serial for flashing | `serial...` |
| Menu: Front end | `edit radio` |
| Menu: Rescan | `rescan` |
| Menu: Restart | `restart...` |
| Menu: Screen off | `edit timeout` |
| Menu: Back | `back` |
| Edit, value unchanged | `keep` |
| Edit, value changed | `set ch 11`, `set serial`, `set network`, `set TEST IQ`, `set 5 min` |
| Confirm on Cancel | `cancel` |
| Confirm on the action | `Wi-Fi off`, `use password`, `to serial`, `restart` |
| Restart prompt | `later` / `restart` |
| Recovery | `links on` / `exit` |
| Note | `ok` |

#### 8.8 Invariants (tested on the host, §15.5)

| # | Invariant |
|---|---|
| I1 | **The default is safe.** In every state other than RECOVERY, a LONG with `taps == 0` never emits any of: `SET_AP(0)`, `SET_CHANNEL`, `SET_PASS`, `SET_USB_MODE`, `SET_FRONTEND`, `SET_SCREEN`, `RESTART`, `SERIAL_ONCE`. |
| I2 | A SHORT never emits an effect. |
| I3 | VLONG, then LONG, from every state except BOOT, APPLYING and RESTARTING, emits exactly `RECOVER_LINKS`. This is the blind-recovery guarantee. |
| I4 | Every state reaches PAGE(*) or OFF within 40 s of ticks with no input, except RESTARTING. |
| I5 | At most one effect is outstanding. |
| I6 | Every `SET_AP(0)` and `SET_USB_MODE(SERIAL)` emitted satisfies `settings_links_ok()` for the model at that moment. |
| I7 | **A release is consumed by the state its DOWN arrived in.** If that state is gone by the release (a note or toast timed out, BOOT ended, an effect finished, a model change closed a prompt or hid a page), the release changes nothing and emits nothing, unless it is VLONG and opens RECOVERY. |

### 9. Apply semantics

| Setting | Field | Applies | Firmware effect | UI confirmation | While waiting |
|---|---|---|---|---|---|
| Wi-Fi AP on | `ap_enabled = 1` | Live | `settings_update` → `net_ap_apply()` | none (only adds a link) | — |
| Wi-Fi AP off | `ap_enabled = 0` | Live | `settings_update` (link rule) → `rtltcp_server_kick(UI_LINK_WIFI)` → `net_ap_apply()` (`esp_wifi_stop`) | CONFIRM, or a refusal | — |
| Channel | `ap_channel` | Live (the AP restarts; phones rejoin by themselves) | `settings_update` → kick Wi-Fi client → `net_ap_apply()` (stop, set_config, start) | edit (needs a tap) | — |
| Password | `ap_pass` | Live (the AP restarts; phones need the new password) | as for channel | NEWPASS (default Cancel) | — |
| Screen timeout | `screen_off` | Live | `settings_update` | edit | — |
| USB port mode | `usb_mode` | Next restart | `settings_update` | edit, then RESTART_PROMPT (default Later) | `*` in menus, header `R`, USB row 7, NODE row 7 |
| Front end | `frontend` | Next restart | `settings_update` | as for USB port mode | as for USB port mode |
| Serial for flashing | NVS flag `usb_ser1` | One boot, now | `net_usb_request_serial_once()` → restart (§9.2) | CONFIRM | — |
| Restart | — | Now | restart (§9.2) | CONFIRM | — |
| Recovery: links on | `ap_enabled = 1`; on OTG boards `usb_mode = NETWORK`; `ap_channel = CONFIG_FOXNODE_AP_CHANNEL` if it is 0 or > 11 | AP live; USB at the next restart | `settings_update` (bypasses nothing) → `net_usb_cancel_serial_once()` → `net_ap_apply()`. No restart. | none (enables only) | `R` if USB was serial |

#### 9.1 Order for live AP changes

1. `settings_update()` validates and persists.
2. Kick the Wi-Fi client if the AP will stop or restart.
3. `net_ap_apply()`.
4. If step 3 fails, `settings_update()` writes the previous values back, `net_ap_apply()` runs again, and the effect reports `FAILED <err>`.

RAM, NVS and the radio therefore never disagree.

#### 9.2 Restart (RESTART, SERIAL_ONCE)

1. For SERIAL_ONCE, call `net_usb_request_serial_once()` first. If it fails, report FAILED.
2. The RESTARTING frame is already out. Wait 300 ms.
3. Wait until GPIO0 has read released for 300 ms in a row, for at most 10 s.
4. `net_usb_restart()`.

Gestures fire on release, so the button is normally already up.

#### 9.3 Walking away

- 30 s with no input in any menu, edit, confirmation, NEWPASS, RESTART_PROMPT or RECOVERY returns to the page it came from and applies nothing.
- Then the page dims at 30 s and turns off at the screen timeout.
- A note dismisses itself.

### 10. Safety rules

1. **One link rule for everyone.**
   - `settings_links_ok()` (§11.3) is called by `settings_update()`, which serves both the web and the device, and by the UI's guards.
   - A configuration with no network link now, or after the next boot, is refused: 409 on the web, a NOTE on the device.
   - Boards without OTG never show Wi-Fi off, and the API refuses `ap_enabled=0` there.
2. **Boot-time force.**
   - After `net_usb_start()`, `main.c` calls `net_ap_force_on(!usb.enabled)`, where `enabled` means the network device runs this boot.
   - The AP therefore comes up whenever USB is serial (the setting or the one-boot flag), the TinyUSB start failed, or the board has no OTG.
   - The force is never saved. WI-FI shows `on for this boot only`.
3. **The default is safe** (I1). Pocket analysis:
   - On HOME, and on TRACKER (which has no menu), a hold only turns the screen off.
   - The next press only wakes the screen.
   - A screen that turns off returns to HOME.
   - Every effect that removes a link, restarts, or changes a credential or a restart-class setting needs a tap and then a hold on its final screen. From HOME, the path also passes through at least two other holds (open the menu, open the edit or confirmation), with no gap over 30 s.
   - The only effects reachable by holds alone are screen off, Wi-Fi on and Recovery's *Links on*, and all of them only enable.
4. **Recovery.**
   - A release after 10-20 s opens Recovery from any state, including with the screen off or broken.
   - Its default only enables links.
   - Blind sequence (also in the README): *hold the button about 12 s, let go, then hold about 1 s and let go.*
5. **Stuck or pinned button.**
   - A press already down at start-up, or spanning a blocking effect, produces nothing.
   - A press held 20 s or more produces nothing.
   - Re-arming needs 500 ms released.
6. **No restart while the button is down** (§9.2).
7. **Serial for flashing** lasts one boot only (the existing `usb_ser1` flag). Wi-Fi is forced on for that boot.
8. **Headless.** With no panel, the state machine, the button and the API keep working (§2.6).
9. **Last resort.** BOOT held across reset enters ROM download mode, independent of this firmware.
10. **Password quality and exposure.**
    - **Bias.** `ui_wifi_gen_pass()` rejects 32-bit draws at or above `UINT32_MAX - UINT32_MAX % 31`, so there is no modulo bias.
    - **True randomness.** `esp_random()` is a true RNG only while RF is on, so the device and the API refuse *New password* while the AP is down.
    - **Shown in clear.** The password always appears on WI-FI, JOIN QR and HOME READY. Hiding it would protect nothing: physical access already allows a new password in five gestures.

### 11. Settings v7

#### 11.1 Layout

Move the types into a new portable header, `firmware/main/settings_types.h`, with no ESP includes. `settings.h` includes it.

```c
#define SETTINGS_VERSION 7u        // moved here from settings.c (was 6u)

typedef struct {
    uint32_t version;       // 0
    uint8_t frontend;       // 4   frontend_id_t (restart)
    uint8_t listen_mode;    // 5
    uint8_t profile;        // 6
    uint8_t afc;            // 7
    uint8_t invert;         // 8
    uint8_t noise;          // 9
    uint8_t iq_shift;       // 10
    uint8_t ap_channel;     // 11  (live)
    uint8_t lr_gain_step;   // 12
    uint8_t usb_mode;       // 13  usb_mode_t (restart)
    uint8_t ap_enabled;     // 14  v7: 1 = Wi-Fi AP on (live). Default 1. See settings_links_ok().
    uint8_t screen_off;     // 15  v7: OLED off after N x 10 s idle, 0 = never (live). Default 6 (60 s).
    uint32_t fixed_hz;      // 16
    int32_t follow_offset_hz; // 20
    int32_t ppm_trim;       // 24
    char ap_ssid[33];       // 28  empty: prefix + MAC suffix
    char ap_pass[65];       // 61  empty: open network (live)
} node_settings_t;          // sizeof 128, unchanged from v6
_Static_assert(offsetof(node_settings_t, ap_enabled) == 14, "v7 field in v6 padding");
_Static_assert(offsetof(node_settings_t, fixed_hz) == 16, "v6 layout");
_Static_assert(offsetof(node_settings_t, ap_pass) == 61, "v6 layout");
_Static_assert(sizeof(node_settings_t) == 128, "v6 blob size");
```

- The two new bytes sit in what was padding at offsets 14-15, so the blob length stays 128.
- `defaults()` sets `ap_enabled = 1` and `screen_off = 6`.

#### 11.2 Migration

Without a migration, the version bump would reset every user's password, channel and port mode. `bool settings_migrate(node_settings_t *s, size_t len, uint8_t default_channel)` lives in `settings_rules.c` (portable). `settings.c` passes `CONFIG_FOXNODE_AP_CHANNEL` as `default_channel`.

- `len != 128` → false (use defaults).
- `version == 6`:
  - Set `ap_enabled = 1` and `screen_off = 6`. This is explicit, because v6 padding is not guaranteed to be zero.
  - Set `version = 7`.
  - Do **not** write it back at boot. The next commit stores v7.
- `version == 7`:
  - Clamp `ap_enabled` to 0/1 (any other value becomes 1).
- Then, for version 6 and 7: an `ap_channel` outside 1-11 (0, or 12-13 saved by an older firmware) becomes `default_channel` (§7.5), so `settings_validate()` does not refuse every later change. Return true.
- Any other version → false.

`settings_init()` calls it in place of today's `len == sizeof && version == SETTINGS_VERSION` test. After loading, it copies the result into `s_boot`.

#### 11.3 Rules (`settings_rules.h`, portable)

```c
// next: the candidate; before: the saved values; otg: USB network device compiled in;
// usb_net_now: the network device runs this boot.
bool settings_links_ok(const node_settings_t *next, const node_settings_t *before,
                       bool otg, bool usb_net_now);
//   next_boot = next->ap_enabled || (otg && next->usb_mode == USB_MODE_NETWORK)
//   now       = next->ap_enabled || !before->ap_enabled || usb_net_now
//   return next_boot && now
settings_check_t settings_validate(const node_settings_t *next, const node_settings_t *before,
                              bool otg, bool usb_net_now);
//   SETTINGS_OK, SETTINGS_BAD_RANGE, SETTINGS_NO_LINK.
//   Ranges: ap_enabled 0/1; screen_off 0-255; ap_channel 1-11 (12-13: §7.5);
//   ap_ssid 0-32 chars and ap_pass empty or 8-63 chars, each terminated inside
//   its field and printable ASCII (0x20-0x7E) only; frontend 0-3; usb_mode 0/1.
uint32_t settings_pending_mask(const node_settings_t *cur, const node_settings_t *boot);
//   SETTINGS_PENDING_USB_MODE (1) | SETTINGS_PENDING_FRONTEND (2)
bool settings_migrate(node_settings_t *s, size_t len, uint8_t default_channel);
```

`settings_check_t` is a plain enum in `settings_rules.h` (not `esp_err_t`), so the file stays portable.

Printable ASCII is required because a WPA2 passphrase must be printable ASCII anyway (8-63 characters, IEEE 802.11i), and the device, the QR payload and the web page show both strings as they are. With the check in `settings_validate()`, no control character or non-ASCII byte can be stored from either side.

#### 11.4 New firmware API (`settings.h`)

```c
typedef void (*settings_edit_fn)(node_settings_t *s, void *ctx);
// Read-modify-write under the settings mutex: fn edits a copy; settings_validate() runs with the
// link state set below; NVS is written only if the copy differs. ESP_ERR_INVALID_ARG = range,
// ESP_ERR_INVALID_STATE = no link would remain. before/after may be NULL.
esp_err_t settings_update(settings_edit_fn fn, void *ctx, node_settings_t *before, node_settings_t *after);
void settings_set_link_state(bool otg, bool usb_net_now);   // main.c after net_usb_start()
void settings_boot(node_settings_t *out);                    // snapshot taken by settings_init()
uint32_t settings_pending_restart(void);                     // settings_pending_mask(cur, boot)
```

- `settings_put()` stays, but routes through `settings_update()` with a whole-struct copy.
- `h_config_post` switches to `settings_update()`, so the web and the device can no longer overwrite each other's fields.
- Until `settings_set_link_state()` is called, the state is `otg = false`, `usb_net_now = false`.

### 12. Module layout and build

#### 12.1 Portable files

No ESP-IDF or FreeRTOS headers, no `board.h` or `sdkconfig.h`. Compiled by the firmware *and* by `host/Makefile`.

| File | Contents |
|---|---|
| `firmware/main/settings_types.h` | §11.1 |
| `firmware/main/settings_rules.[ch]` | §11.2-11.3 |
| `firmware/main/ui_button.[ch]` | §4 (rewrite of the existing files) |
| `firmware/main/ui.[ch]` | §8 |
| `firmware/main/ui_view.[ch]` | `ui_view()`, the text of every screen, `ui_dump()`, `ui_batt_pct()` |
| `firmware/main/ui_raster.[ch]` | `ui_raster()`: fonts, inversion, bar cells, large line, QR via `qrcodegen` |
| `firmware/main/ui_fb.[ch]` | Existing. Change: `ui_fb_to_pbm(fb, out, cap, bool lit_white)`. `true` makes lit pixels PBM white (bit 0), so the image looks like the panel and the QR code has normal polarity; `false` is today's behaviour. |
| `firmware/main/ui_wifi.[ch]` | Existing payload builder and generator, plus `#define UI_WIFI_PASS_LEN 12` and `bool ui_wifi_pass_generated(const char *p)` (length 12, every character in the alphabet). |
| `firmware/main/fonts/font5x7.h`, `fonts/font9x15.h`, `fonts/COPYING` | §5.1 |
| `firmware/components/qrcodegen/` | Already vendored: Nayuki v1.8.0, MIT, `LICENSE` present, sha256s in its `CMakeLists.txt`. |

#### 12.2 ESP files

| File | Contents |
|---|---|
| `firmware/main/ui_task.[ch]` | `ui_start()`, `ui_set_ready()`, the loop (§12.4), the model build, effects (§9), API hooks (§14) |
| `firmware/main/oled.[ch]` | §2 |
| `firmware/main/battery.[ch]` | §3 |

#### 12.3 Board, Kconfig and CMake

**`board.h`**, defaults before the board blocks:
```c
#define BOARD_HAS_OLED 0
#define BOARD_HAS_BUTTON 0
#define BOARD_HAS_BATTERY 0
#define OLED_SDA -1
#define OLED_SCL -1
#define OLED_VEXT -1
#define OLED_VEXT_ON 0
#define OLED_FLIP 0
#define BUTTON_PIN -1
#define BAT_ADC_CHANNEL -1
#define BAT_EN_PIN -1
#define BAT_EN_ON 1
#define BAT_MULT_X1000 0
```

**W12 block** (each line a `#define`):
```c
BOARD_HAS_OLED 1
OLED_SDA 17
OLED_SCL 18
OLED_VEXT 45
OLED_VEXT_ON 0
OLED_FLIP 0
BOARD_HAS_BUTTON 1
BUTTON_PIN 0
BOARD_HAS_BATTERY 1
BAT_ADC_CHANNEL 0          // GPIO1 = ADC1_CH0
BAT_EN_PIN 2
BAT_EN_ON 1
BAT_MULT_X1000 4900
// Comment: GPIO21 = OLED CS, GPIO47 = OLED RST, GPIO6 = D/C/SA0: never drive them.
```

**Other boards:**

| Board | Facts | State |
|---|---|---|
| T-Beam v1.x | OLED 21/22 shared with the PMU at 0x34 (AXP2101 on v1.2, AXP192 on v1.0/1.1); middle button IO38 (external pull-up; GPIO34-39 have no internal pulls); battery from the PMU | enabled; v1.2 verified on hardware (upright, button works) |
| T3 v1.6 | OLED 21/22; BOOT (GPIO0) as the button; battery GPIO35 ADC1_CH7 x2 (12 dB attenuation) | enabled; not run on hardware |
| Heltec V2 | OLED SDA 4 / SCL 15, RST 16 (pulse needed); VEXT GPIO21 active low; button GPIO0; battery on ADC2, unusable with Wi-Fi | comment only |

**Gating.**
- The UI is gated by `board.h`, not by the Kconfig board choice, because the W12 sdkconfig still says `CONFIG_FOXNODE_BOARD_LILYGO_T3=y` and PlatformIO picks the board with `-DFOXNODE_BOARD_*`.
- Classic boards build unchanged.

**`Kconfig.projbuild`:**
- `FOXNODE_UI` (bool, default y): master switch; `board.h` decides.
- `FOXNODE_UI_TEST_API` (bool, default y): `POST /api/ui/press`.

**CMake.**
- `firmware/main/CMakeLists.txt`:
  - SRCS += `settings_rules.c ui_button.c ui.c ui_view.c ui_raster.c ui_fb.c ui_wifi.c ui_task.c oled.c battery.c`.
  - REQUIRES += `esp_driver_i2c esp_adc qrcodegen`.
- `foxcore` is unchanged.

**`host/Makefile`:**
- `UI_SRC := ../firmware/main/{settings_rules,ui_button,ui,ui_view,ui_raster,ui_fb,ui_wifi}.c ../firmware/components/qrcodegen/qrcodegen.c`, compiled with `-I../firmware/main -I../firmware/components/qrcodegen`.
- New targets: `test_ui_button` (the existing test, rewritten), `test_settings_rules`, `test_ui`, `test_ui_render`, `uisim`.
- `make test` runs them all.
- `make screens` writes `build/screens/*.pbm` for review.
- `make soak` runs the long monkey test.

#### 12.4 UI task loop (`ui_task.c`)

Startup:
1. `ui_start()` (from `app_main`, right after `settings_init()`):
   - configures GPIO0;
   - creates the task on core 0;
   - returns at once.
2. The task:
   - calls `ui_init()`, then `ui_set_identity(BOARD_NAME, esp_app_get_description()->version)` (§6.1);
   - brings up the panel (§2.1) and shows BOOT;
   - initialises the battery;
   - waits for `ui_set_ready()` before calling any status getter.

Every 10 ms:
1. `now = esp_timer_get_time() / 1000`.
2. `raw = gpio_get_level(0) == 0 || inject_level(now)`.
3. `ev = ui_btn_feed(&btn, raw, now)`; if an event came out, `ui_event()`.
4. Drain the API queue: classified events, home reset, press injections.
5. Every 500 ms after ready: build `ui_model_t` and call `ui_set_model()`.
6. Every 10 s: `battery_read()`.
7. `ui_tick()`.
8. Every 50 ms, or right after an event:
   1. `ui_view()`, then `ui_raster()` into `s_canon`.
   2. Copy `s_canon` and `s_screen` under `s_mu` for the API.
   3. If the panel is present:
      - when `ui_screen_on()` or `ui_dimmed()` changes, call `oled_power()` or `oled_contrast()`;
      - while the screen is on, build the panel frame by shifting each page right by `ui_shift()` px (columns shifted in from the left are dark), then `oled_flush()`.
   4. While the screen is off, render only at 1 Hz, for the API.
9. `ui_take_fx()` → run → `ui_fx_done()` → disarm if pressed (§8.6).

#### 12.5 `main.c` order

```c
logbuf_init();
ESP_ERROR_CHECK(settings_init());
ui_start();                                  // splash; failure only logged
settings_get(&cfg);
ESP_ERROR_CHECK(net_start(port, fe));        // AP starts only if cfg.ap_enabled
esp_err_t usb = net_usb_start();
net_usb_status_t us; net_usb_get_status(&us);
settings_set_link_state(us.compiled, us.enabled);
net_ap_force_on(!us.enabled);                // §10.2
ESP_ERROR_CHECK(engine_start());
ESP_ERROR_CHECK(rtltcp_server_start(port));
ESP_ERROR_CHECK(http_ui_start());
ui_set_ready();
```

The boot log prints `Wi-Fi off` instead of 192.168.4.1 while the AP is down.

### 13. Firmware changes outside the UI

#### 13.1 `net.c` / `net.h`

- **`net_start`:**
  - always: `esp_wifi_init`, then `esp_wifi_set_storage(WIFI_STORAGE_RAM)`, `esp_wifi_set_mode(WIFI_MODE_AP)`, `esp_wifi_set_config`;
  - `esp_wifi_start` (followed by `set_ps(NONE)` and `set_bandwidth(HT20)`) only when `ap_enabled`;
  - `esp_netif_init`, the default event loop and `mdns_init` stay unconditional, because `net_usb.c` needs them;
  - the DHCP no-router/no-DNS options are set once and survive stop/start;
  - `WIFI_EVENT_AP_STOP` resets `s_stations = 0`.
- **`esp_err_t net_ap_apply(void)`:**
  - Serialised by a mutex.
  - Desired state = `settings.ap_enabled || s_forced`.
  - Off and running: `esp_wifi_stop()`.
  - On and not running: `set_config` + `esp_wifi_start()`.
  - On and running with a different SSID, password or channel: `esp_wifi_stop()`, `esp_wifi_set_config()`, `esp_wifi_start()`.
  - Never `WIFI_MODE_NULL`.
  - Called from the UI task or from the deferred apply task, never from an event handler.
- **`void net_ap_force_on(bool on)`:** sets `s_forced`, then `net_ap_apply()`.
- **Status getters:** `bool net_ap_up(void)`, `bool net_ap_forced(void)`, `uint8_t net_ap_channel(void)`. `net_ssid()` keeps the configured SSID while the AP is down.
- **`esp_err_t net_new_password(char out[13])`:**
  - Returns `ESP_ERR_INVALID_STATE` while the AP is down.
  - Otherwise `battery_adc_lock()`, `ui_wifi_gen_pass(out, 12, esp_random)`, `battery_adc_unlock()`.
  - It is used by the web, and works without a UI.

#### 13.2 `net_usb.c` / `net_usb.h`

- `net_usb_status_t` gains `bool serial_once` (this boot took the one-boot flag) and `bool failed` (the setting was network but the start failed).
- `enabled` already means the network device runs this boot.

#### 13.3 `rtltcp_server.c` / `rtltcp_server.h`

- `rtltcp_stats_t` gains `uint8_t link` (0 none, 1 Wi-Fi, 2 USB). It comes from `getsockname()` on the accepted socket: a local address in 192.168.7.0/24 means USB, otherwise Wi-Fi.
- `void rtltcp_server_kick(uint8_t link)`: `shutdown(s_client, SHUT_RDWR)` if the current client is on that link. The single-client slot is then free at once, instead of waiting for keepalive.

#### 13.4 `http_ui.c`

New endpoints and fields (§14). `max_uri_handlers` goes from 14 to 20. Every new task is created with `xTaskCreatePinnedToCore(..., 0)`.

### 14. Web UI and API

Every endpoint answers only requests whose `Host` is one of the node's own names (192.168.4.1, 192.168.7.1, `sdrfox.local`), and every POST with an `Origin` from another site gets 403. That blocks DNS rebinding (a page reading the password from `/api/config`) and cross-site form posts. Clients that send no `Origin` (curl, the tools) are unaffected.

| Endpoint | Change |
|---|---|
| `GET /api/status` | Existing keys are unchanged. Adds:<br>• `"wifi":{"enabled","up","forced","channel","stations","default_pass"}`<br>• `"client_link":"wifi"\|"usb"\|null`<br>• `"battery":{"mv","pct","charging","calibrated"}`, or `null`<br>• `"pending_restart":["usb_mode","frontend"]`<br>• `"usb":{..., "net_running","serial_once","failed"}`<br>• `"ui":{"present","panel","screen_on","state"}` |
| `GET /api/config` | Adds:<br>• `ap_enabled`, `screen_off`<br>• `ap_pass`, in clear: anyone on the Wi-Fi already has it, a USB host has physical access, and the device shows it<br>• `caps:{usb_otg, ui, battery, ui_test_api}`<br>• `boot:{frontend, usb_mode}`<br>• `pending_restart`<br>• `via`: `"usb"` or `"wifi"`, the link this request came in on (the page warns before cutting its own Wi-Fi)<br>• `fe_choices`: the front ends this board offers; others are refused |
| `POST /api/config` | • Accepts `ap_enabled` (0/1) and `screen_off` (0-255).<br>• Uses `settings_update()`. Range errors return 400; no link left returns 409 `{"ok":false,"note":"no network link would remain"}`.<br>• If `ap_enabled`, `ap_channel`, `ap_ssid` or `ap_pass` changed, a one-shot task pinned to core 0 runs `rtltcp_server_kick(WIFI)` + `net_ap_apply()` 500 ms after the reply, so a browser on Wi-Fi gets its answer first.<br>• If that apply fails, the AP fields are put back and applied again (as on the device, §9.1).<br>• Reply: `{"ok":true,"live":["wifi"],"restart":["usb_mode"]}`; `restart` lists what still differs from this boot.<br>• SSID and password must be printable ASCII; a malformed %-escape is a 400.<br>• No automatic reboot.<br>• The page sends only the fields the user changed, so it never undoes a change made on the device. |
| `POST /api/wifi/new-password` (new) | `net_new_password()`, then `settings_update`, then the deferred AP apply (500 ms). Reply `{"ok":true,"ap_pass":"k7mqx3vd9tfa"}`. 409 while the AP is down. |
| `GET /api/ui` (new) | `{"present","panel":"ok\|absent\|lost","addr","i2c_errors","screen_on","dimmed","contrast","shift","state","page","origin","menu","cursor","items":[...],"edit":{"kind","value"},"hold":{"phase","ms"},"pending_restart":[...],"rows":[8 strings],"inv_rows":N,"inv_cells":[8 ints],"big":{"row","text","grouped"},"qr":{"payload","version","scale","x","y"}\|null,"frame":N}` |
| `GET /api/screen` (new) | The canonical (unshifted) frame. `Cache-Control: no-store`, plus headers `X-UI-State` and `X-Frame`.<br>• `fmt=pbm` (default): P4 128x64, lit = white, so it looks like the panel and the QR code decodes.<br>• `fmt=raw`: 1024 bytes in SSD1306 page order, bit 0 on top.<br>• `fmt=txt`: 64 lines of 128 `#`/`.`.<br>It is still updated at 1 Hz while the panel is off. |
| `POST /api/ui/press` (new, `FOXNODE_UI_TEST_API`) | • `ms=N` (10-25000): a virtual press, OR'ed with GPIO0 for N ms, through the real debouncer and classifier. Returns at once with `{"ok":true,"ends_in_ms":N}`; read `/api/ui` while the press runs or after it. A second injection while one is playing returns 409.<br>• `ev=short\|too_short\|long\|cancel\|vlong`: posts DOWN, then that event, straight into the state machine. Waits up to 300 ms for the UI task to handle it and render, then returns the `/api/ui` JSON.<br>• `ev=home`: `ui_test_home()` (PAGE(HOME), screen on, timers restarted, swallow cleared).<br>It grants nothing that `/api/config` does not already grant. |
| Without a UI | `/api/ui`, `/api/screen` and `/api/ui/press` return 404 `{"ok":false,"note":"no display"}`. |
| `/api/reboot`, `/api/usb-serial`, `/api/log` | Unchanged. |

**Page changes (`INDEX_HTML`).**
- **Split the "Node (reboot to apply)" form into two:**
  - **Wi-Fi (applies now):**
    - AP on/off, hidden without OTG, and disabled with a note while the USB port is serial.
    - Name.
    - Channel 1-11. 12-13 are refused (400): the IDF's default country `01` does not allow them (§7.5).
    - Name and password: printable ASCII only (400 otherwise).
    - The password shown in clear, with a **New random password** button and a "same on every node" warning when it is the default.
    - A `confirm()` when the browser itself is on 192.168.4.x and the change will disconnect it.
  - **Hardware (restart to apply):** front end and USB port.
- **Pending banner.** Whenever `pending_restart` is non-empty, whether the change came from the web or the device, show "Saved: USB port → serial. Restart to apply [Restart now]".
- **Link card:** battery; Wi-Fi on/off/forced with its channel; the client link taken from `client_link`.
- **Display card**, when `ui.present`:
  - A 128x64 canvas mirror of `/api/screen?fmt=raw` at 2 Hz while the card is open, drawn yellow over rows 0-15 and blue below.
  - The screen-timeout select.
  - With `caps.ui_test_api`: *Tap*, *Hold* and *Recovery* buttons posting `ms=150`, `ms=1500` and `ms=12000`.
- 409 notes are shown inline.

### 15. Test plan

#### 15.1 Classifier (`host/tests/test_ui_button.c`, rewritten)

A helper drives levels at 10 ms steps.

- **Boundaries:**

  | Held (ms) | Event |
  |---|---|
  | 490 | SHORT |
  | 500 | TOO_SHORT |
  | 790 | TOO_SHORT |
  | 800 | LONG |
  | 3990 | LONG |
  | 4000 | CANCEL |
  | 9990 | CANCEL |
  | 10000 | VLONG |
  | 19990 | VLONG |
  | 20000+ | nothing |

- Bounces of 5-20 ms on both edges are ignored. Edges are timed from the first stable sample.
- Every phase and `permille`/`secs_left` value is checked at its boundaries.
- Held at init: silent until released for 500 ms.
- A stuck press for 25 s: no event, then normal behaviour after 500 ms released.
- `ui_btn_disarm()` mid-press: no event.
- A 120 ms sampling gap mid-press still classifies by the edge timestamps.
- The existing `fb_primitives` test stays, with `lit_white = false`, plus one `lit_white = true` case.

#### 15.2 Settings rules (`test_settings_rules.c`)

- **`settings_links_ok`:** all 32 combinations of next.ap_enabled, next.usb_mode, before.ap_enabled, otg and usb_net_now.
- **`settings_validate`:** ranges: every channel 0-255 (only 1-11 pass); SSID lengths 0-33 and password lengths 0-64; every byte 1-255 at the start, middle and end of a full-length SSID and password (only 0x20-0x7E pass); a byte after the terminator does not count.
- **`settings_migrate`:** a v6 blob built from the real v6 layout, with the padding bytes at 14-15 set to 0x00 and to 0xA5, gives v7 with every v6 field equal, `ap_enabled = 1` and `screen_off = 6`. A v7 blob with `ap_enabled = 7` gives 1. v6 and v7 blobs with every channel 0-255: 1-11 stay, the rest become `default_channel`, and the result validates. Length 127/129 or version 5/8 gives false.
- **`settings_pending_mask`.**
- The static asserts compile on the host.

#### 15.3 Golden screens (`test_ui_render.c`)

- **Text goldens.**
  - Every mockup in §6-§7 is checked in as `host/tests/ui_golden/<name>.txt` in the §5.8 format, each with a named model fixture (`fixtures.h`).
  - Full-screen goldens:

    | Group | Goldens |
    |---|---|
    | Boot | `boot` |
    | HOME | `home_streaming`, `home_ready`, `home_nolink`, `home_noradio`, `home_testsig`, `home_lowbat` |
    | WI-FI | `wifi_default`, `wifi_generated`, `wifi_long`, `wifi_forced`, `wifi_off` |
    | JOIN QR | `qr_default`, `qr_generated` |
    | USB | `usb_net`, `usb_serial`, `usb_serial_once`, `usb_failed` |
    | RADIO, NODE | `radio_lr2021`, `radio_sx`, `node` |
    | TRACKER | `tracker_decoding`, `tracker_multi`, `tracker_overload`, `tracker_recording`, `tracker_paused`, `tracker_off` |
    | Menus | `menu_wifi`, `menu_wifi_apoff`, `menu_usb`, `menu_radio`, `menu_node` |
    | Edits | `edit_channel`, `edit_usb`, `edit_fe`, `edit_screen` |
    | Confirms and prompts | `confirm_wifi_off`, `newpass`, `confirm_serial`, `confirm_restart`, `restart_prompt`, `recovery` |
    | Notes and transients | `note_cant_wifi_off`, `applying`, `toast_wifi_off`, `restarting`, `restarting_serial` |

  - Row-1 overlays are checked as single-row goldens (`row1_*` on WI-FI, `tracker_hold` on TRACKER).
  - `test_ui_render --update` rewrites the goldens.
- **Raster goldens** (`.pbm`, `lit_white = false`): `home_streaming`, `wifi_generated` (the grouped large line, with the 4 px gaps checked at x = 41-44 and 81-84 for the centred 116 px line, which starts at x = 5), `qr_default`, and `menu_wifi` (an inverted row).
- **QR checks.**
  - The default payload encodes with `qrcodegen_getSize() == 29`, at ECC M after boost.
  - The generated payload is 41 B and also v3.
  - Module (i, j) is the 2x2 block at (3 + 2i, 2 + 2j), unlit when the module is dark. Every other pixel in x 0-64 is lit.
  - A 63-character password with every character escaped encodes, at v ≤ 9, scale 1, inside the field.
  - If `zbarimg` is installed, decode `build/screens/qr_*.pbm` (`lit_white = true`) and compare with the payload.
- **Fuzz.** Every state x 20 model variants:
  - 32-character SSID, 63-character password, open network;
  - `255.255.255.255` peer, counters at `UINT32_MAX`, 2400.0000 MHz, negative SNR;
  - no OTG, no battery, `chg`, battery 0%;
  - four with the TRACKER page: every number at its largest with no type name; overloaded with a serial that is not text and a type name longer than the row; values outside every enum; paused with no serial and no altitude.

  `page:tracker` is one of the states the fuzz must reach.

  For each:
  - every row is exactly 21 printable characters;
  - the large line sits at rows 2-6 and is at most 14 characters;
  - nothing inverted, large or QR appears where it should not;
  - every QR payload re-parses (with the escaping rules) to the same SSID and password.
- **TRACKER sweep.** Every combination of the decoder, upload, GPS and clock states (each with one value past its enum), with and without overload and a sonde, over the ends of every number (§6.8), through the same checks. In addition: rows 3 and 5-7 never contain a `~`, and only the overload row is inverted.

#### 15.4 Scenarios (`test_ui.c`)

Each scenario is a scripted list of `(event, dt)`:

- **Carousel:** order and wrapping with hidden pages (AP down: no QR; no OTG: no USB page and no Wi-Fi AP item). The serial-once boot starts on USB.
- **TRACKER** (§6.8):
  - With `has_tracker` the order is the seven pages, twice round; with no OTG and the AP down it is WI-FI, RADIO, NODE, TRACKER, HOME. Without it NODE wraps to HOME and no tap reaches the page.
  - A hold turns the screen off and emits nothing (row 1 said `let go: screen off`); the next press wakes on HOME and is used up. Hold after hold never opens a menu.
  - TOO_SHORT and CANCEL only set the event line; Recovery opens from the page and its exit returns to it.
  - Losing `has_tracker` while the page shows goes to HOME; a press held across that does nothing on HOME (I7).
  - The screen timeout turns it off and the page becomes HOME; a change of the tracker's numbers does not wake it.
  - Every text of rows 2-7 is checked value by value, with the boundaries of §5.6 and the largest values.
- **Screen off and wake:**
  - A hold on HOME turns the screen off.
  - The next press wakes it and is swallowed.
  - VLONG still opens Recovery from OFF.
- **Wi-Fi off:**
  - Allowed while the USB network device runs.
  - Refused (with the right note variant) with the saved mode serial, during a serial-once boot, and after a failed start.
  - On the confirmation, a hold with no tap emits nothing.
- **Wi-Fi on from off:** tap, hold, hold emits `SET_AP(1)`.
- **Channel:**
  - A hold with no tap does nothing.
  - Tap, hold gives `SET_CHANNEL(11)`.
  - From 3 (set from the web), the order is 3 → 6 → 11 → 1 → 3.
  - 12 and 13 are never offered: a model still saying 13 opens on it and keeps it on a hold, then taps go 1 → 6 → 11 → 1. For every saved value 0-255, taps only visit 1-11.
- **New password** (deterministic `rand32`):
  - The candidate is the expected string.
  - Cancel is the default.
  - Tap, hold gives `SET_PASS`, and `fx_done(ok)` goes to PAGE(QR).
  - Refused while the AP is down.
  - Each entry gives a fresh candidate.
- **Generator:** 10^7 symbols use only the alphabet, and each frequency is within 1% of 1/31. That is 5.8 standard deviations per symbol, so it holds for any seed of a fair generator; at 10^6 symbols it would be 1.8, and most seeds would fail. A `rand32` that returns values above the limit is redrawn.
- **USB mode to serial:** RESTART_PROMPT on Later, header `R`, value `serial*`. Setting it back gives `change cancelled` and clears pending. Refused while `ap_enabled == 0`.
- **Serial for flashing:** `SERIAL_ONCE` only after a tap.
- **Timeouts:**
  - Menu idle 30 s → PAGE(origin), with no effect.
  - QR at 60 s → WI-FI.
  - Dim at 30 s; off at `screen_off` x 10 s; never with 0.
  - Off returns the page to HOME.
  - An event wake lasts 15 s.
  - The shift steps every 60 s.
- **Failure:** `fx_done(false, "ESP_FAIL")` → FAILED note → MENU, with nothing left over.
- **Web change** (the model's settings change under an open EDIT): "now" updates; a hold on a value equal to the new current value returns without an effect.
- **Restart prompt set back from the web** (§7.7): the prompt closes with `change cancelled`, then MENU; a hold right after, or one held across it, restarts nothing. It stays for another setting, follows a front-end change to another pending value, and closes for USB set back while a front-end change waits. CONFIRM(RESTART) stays.
- **Held presses** (I7). Gestures here tick every 10 ms while held, as the firmware does, and check I7 on every release:
  - The reproduction: the `Wi-Fi is off.` toast, a press 1.0 s in held 1 s. The toast ends under it; row 1 keeps `let go: ok`; the release does not turn Wi-Fi on. A tap or a hold across the end of a 4 s note does not move the cursor or open New password; let go in time, it dismisses the note.
  - A hold or tap that starts on the BOOT splash does nothing on HOME after it (with a model, 1 s; without one, 5 s), and row 1 stays normal. A press during APPLYING, let go during the toast or after it, and one during RESTARTING whose restart fails into FAILED, do nothing.
  - 10-20 s from a note or the splash still opens Recovery after it.
  - A sweep: every gesture (150 ms to 12 s), started 10 ms, half its length and its length less 10 ms before the end of a toast, a note, BOOT, or an effect (then its toast). The release does what the screen would have done without it; on a LONG, row 1 shows `let go: ok` after a note and no `let go:` otherwise.
- **The clock wrap:** the scenarios and the search run a second time with `fx_start()` 20 s below 2^32 ms, so every timeline longer than 20 s (timeouts, the 31 s idle gesture, Recovery holds, held presses) crosses the uint32 millisecond wrap.

#### 15.5 Properties

- **BFS** over gesture sequences {SHORT, TOO_SHORT, LONG, CANCEL, VLONG, tick+31 s} to depth 8, with 6 model variants (default; AP down; usb_mode serial; no OTG; listen mode scan; decoding on the node, so the carousel has TRACKER). Assert I1-I7 (I7 where a note or toast times out under a CANCEL or VLONG hold, ticked every 1 s).
- **Monkey** (from the safety design):
  - 5000 seeded timelines of 10 simulated minutes for `make test`; 100k for `make soak`.
  - Raw levels go through the real classifier. Presses last 10 ms-25 s, gaps 10 ms-90 s.
  - Half the timelines have the TRACKER page; the report says on how many it was shown.
  - Assert I1-I7 and that 90 s with no input ends in PAGE or OFF. I7 is checked on every release whose state went under the press, and the count is reported.
  - Report the rate of timelines that reach any non-screen effect. The test fails if any `RESTART`, `SERIAL_ONCE`, `SET_PASS` or `SET_AP(0)` comes from a timeline whose presses were all ≥ 800 ms, since that is what a pocket squeeze looks like.

#### 15.6 `uisim` (`host/tests/test_ui_render.c`, built with `-DUI_UISIM`)

- An interactive host binary.
- Keys: `s` (tap), `l` (hold), `c` (cancel), `v` (recovery), `t N` (advance N ms), `m file.json` (load a saved `/api/status` into the model).
- It prints the dump, the attribute line and a `#`/`.` raster, and writes `frame.pbm`.

#### 15.7 Build matrix

```
pio run -e lilygo-t3 -e tbeam -e heltec-v2 -e meshnology-w12
```

All four must build without new warnings.

#### 15.8 On-hardware checks (W12, `tools/ui_probe.py`, stdlib only, base URL `http://192.168.7.1`)

1. **Bring-up.** `/api/ui` shows `panel == "ok"`, `addr == 0x3C` and `i2c_errors == 0` after 30 min. The boot log shows no I2C timeout.
2. **Orientation.** By eye: the yellow band is at the top, holding rows 0-1 (header and hint). If not, set `OLED_FLIP 1`.
3. **Walk.**
   - `ev=home`, then `ev=short` until the page is `home` again (6 taps; 7 with TRACKER): page names match the carousel.
   - Save `/api/screen?fmt=pbm` for each page.
   - Compare `/api/ui` `rows[0]` titles with the goldens.
4. **Hold feedback.** `ms=1500`, then poll `/api/ui` every 100 ms: the hold phase passes through BAR and then LONG, and row 1 matches the golden overlays.
5. **Core-1 isolation.**
   - Stream with `tools/rtltcp_probe.py` over USB for 10 min.
   - Meanwhile repeat `ms=2500` presses (20 Hz row-1 updates) and full page walks. `ui_probe.py isolation` taps until `/api/ui` says `home` again (8 taps at most), so the press lands on HOME with any number of pages.
   - `lr2021.losses` must not move, except by at most 1 per NVS commit, which the script counts.
6. **Live Wi-Fi.** While streaming over USB:
   - Wi-Fi off, then on, then a channel change, then a new password, all through `/api/ui/press`.
   - The USB stream must keep running with no reconnect.
   - A phone on Wi-Fi rejoins after a channel change.
   - `/api/status.wifi` tracks every step.
7. **Link rule.** With USB serial saved: Wi-Fi off is refused on the device (note) and on the web (409).
8. **Recovery.** `ms=12000` then `ev=long`: `ap_enabled = 1`, `usb_mode = 0`, AP up, no restart.
9. **QR.** Scan `qr_default` and `qr_generated` on the panel with an iPhone (Camera) and an Android phone (Camera or Lens), each joining. If scanning is unreliable across the seam, switch to v3 at 1x centred in the blue area (29 px at y = 25). That is one constant in `ui_raster.c`.
10. **Battery.** Compare with a multimeter at the cell: within ±50 mV. Unplugged at rest, the value must not read `chg`.
11. **Power.** With the screen off, contrast and sleep commands are sent once (a log counter). The off screen shows nothing.
12. **Pocket.** Ten minutes in a pocket with the screen-off default, then `/api/log` shows no `ui: apply` lines.
13. **Classic boards.** A T-Beam v1.2 boots with the UI: `/api/config` shows `caps.ui = true`, `caps.usb_otg = false`, and the walk is HOME, WI-FI, JOIN QR, RADIO, NODE (verified 2026-11-07). An SX127x board never shows TRACKER: its radio gives no IQ, so the decoder does not start. A Heltec V2 has no UI: `/api/ui` returns 404 and `caps.ui = false`.
14. **TRACKER** (a firmware that decodes on the node). The walk ends with `tracker`; its rows agree with `/api/tracker` and `/api/sondehub` within a second; `ev=long` on it gives state `off` and no `ui: apply` line in `/api/log`. Run on a W12 on 2026-12-02, reading the rows through `/api/ui` (nobody looked at the panel): TRACKER was the sixth tap from HOME; the rows were right with the tracker off, decoding one frequency with nothing heard, after a replayed Horus recording (`HORUSV1-124  Horus v1`, `12370 m       5 s ago`, 3 frames) and with two frequencies (`decoding      2 freqs`); `ev=long` gave state `off`. Not checked there: the upload row in a state other than off, the GPS row with a fix, the overload row, and `/api/log` after the hold. While a recording is decoded flat out the UI task does not get to run and `/api/ui/press` times out.

#### 15.9 Logging

Every effect logs one line to logbuf, for example `ui: apply ap_channel=11 (button)`. Web changes log `(web)`.

### 16. Left off the device on purpose

| Item | Reason |
|---|---|
| SSID editing, open network | Text entry with one button is impractical. The password is the node's only lock. Both stay in the web UI, and the device shows them. |
| Factory reset | Recovery covers every lockout. Full defaults would bring back the shared `sondefox`. |
| Wi-Fi "auto" (AP down while a USB host is present) | A self-switching link adds flapping and a policy task. Possible later. |
| Crash-loop safe mode | Separate feature. Possible later. |
| Listen mode, profile, gain, ppm, AFC, IQ scale, TX power, country, brightness | The client and the web own them. Dimming is automatic. |
| Tracker on/off, its frequencies and decoders, the upload, callsign and position, the GPS switch | Lists and text need the web page. TRACKER (§6.8) only shows their state. |
| Random password on first boot | It would break the documented `sondefox` quick start on screenless boards. The W12 flags the default instead, one tap from HOME. |
| Reverting web Wi-Fi changes when no client returns | The link rule already prevents lockout, and the new password is shown on the device and in the reply. |