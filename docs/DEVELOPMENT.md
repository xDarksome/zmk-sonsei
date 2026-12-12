# Development notes

What we learned while porting ZMK to the Sonsei, on the hardware.

## Pins on the main chip

From `src/common.h` in Dygma's Sonsei firmware (hardware v1.0):

| Signal | Pin |
|---|---|
| SPI1 MISO, MOSI, clock, chip select (keyscanner) | P0.17, P0.15, P0.13, P0.19 |
| Keyscanner reset, low to reset | P0.20 |
| I2C SCL, SDA | P0.21, P0.22 |
| Boot input (reset pin) | P0.18 |
| Status LEDs, green and red | P0.30, P0.29 |
| Slide switch: Bluetooth (contacts 1–3), USB (contacts 2–4) | P0.27, P0.28 (active low, pull-ups) |

## Keyscanner protocol (drivers/kscan/kscan_sonsei.c)

- **SPI:** mode 1, at 4 MHz. The keyscanner is the master; the main chip is the slave on SPIS1.
- **Link layer:** each transfer carries one message `{len, type, data}`, and the slave's answer goes out in the next transfer.
  - Master messages: `SEND_START` (0x01), `RECV_START` (0x02), `DATA` (0x03).
  - Slave results: `OK`, `ERR`, `READY`, `DATA_READY`.
  - While the slave isn't armed, it clocks out 0xFF, which the keyscanner reads as "busy".
- **The link layer must run in the SPIS interrupt and re-arm at once.** Re-arming from a thread was too slow. The keyscanner then retransmitted, and a stale key report made a key stick.
- **Packets:** 32 bytes: `{command, device, size:7 | has_more:1, crc8}` plus 28 data bytes. The CRC-8 uses polynomial 0x07, initial value 0, over the header (CRC byte zeroed) and the data. The main chip is device 5; the keyscanner is device 1.
- **Handshake:** the main chip sends `IS_ALIVE` until it gets `CONNECTED`, then echoes `CONNECTED`. It then sends `CONFIGURATION` (requesting the keyscanner's), `HOST_CONNECTION {1, 0, 0, 0}`, `BATTERY_SAVING 0` and the LED setup. An `IS_ALIVE` on a connected link means the keyscanner restarted.
- **Keys:** `HAS_KEYS` carries 5 little-endian uint16 row bitmaps. The 56 keys are the 5×12 matrix in row-major order; row 4, columns 4–7 don't exist.
- **LEDs:** sent in this order:
  1. `PALETTE_COLORS`: 16 RGB colours in pieces of 6, 6 and 4.
  2. `LAYER_KEYMAP_COLORS` for layers 0–9: palette entries, two LEDs to a byte, low nibble first, 2 packets per layer. The keyscanner treats its LED setup as complete once layer 9 arrives.
  3. `BRIGHTNESS`.
  4. `MODE_LED`, with the layer mode (`LedModeSerializable_Layer`, id CRC-32 0x244792f5).

  The keyscanner asks again with `RETRY_LAYERS` or `MODE_LED`. Each layer change resends `MODE_LED`.
- **Battery:** the keyscanner sends `BATTERY_LEVEL` (percent) and `BATTERY_STATUS` on its own. Its first reports after connecting read about 1%, so they're ignored for 3 s.

## Dygma's bootloader

- **Identity:** USB `35ef:0030`, device id `DYSO`, bootloader 2.1.0.
- **Layout:** program start `0x27000`, seal at `0xFD000`. Program space is `0xF4000` from `0x1000`, so the bootloader starts at `0xF5000`. Erase alignment is 4 KB.
- **Serial commands:** ASCII, with 8-digit hex arguments; each is answered with `A`:
  - `I#`: a 48-byte info block.
  - `S<size>#` followed by the 32-byte seal.
  - `E<addr>,<size>#`: erase.
  - `U<size>#` followed by up to 4096 bytes: upload a chunk.
  - `W<addr>,<size>#`: write the chunk.
  - `F#`: finish and start the application.
- **Seal:** eight little-endian words: version 2, size 32, CRC-32 of the seal, device `DYSO`, program start, program size, program CRC-32, version. `scripts/seal.py` reproduces Dygma's 1.2.0 image byte for byte.
- **Bootloader request:** the 1200-baud touch writes `{1, 16, crc32, 1}` to the bootloader settings page at `0xFF000`, then restarts.

## Dygma's firmware (for going back)

- **Into its bootloader:** `upgrade.start`, then a press of the key at row 0, column 0, then `upgrade.neuron`. A Superkey on that key swallows the press, so `flash.py` maps it to Esc first, as Bazecor does.
- **Settings get erased** on the way into its bootloader. The custom keymap reads all 65535, `keymap.onlyCustom` reads 255 and the palette is black, so the keys look dead. `flash.py defaults` restores the built-in keymap and a palette.

## Things that don't work

- **`bt_disable()`.** In SYS_INIT it hangs start-up. Later, it makes flash writes (the bootloader request, settings) fail with `-ECANCELED`, because the flash driver schedules writes around the radio. So Bluetooth stays on in the USB switch position.
- **Output at boot.** For about 0.25 s at boot in the USB position, ZMK may send to a Bluetooth host that reconnects before USB is ready.

## Testing loop

1. Build in CI (the `dev` release), or locally.
2. `flash.py bootloader` (the 1200-baud touch), then `flash.py flash`.
3. The logging build adds a second serial port with ZMK's log. The driver prints link statistics every 10 s and key events at debug level.
