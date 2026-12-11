# zmk-sonsei

ZMK firmware for the Dygma Sonsei wireless keyboard. Work in progress: the build starts ZMK with USB and Bluetooth, but no keys work yet.

This project is not affiliated with or endorsed by Dygma.

## Approach

The Sonsei has two chips:

- **Main chip:** an nRF52840 with USB and Bluetooth. ZMK runs here.
- **Keyscanner:** a second chip that scans the keys and drives the LEDs. It keeps Dygma's firmware and talks to the main chip over SPI, with the main chip as the SPI slave.

ZMK is linked at `0x27000`, the address Dygma's application uses. The MBR, Nordic's S140 SoftDevice and Dygma's bootloader stay in place, unused by ZMK, so the image can be sealed and written with Bazecor's custom firmware option, and Dygma's firmware can be written back the same way.

## Flash layout

| Region | Owner |
|---|---|
| `0x00000`–`0x27000` | Nordic MBR and S140 SoftDevice, left in place |
| `0x27000`–`0xE0000` | ZMK code |
| `0xE0000`–`0xF0000` | ZMK settings (Bluetooth bonds) |
| `0xF0000`–`0xFF000` | Dygma's settings pages, bootloader, seal and the MBR parameter page; never written by ZMK |
| `0xFF000` | Dygma's bootloader settings page, where the bootloader request goes |

## Building

CI builds on every push. The `sonsei-zmk-<commit>` artifact holds:

- `Wireless_neuron.bin`: ZMK, sealed for Dygma's bootloader by `scripts/seal.py`. The script reproduces Dygma's own 1.2.0 image byte for byte from its program.
- `keyscanner.bin`: Dygma's keyscanner firmware 1.2.0, unchanged.
- `zmk.hex` and `zmk.elf`, for debugging.

## Flashing ZMK

In Bazecor, choose the custom firmware option and select the unzipped artifact folder.

## Going back to Dygma's firmware

Restart the Sonsei into Dygma's bootloader with a "1200-baud touch": set ZMK's USB serial port to 1200 baud and close it. Then flash Dygma's firmware with Bazecor, which flashes only the main chip while the keyboard is in the bootloader.

```sh
# Linux; the port is the Sonsei's /dev/ttyACM device.
stty -F /dev/ttyACM0 1200
```

On macOS, use `stty -f /dev/cu.usbmodem… 1200`.

## Plan

1. Board definition and a ZMK build that starts, with USB and Bluetooth working. A way back into Dygma's bootloader (the 1200-baud touch).
2. Key scanning: an SPI-slave driver that speaks Dygma's keyscanner protocol and turns its key packets into key events.
3. LEDs: send brightness, palette, per-layer colours and the LED mode to the keyscanner.
4. Battery and the power slide switch.
5. Keymap.

## Pins on the main chip

From `src/common.h` in Dygma's Sonsei firmware (hardware v1.0):

| Signal | Pin |
|---|---|
| SPI1 MISO, MOSI, clock, chip select (to the keyscanner) | P0.17, P0.15, P0.13, P0.19 |
| Keyscanner reset, low to reset | P0.20 |
| I2C SCL, SDA | P0.21, P0.22 |
| Boot button (reset input) | P0.18 |
| Status LEDs, green and red | P0.30, P0.29 |
| Slide switch contacts 1–3 and 2–4 | P0.27, P0.28 |

## Working on the keyboard

See [docs/HANDOVER.md](docs/HANDOVER.md) for the first manual test and the plan for a flash-and-test loop.

## References

- [Dygmalab/DefyCommunications](https://github.com/Dygmalab/DefyCommunications): the keyscanner protocol, GPL-3.0. Drivers here are written from its description, not copied, so that this module stays MIT.
- [borovaka/zmk-defy-wireless](https://github.com/borovaka/zmk-defy-wireless): the ZMK port for the Defy wireless.

## Licence

MIT; see [LICENSE](LICENSE).
