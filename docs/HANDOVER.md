# Handover: developing zmk-sonsei on a computer with the keyboard attached

This note is for a Claude Code session running on the computer the Sonsei is plugged into. Read `README.md` first for the plan and the flash layout.

## Where things stand

Step 1 is done and builds in CI, but nothing has run on the keyboard yet.

- ZMK is linked at `0x27000`, inside Dygma's application region. ZMK uses `0x27000`–`0xF0000` (code up to `0xE0000`, settings after it). The MBR and S140 SoftDevice below it, and Dygma's settings pages, bootloader, seal (`0xFD000`) and MBR parameter page above it, are never written.
- Keys are a 5×12 mock and the keymap is all `&none`. USB HID and Bluetooth should come up.
- The way back is a 1200-baud touch on ZMK's USB serial port (`src/sonsei_bootloader.c`). It writes the bootloader request record to `0xFF000` and restarts into Dygma's bootloader:

  | Word | Value |
  |---|---|
  | version | 1 |
  | size | 16 |
  | CRC-32 (IEEE) | computed with this word set to 0 |
  | update_requested | 1 |

- `scripts/seal.py` builds `Wireless_neuron.bin`. Re-sealing the program from Dygma's official 1.2.0 image reproduces that image byte for byte.

Standing rule from the owner: commit directly to `main`, no pull requests. This repository uses SHA-256 object IDs, and the CI checkout step is written for that.

## First, by hand, before any automation

1. Download the latest CI artifact (`sonsei-zmk-<sha>`), unzip it, and flash it with Bazecor's custom firmware option.
2. Check that ZMK enumerates over USB (`lsusb`: ZMK's default ID is `1d50:615e`) and shows up as a Bluetooth device.
3. Run the 1200-baud touch: `stty -F /dev/ttyACM<n> 1200` on Linux, or `stty -f /dev/cu.usbmodem<…> 1200` on macOS. Bazecor should then see "Dygma Sonsei (bootloader)", USB `35ef:0030` (normal firmware is `35ef:0031`), and be able to flash Dygma's 1.2.0 back.

Do not automate anything until step 3 has worked once. There is no confirmed hardware way into the bootloader yet. If an image crashes before USB starts, recovery may need Dygma support or an SWD probe.

## The test loop to build

1. **Build:** build locally with the same commands as `.github/workflows/build.yml` (ZMK pinned in `config/west.yml`; Docker image `zmkfirmware/zmk-dev-arm` at the digest in the workflow), then seal with `scripts/seal.py`.
2. **Enter the bootloader:** run the 1200-baud touch.
3. **Flash:** write a small command-line flasher, ported from Bazecor's Sonsei flasher (`src/api/flash/sonseiFlasher/Sonsei-flasher.ts` in xDarksome/Bazecor). It talks to the bootloader's serial port in ASCII commands:

   | Command | Meaning |
   |---|---|
   | `I#` | device info |
   | `S<size>#` + seal bytes | send the seal (the first 32 bytes of the sealed file) |
   | `E<addr>#` or `E<addr>,<size>#` | erase |
   | `U<size>#` + data | upload a chunk of up to 4096 bytes into the bootloader's buffer |
   | `W<addr>,<size>#` | write the buffer to flash |
   | `C<addr>,<size>,<crc>#` | CRC check |
   | `F#` | finish |
   | `S#` | start the application |

   Numbers are 8-digit hex. Check the exact order and the expected answers in that file.
4. **Check:** confirm with `lsusb` that the keyboard came back. Read ZMK's logs through the `zmk-usb-logging` snippet. Watch keys reaching the host with `evtest` (Linux) or `hid-recorder`. Check Bluetooth with `bluetoothctl`.
5. **Ask the owner** to press specific keys, move the slide switch, or look at the LEDs.

Add a watchdog and restart-on-crash to test builds, so a bad image restarts instead of hanging with USB down.

## Next steps

- **Step 2, key scanning:** the main chip is the SPI slave. SPI1 is MISO P0.17, MOSI P0.15, clock P0.13, chip select P0.19. The keyscanner's reset (nRST) is P0.20, high to run (the stock firmware releases it as an input with no pull). Packets are 32 bytes: a 4-byte header (command, device, size:7 + has_more:1, CRC) and 28 data bytes. Commands include IS_ALIVE, HAS_KEYS=10, BRIGHTNESS=20, BATTERY_LEVEL=40 and CONFIGURATION=51. Write the driver from the protocol description in Dygmalab/DefyCommunications (`src/device/neuron/sonsei/`), not by copying it: that code is GPL-3.0 and this module is MIT.
- **Slide switch:** contacts 1–3 on P0.27 (Bluetooth) and 2–4 on P0.28 (USB), active low with pull-ups. Dygma's firmware reads it only at start-up. The plan is a small module that calls `zmk_endpoint_set_preferred_transport()` whenever it moves. It isn't known whether one position also cuts battery power.
- **Later:** LEDs (step 3), battery (step 4), the owner's keymap (step 5).

## Related repositories

- xDarksome/NeuronWireless_sonsei: Dygma's Sonsei firmware (fork), with pins in `src/common.h` and the flash layout in `build/init/device/nRF52840_QFAA/flash.ld`.
- xDarksome/Bazecor: the owner's Bazecor fork, which builds an AppImage on every push.
- borovaka/zmk-defy-wireless: the ZMK port for the Defy wireless (MIT). It was the reference for the board files and the bootloader request.

## Hardware findings (first sessions on the keyboard)

- **The round trip works.** Bazecor's custom firmware option, given the `dev` release's `Wireless_neuron.bin` and Dygma's 1.2.0 `keyscanner.bin`, installs ZMK. ZMK then enumerates as `1d50:615e` "Sonsei ZMK" and advertises over Bluetooth. `scripts/flash.py bootloader` (the 1200-baud touch) reaches Dygma's bootloader, and `flash.py flash` writes Dygma's 1.2.0 back.
- **Dygma's bootloader:** USB `35ef:0030`, device id `DYSO`, bootloader version 2.1.0, program start `0x27000`, seal at `0xFD000`. Program space is `0xF4000` from `0x1000`, so the bootloader starts at `0xF5000`. Erase alignment is 4 KB. It takes `fw_version` from the seal.
- **From Dygma's firmware into the bootloader:**
  - Sequence: `upgrade.start`, then a press of the key at row 0, column 0, then `upgrade.neuron`. `flash.py` first maps that key to Esc, as Bazecor does, because a Superkey there swallows the press. Click another window before pressing it, or the Esc reaches the terminal.
  - Settings get erased: `rebootBootloader()` erases the Neuron's EEPROM settings. Afterwards the custom keymap is all 65535 with `keymap.onlyCustom` reading 255, and the palette is all black, so the keys look dead and the LEDs dark. The keyscanner is fine.
  - The fix is to write settings over Focus: `keymap.onlyCustom 0` brings back the built-in keymap, then write a palette. Bazecor does this by restoring its backup after an update.
- **Keymap sizes:** Dygma's 1.2.0 has 10 layers (600 custom keymap values, 560 colormap values). The owner's 1.0.2-alpha backup has 16 layers (960 values), so it can't be written back as is.
- **Unexplained:** one Bazecor keyscanner flash dropped off USB at chunk 15/40; a retry went through.
- **Keyboard state after these sessions:** Dygma 1.2.0 on both chips, with the built-in keymap, the owner's palette and an all-white colormap. The backup is at `~/zmk-sonsei-artifacts/backup-dygma-20261212-1443.json` on the owner's Mac.

## Step 2 on hardware (c26fb73)

- All 56 keys report correctly. The physical layout is the 5×12 matrix in row-major order; r4 c4–c7 don't exist.
- Fast rolling typing gives no stuck, repeated or missing keys, and the link statistics show 0 errors, drops or bad packets.
- **The link layer must run in the SPIS interrupt.** A first version re-armed SPIS from a thread. Transfers then found the slave unarmed and read 0xFF ("busy"), so the keyscanner retransmitted, and a stale "key down" made J stick.
- **The keyscanner connects about 0.2 s after boot** and sends battery level/status (40/41) regularly. It keeps asking for MODE_LED (21) until it gets LED settings, so the LEDs stay dark for now. Step 3 is to answer with brightness, palette, layer colours and the LED mode.
- The logging build's console is the second ZMK serial port. The 1200-baud touch in flash.py hits every ZMK port.

## Step 3 on hardware (044aa9f)

- All key LEDs light in the base layer's colour (white) and switch to the Fn layer's colour (blue) while Fn is held.
- The driver sends 31 packets at connection: CONNECTED, CONFIGURATION, HOST_CONNECTION, 3 palette, 20 colour-map, BRIGHTNESS and MODE_LED. After that it sends one MODE_LED per layer change. The link stays clean.
- Colours and brightness come from devicetree (`led-palette`, `led-layer-colors`, `led-brightness` on the kscan node). Every LED of a layer uses one palette entry; the LED order isn't mapped yet.

## Step 4 on hardware (0963821)

- **Slide switch:** the order is USB | off | Bluetooth, and off cuts power even with the cable in. So every move between USB and Bluetooth restarts the keyboard, and the position at start decides. ZMK's preferred output follows it (applied at 0.3 s and 2.5 s). Bluetooth stays on in the USB position, so a paired host may stay connected without getting reports.
- **Don't call `bt_disable()`.**
  - In SYS_INIT it hung start-up: no USB, the LEDs flash red.
  - With Bluetooth off, flash writes fail with -ECANCELED, because the driver schedules them around the radio. That covers the bootloader request and settings.
- **Battery:** the keyscanner's first reports after connecting read about 1%, so levels are ignored for 3 s. Then the level reaches macOS over Bluetooth.
- **Bootloader entry:** the 1200-baud touch works from both positions (1–20 s); flash.py waits up to 45 s.
- **Bluetooth typing** works with the Mac paired as profile 0.
- **On battery:** the keyboard keeps running when unplugged in the Bluetooth position.

## Step 5: the owner's layout (320163b, plain build on the keyboard)

- **Source:** the Dygma backup (Focus), decoded. Keycodes:
  - Modifier flags 256/512/1024/2048/4096 (Ctrl/Alt/AltGr/Shift/Gui) on top of the HID code.
  - Layer keys: LockLayer 17408+n, ShiftToLayer 17450+n, MoveToLayer 17492+n.
  - Superkeys 53980+i, macros 53852+i, mouse keys 0x50xx.
  - Battery key 54108, Bluetooth pairing key 54109.
  - Macro steps: 5 = tap {flags, key}, 6/7/8 = keycode down/up/tap.
- **Simplified port:**
  - Dygma's Gui/Ctrl letter layers became holds that keep the modifier down, with small layers for the mode-switching macros; the Alt layer became Enter-hold Alt.
  - Mode layers (MOUSE, MOUSE2, INSERT, GAME) sit below the held layers.
- **Hold-taps:** all hold-preferred, without require-prior-idle, to match the superkeys.
  - With balanced, releasing the thumb first gave the unmodified key.
  - With require-prior-idle, rolling into the SYM thumb typed "doesnst".
  - Modifiers use hold-while-undecided.
- **LEDs:** off, as in the Dygma setup, except LED 52 red on GAME (`led-overrides`).
- **Known:** in the USB switch position, ZMK can send to a quickly reconnecting Bluetooth host for about 0.25 s at boot, until USB is ready.
