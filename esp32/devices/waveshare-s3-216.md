<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Waveshare ESP32-S3-Touch-AMOLED-2.16

This profile runs Muse's avatar, touch settings, push-to-talk, images, BLE
setup, Wi-Fi and home-network tunnel on the **Waveshare ESP32-S3-Touch-AMOLED-2.16**.
It is not a profile for the 1.75 or 1.75C (`s3n`, `s3`), which are round and
use different pins.

Sources: [Waveshare wiki](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-2.16),
[vendor repo](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-2.16)
(clone it, don't read it on the web) and
[schematic](https://files.waveshare.com/wiki/ESP32-S3-Touch-AMOLED-2.16/ESP32-S3-Touch-AMOLED-2.16-Schematic.pdf).
Display, touch and codec come from Waveshare's BSP,
`waveshare/esp32_s3_touch_amoled_2_16` 2.0.1 from the ESP Component Registry,
which pulls in `waveshare/esp_lcd_touch_cst9217`.

## Hardware

| | |
|---|---|
| Chip | ESP32-S3 (QFN56, rev v0.2), 240 MHz, native USB Serial/JTAG |
| Memory | 16 MB quad flash, 8 MB octal PSRAM |
| Display | 2.16" 480×480 CO5300 AMOLED over QSPI: CS 12, SCLK 38, D0–D3 on 4–7, RST 39 |
| Touch | CST9220 (it answers the CST9217 driver and reports chip type 0x9220): INT 11, RST 40 |
| I2C bus (shared) | SCL 14, SDA 15: touch, codecs, AXP2101, PCF85063, QMI8658 |
| Audio | ES8311 speaker codec and ES7210 dual mic ADC. I2S MCLK 42, BCLK 9, LRCK 45, speaker data 8, mic data 10, amp enable 46 |
| Power | AXP2101. DCDC1 is VCC3V3 and ALDO1 is the codecs' A3V3; the schematic leaves the other rails unconnected. Its IRQ line is not wired to the ESP32 |
| Other, not used by Muse | PCF85063 RTC (INT 13), QMI8658 IMU (INT1 17, INT2 21), TF slot on SPI (CMD 1, CLK 2, D0 3, CS 41) |

## Build and flash

```sh
tools/muse/board.sh build s3-216        # -> build-muse-waveshare-s3-216/muse-gadget.bin
tools/muse/board.sh flash s3-216        # finds the port by its USB serial number (the chip's MAC)
```

For pairing, set `CONFIG_GADGET_SDK_TOKEN="<MUSE_SDK_TOKEN>"` in the selected
build directory's `sdkconfig` (see `../AGENTS.md`). The build uses
`devices/sdkconfig.muse` and `devices/sdkconfig.muse-waveshare-s3-216` with
the 16 MB `partitions_muse.csv` and 4 MiB OTA slots. The console and flashing
both go through the chip's own
USB port (`/dev/ttyACM*` on Linux, `/dev/cu.usbmodem*` on macOS). Reflashing
the Muse layout keeps pairing and Wi-Fi settings in NVS. If the device runs
another firmware, check its partition table before flashing. Muse reads NVS
at `0x11000`, which may be blank on a board using a different layout.

This profile enables `CONFIG_MUSE_CJK_FONT` for GNU Unifont's 16 px CJK reply
captions (about 1.2 MB of extra flash) and `CONFIG_MUSE_REALTIME_VOICE` for
tap-to-call. In an existing build, enable both in that build's `sdkconfig`
or start with a fresh build directory. Generated settings override later
overlay changes.

### Optional Fish Audio TTS (local development)

Load `devices/sdkconfig.muse-fish-tts` **after** the board overlay, in a separate
build directory. It enables `CONFIG_MUSE_FISH_TTS` for voice-note replies and
moves the SDK's avatar/audio static buffers and TLS allocations to PSRAM.
Realtime calls keep their own Muse audio stream.

```sh
idf.py -B build-muse-waveshare-s3-216-fish-realtime -DIDF_TARGET=esp32s3 \
  -DSDKCONFIG=build-muse-waveshare-s3-216-fish-realtime/sdkconfig \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-waveshare-s3-216;devices/sdkconfig.muse-fish-tts" build
```

To flash this build, use its generated write arguments and the USB port you
identified as this board. Run the command from `esp32/` after activating ESP-IDF.

```sh
cd build-muse-waveshare-s3-216-fish-realtime
python -m esptool --chip esp32s3 -p PORT -b 460800 --before default-reset \
  --after hard-reset write-flash @flash_args
```

After an explicitly approved flash of that profile, provision a private key
file **outside the repository** (mode `0600`), without rebuilding:

```sh
python tools/muse/fish_key.py --port PORT
```

The default file is `~/.local/share/muse-gadget/fish-tts/api-key`; `--key-file`
selects another private file and `--clear` removes only the Fish key. Do not
run provisioning against older firmware without Fish support. The key lives
in its own `fish_tts/key` NVS entry, never in source, sdkconfig or firmware.
NVS and PSRAM are not encrypted on the current development board; keep device
and backups private.

Hold KEY3 to record, release to send. Finished voice-note replies are sent to
Fish Audio over certificate-verified HTTPS, using only `s2.1-pro-free` and
蓝色大肥鱼 (`fe50cdf3040449298470d58ff0991e1d`). This discloses reply text to Fish;
it does not send the microphone recording to Fish. Output is 32 kHz/64 kbps
mono MP3, decoded/resampled through the SDK's existing 16 kHz speaker path.
Typed console turns remain text-only; the existing speaker volume still applies.

Speech uses up to 32 KiB of kept text per message, at most eight messages,
split at UTF-8/sentence boundaries into requests of at most 600 bytes.
HTTPS runs on a PSRAM-stack worker; playback buffers rather than dropping
MP3 frames, with a two-second initial/rebuffer target. KEY3 cancellation
invalidates the old audio generation while HTTPS closes in the background.
An API/decode failure keeps captions and ends with `VOICE UNAVAILABLE - TEXT ONLY`;
there is no paid-model fallback or automatic request retry.
Compilation and host playback checks do not prove the board's HTTPS heap
headroom, audible output or long-run stability; those require an authorized
flash and hardware acceptance.

The board ships with Waveshare's factory demo. Back up the flash before the
first Muse flash; the whole 16 MB takes about two minutes:

```sh
BK=~/.local/share/muse-gadgets/backups && install -d -m 700 "$BK"   # flash backups: 0600 in a 0700 directory
(umask 077; python -m esptool --chip esp32s3 -p PORT -b 921600 read-flash 0 0x1000000 "$BK/waveshare-2.16-factory.bin")
```

To go back, `python -m esptool --chip esp32s3 -p PORT write-flash 0 "$BK/waveshare-2.16-factory.bin"`.
The factory partition table is a different layout (factory app at `0x20000`,
`ota_0` at `0x620000`, two 3 MB data partitions after it), so restore the
whole image, not just the app.

## Controls and limits

The three buttons are on the top edge. Seen from the front they are BOOT, PWR
and KEY3 from left to right; the label on the back lists them the other way
round (`+/KEY`, `PWR`, `BOOT/-`). The mic icon sits under KEY3 and the power
icon under BOOT.

- **KEY3 (GPIO18, active low):** once the Muse voice session is ready, tap to
  start or end a live call. Hold and release to send a voice note. KEY3 also
  confirms pairing and wakes the board.
- **PWR:** wired only to the AXP2101. The port latches its key edges over I2C
  and treats them as talk too. While the firmware runs, holding PWR never
  powers the board off: the port turns off the PMU's power-off hold while PWR
  is down, so a talk can run its full length. If the firmware has stopped, a
  10 s hold still cuts the power, unless it stopped during a PWR talk: then
  only removing power turns it off. Otherwise hold BOOT to power off. Because
  its IRQ isn't wired to the ESP32, PWR can't wake the chip from light sleep: a
  quick press while the screen is off is ignored, so use KEY3 to wake it.
  Holding KEY3 and PWR together keeps one turn going until both are released.
- **BOOT (GPIO0):** the aux button.
- Voice-note replies are text captions by default. The opt-in Fish TTS
  overlay also speaks those replies.
- The IMU, RTC and TF card are not integrated.
- Touch is single-point only (LVGL gesture recognition is off).

## Notes for maintainers

- The vendor's `bsp/display.h` uses `esp_err_t` without including `esp_err.h`;
  `board_waveshare_s3_216.c` includes it first.
- The BSP's own `bsp_display_start()` draws from PSRAM, which needs a fresh
  46 KB internal DMA buffer per flush and fails once Wi-Fi and BLE are up. The
  board file starts the display itself and draws in bands through two fixed
  internal buffers (`muse_lcd_bands.c`), as the 1.75C does.
- Touch is mapped as the BSP's own `bsp_display_start()` maps it at rotation 0
  (`swap_xy` and `mirror_y`).
- The CO5300 needs even-aligned update windows. Brightness is the panel's
  command `0x51`; sleep is plain `SLPIN`/`SLPOUT` (`0x10`/`0x11`), because the
  driver's own sleep enters deep standby and its wake pulses the reset line,
  and panel (GPIO39) and touch (GPIO40) resets are separate lines here.
- Internal RAM is the tightest resource: free internal memory dipped to about
  6 KB while Wi-Fi joined after boot and settles at 14–35 KB with the tunnel
  up. Measure before adding anything that allocates internally (a second TLS
  session, big buffers).

## Hardware verification

Checked on a real board, USB powered, with no battery attached:

- Boots as `Waveshare ESP32-S3-Touch-AMOLED-2.16` with 8 MB PSRAM, no panics or
  reset loops over 10-minute runs.
- The panel draws the 480×480 UI and avatar; the touch controller is detected.
- ES8311 and ES7210 come up and pass the audio self-test; the speaker plays the
  built-in test sound.
- BLE pairing, Wi-Fi, the control session and the home-network tunnel work.
- KEY3 push-to-talk sends a voice note and Muse's text reply shows as captions.
- Muse sends a picture to the screen.
