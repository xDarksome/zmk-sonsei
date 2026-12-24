# zmk-sonsei

ZMK support for the Dygma Sonsei wireless keyboard, as a ZMK module: the board definition, the keyscanner driver (keys and LEDs over SPI), the battery level, the slide switch, and tools to seal and flash the firmware through Dygma's bootloader.

This project is not affiliated with or endorsed by Dygma.

## What works

- All 56 keys.
- Per-layer LED colours, and single LEDs per layer.
- USB and Bluetooth.
- The battery level, reported to Bluetooth hosts.
- The slide switch. It is USB | off | Bluetooth, and off cuts power, so every move restarts the keyboard. The switch position at start becomes ZMK's preferred output. Bluetooth stays on in the USB position.
- A way back to Dygma's firmware.
- Optional Dygma-style mouse keys (see below).

## How it fits on the keyboard

The Sonsei has two chips:

- **Main chip:** an nRF52840 with USB and Bluetooth. ZMK runs here.
- **Keyscanner:** scans the keys and drives the LEDs. It keeps Dygma's firmware, and is the SPI master towards the main chip.

ZMK is linked at `0x27000`, the address Dygma's application uses. The MBR, the S140 SoftDevice (unused by ZMK) and Dygma's bootloader stay in place. So the image is sealed and written through Dygma's bootloader, and Dygma's firmware can be written back the same way.

| Region | Owner |
|---|---|
| `0x00000`–`0x27000` | Nordic MBR and S140 SoftDevice, left in place |
| `0x27000`–`0xE0000` | ZMK code |
| `0xE0000`–`0xF0000` | ZMK settings (Bluetooth bonds) |
| `0xF0000`–`0xFF000` | Dygma's settings pages, bootloader, seal and the MBR parameter page; never written by ZMK |
| `0xFF000` | Dygma's bootloader settings page, where the bootloader request goes |

## Use it from your own ZMK config

Add this module and ZMK to your config's `west.yml`:

```yaml
manifest:
  remotes:
    - name: zmkfirmware
      url-base: https://github.com/zmkfirmware
    - name: xdarksome
      url-base: https://github.com/xDarksome
  projects:
    - name: zmk
      remote: zmkfirmware
      revision: 4dd95d7840eb3d5a3f59bb29fbf1ab054715ef85  # the ZMK revision this module is tested with
      import: app/west.yml
    - name: zmk-sonsei
      remote: xdarksome
      revision: main
  self:
    path: config
```

Build for the board `sonsei`. Your config can contain:

- `sonsei.keymap`: replaces the board's default keymap (Dygma's built-in layout).
- `sonsei.conf`: Kconfig, for example `CONFIG_ZMK_POINTING=y` for mouse keys.
- `sonsei.overlay`: devicetree. For example, the LED colours on `&kscan0`:

  ```dts
  &kscan0 {
      led-layer-colors = [0c];        /* every layer: palette entry 12 */
      led-overrides = [04 34 01];     /* layer 4: LED 52 in palette entry 1 */
      led-brightness = <100>;
      led-skip-layers = [05 06];      /* held layers 5 and 6 keep the colours below */
  };
  ```

Then seal the image for Dygma's bootloader:

```sh
python3 scripts/seal.py build/zephyr/zmk.bin Wireless_neuron.bin
```

The [zmk-nix](https://github.com/lilyinstarlight/zmk-nix) `buildKeyboard` builder works too, with `board = "sonsei"`. Seal `zephyr/zmk.bin` in its install phase.

## Dygma-style mouse keys

ZMK's `&mmv` and `&msc` work per key and per axis. `dygma,behavior-mouse-keys` works like Dygma's firmware instead:

- The pointer moves at a constant speed: normal, `MK_ALT` (fast), or `speed-both` while a direction is held both ways at once. Scrolling has the same three speeds.
- Two held directions, or one diagonal key (`MK_UP_LEFT` …), move along the diagonal at the same speed.
- Slow and fast modifier keys (`MK_SLOW`, `MK_FAST`) switch to `speed-slow` / `speed-fast` (and `wheel-steps-slow` / `-fast`) while held; with `MK_LOCK` a key toggles that speed on until toggled again. Both at once cancel out.
- A speed modifier key (`MK_MOD`) changes the speed at any time while you hold the keys, without sending anything to the computer. Shift can do the same (`shift-mod`).
- Scrolling steps once on press, then once every period.
- With `CONFIG_ZMK_POINTING_SMOOTH_SCROLLING=y`, hosts that set the HID resolution multiplier (Linux, Windows) scroll smoothly at the same rate, at least one detent per press. Hosts that don't (macOS) keep whole detents.

It needs `CONFIG_ZMK_POINTING=y`. Add it to your keymap:

```dts
#include <dt-bindings/sonsei/mouse_keys.h>

/ {
    behaviors {
        mk: mouse_keys {
            compatible = "dygma,behavior-mouse-keys";
            #binding-cells = <1>;
            tick-ms-usb = <2>;          /* move every 2 ms over USB, 8 ms otherwise */
            speed = <313>;              /* px/s: Dygma speed 10 at 2 ms */
            speed-alt = <938>;          /* MK_ALT keys */
            mod-percent = <50>;         /* speed and scrolling with MK_MOD held */
            mod-percent-alt = <300>;
            wheel-period-ms = <100>;
            wheel-steps = <1>;
            wheel-steps-alt = <3>;
        };
    };

    mk_input_listener {
        compatible = "zmk,input-listener";
        device = <&mk>;
    };
};
```

Then bind `&mk MK_UP`, `&mk MK_SCRL_DOWN`, `&mk (MK_LEFT | MK_ALT)` or `&mk MK_MOD`. [dygma,behavior-mouse-keys.yaml](dts/bindings/behaviors/dygma,behavior-mouse-keys.yaml) lists the properties.

## A mode per output

With `CONFIG_SONSEI_ENDPOINT_LAYERS=y`, USB and every Bluetooth profile keep their own locked layers: the modes turned on with `&to` or a locking `&tog`. Switching output saves the current ones for the output you leave and restores the ones of the output you switch to, so each computer gets back the mode it was in. An output used for the first time keeps the current layers.

## Tap only if pressed alone

`dygma,behavior-tap-if-alone` is a hold-tap for keys whose hold must act at once and whose tap must not fire by accident, such as a mouse speed key that also switches mode. The hold binding is on from the moment the key goes down. On release, the tap binding fires only if no other key was down when it was pressed, none was pressed while it was down, and it was released within `tapping-term-ms`:

```dts
mk_mode: mouse_speed_mode {
    compatible = "dygma,behavior-tap-if-alone";
    #binding-cells = <2>;
    bindings = <&mk>, <&to>;
    tapping-term-ms = <250>;
};
```

Bind it as `&mk_mode MK_MOD 0`: hold for the speed key, tap alone for layer 0.

## Flashing

`scripts/flash.py` speaks Dygma's bootloader protocol. It needs Python with `pyserial` (for example `uv run --with pyserial scripts/flash.py ...`):

```sh
flash.py status                      # which state the keyboard is in
flash.py bootloader                  # restart into Dygma's bootloader
flash.py flash Wireless_neuron.bin   # write a sealed image, then start it
```

How `bootloader` gets there:

- **From ZMK:** it uses a 1200-baud touch on ZMK's serial port. To make flashing need someone at the keyboard, turn the touch off (`CONFIG_SONSEI_BOOTLOADER_TOUCH=n`), put a bootloader key in the keymap, and run `flash.py bootloader --key`, which waits for that key:

  ```dts
  / { behaviors { dygma_boot: dygma_boot { compatible = "dygma,behavior-bootloader"; #binding-cells = <0>; }; }; };
  ```

  Bind `&dygma_boot` (not ZMK's `&bootloader`, which asks for an nRF5 bootloader the Sonsei doesn't have).
- **From Dygma's firmware:** it sends `upgrade.start`, then waits for a press of the top-left key, then sends `upgrade.neuron`. Run `flash.py backup` first, because Dygma's firmware erases its settings on the way into the bootloader. Afterwards `flash.py defaults` makes Dygma's firmware usable again: built-in keymap, lit LEDs.

The first move from Dygma's firmware to ZMK can also go through Bazecor's custom firmware option. Give it a folder with the sealed `Wireless_neuron.bin` and Dygma's `keyscanner.bin`. That also flashes the keyscanner with Dygma's firmware.

## CI

Every push builds the board with its default keymap, plain and with USB logging. Each build is sealed, Dygma's 1.2.0 `keyscanner.bin` is added, and `main` builds are published as the `dev` release.

## Development

[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) covers the protocol, the hardware findings and how the firmware was tested.

## References

- [Dygmalab/DefyCommunications](https://github.com/Dygmalab/DefyCommunications): the keyscanner protocol, GPL-3.0. The drivers here are written from its description, not copied, so that this module stays MIT. Dygma's SPI link layer and LED mode library are MIT-licensed.
- [borovaka/zmk-defy-wireless](https://github.com/borovaka/zmk-defy-wireless): the ZMK port for the Defy wireless.

## Licence

MIT; see [LICENSE](LICENSE).
