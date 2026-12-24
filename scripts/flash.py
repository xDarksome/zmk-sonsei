#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Back up, enter the bootloader of, and flash the Dygma Sonsei's main chip.

Run with uv so that pyserial is available:

    uv run --with pyserial scripts/flash.py status
    uv run --with pyserial scripts/flash.py backup backup.json
    uv run --with pyserial scripts/flash.py bootloader [--key]
    uv run --with pyserial scripts/flash.py info
    uv run --with pyserial scripts/flash.py flash Wireless_neuron.bin
    uv run --with pyserial scripts/flash.py defaults --backup backup.json

The keyboard is in one of three states, told apart by its USB ID:

    35ef:0031  Dygma's firmware. Speaks Focus (text commands at 115200 baud).
               `upgrade.start`, a press of the top-left key, then
               `upgrade.neuron` restart it into the bootloader. Dygma's
               firmware erases its settings first, so run `backup` before.
    1d50:615e  ZMK (zmk-sonsei). A 1200-baud touch restarts it into the
               bootloader, or, with the touch turned off, a press of the
               keymap's bootloader key (`bootloader --key`).
    35ef:0030  Dygma's bootloader. Takes the commands below.

Bootloader commands, ASCII with 8-digit hex numbers, each answered with
'A' (0x41) on success. Written from the protocol as Bazecor uses it:

    I#                 48-byte info block (device id, versions, flash layout)
    S<size>#  + seal   the 32-byte seal for the image
    E<addr>,<size>#    erase
    U<size>#  + data   upload up to 4096 bytes into the write buffer
    W<addr>,<size>#    write the buffer to flash
    F#                 finish and start the application
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import time
import zlib

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    sys.exit("pyserial is missing: run with `uv run --with pyserial scripts/flash.py ...`")

DYGMA_APP = (0x35EF, 0x0031)
DYGMA_BOOTLOADER = (0x35EF, 0x0030)
ZMK_APP = (0x1D50, 0x615E)
STATES = {DYGMA_APP: "dygma", DYGMA_BOOTLOADER: "bootloader", ZMK_APP: "zmk"}

SEAL_PAGE = 4096
SEAL_SIZE = 32
SEAL_VERSION = 2
DEVICE_SONSEI = 0x4F535944  # "DYSO"
BLOCK = 4096
ACK = 0x41

# Focus commands read for a backup. Each is a read when sent without
# arguments. Exact names, plus two families made only of setting getters;
# anything else on the `help` list is left alone.
BACKUP_READS = {
    "version", "hardware.version", "hardware.side_power", "hardware.side_ver",
    "hardware.keyscanInterval", "hardware.firmware", "hardware.chip_id", "hardware.chip_info",
    "keymap.custom", "keymap.default", "keymap.onlyCustom",
    "superkeys.map", "superkeys.waitfor", "superkeys.timeout", "superkeys.repeat",
    "superkeys.holdstart", "superkeys.overlap",
    "macros.map", "macros.memory",
    "palette", "colormap.map",
    "led.mode", "led.brightness", "led.brightnessUG", "led.brightness.wireless",
    "led.brightnessUG.wireless",
    "idleleds.true_sleep", "idleleds.true_sleep_time", "idleleds.time_limit",
    "idleleds.wireless",
    "wireless.battery.left.level", "wireless.battery.right.level",
    "wireless.battery.left.status", "wireless.battery.right.status",
    "wireless.battery.savingMode",
}
BACKUP_READ_FAMILIES = ("qukeys.", "mouse.")
# Never sent by `backup`, even if a name above matches.
BACKUP_NEVER = ("upgrade", "reset", "erase", "factory", "reboot", "bootloader",
                "flash", "clear", "unpair", "deleteAll", "pair", "trigger",
                "activate", "moveTo", "fade")


def backup_reads(command: str) -> bool:
    if any(word in command for word in BACKUP_NEVER):
        return False
    return command in BACKUP_READS or command.startswith(BACKUP_READ_FAMILIES)


def log(msg: str) -> None:
    print(msg, flush=True)


def find(state: str | None = None):
    """The (state, port) of the first Sonsei found, optionally in a given state."""
    for p in serial.tools.list_ports.comports():
        key = (p.vid, p.pid)
        if key in STATES and (state is None or STATES[key] == state):
            return STATES[key], p.device
    return None, None


def wait_for(state: str, seconds: float = 15.0) -> str:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        _, port = find(state)
        if port:
            time.sleep(0.5)  # let the port settle after enumeration
            return port
        time.sleep(0.2)
    sys.exit(f"timed out waiting for the keyboard to appear as {state}")


# ---------------------------------------------------------------- Focus

def focus(port: serial.Serial, command: str, timeout: float = 3.0) -> str:
    port.reset_input_buffer()
    port.write(command.encode() + b"\n")
    deadline = time.monotonic() + timeout
    data = b""
    while time.monotonic() < deadline:
        data += port.read(port.in_waiting or 1)
        if data.endswith(b"\r\n.\r\n") or data == b".\r\n":
            break
    else:
        raise TimeoutError(f"no answer to {command!r}")
    text = data.decode(errors="replace")
    return text[: -len("\r\n.\r\n")] if text.endswith("\r\n.\r\n") else ""


def open_focus() -> serial.Serial:
    state, path = find()
    if state != "dygma":
        sys.exit(f"Dygma's firmware is not running (state: {state or 'not found'})")
    return serial.Serial(path, 115200, timeout=0.1)


def cmd_backup(args) -> None:
    with open_focus() as port:
        commands = focus(port, "help").split()
        values = {}
        for c in commands:
            if not backup_reads(c):
                continue
            try:
                values[c] = focus(port, c)
            except TimeoutError as e:
                log(f"  {e}")
        skipped = [c for c in commands if c not in values]
    with open(args.output, "w") as f:
        json.dump({"commands": commands, "values": values}, f, indent=1)
    log(f"saved {len(values)} values to {args.output}")
    log(f"not read: {' '.join(skipped)}")


# ------------------------------------------------------------ bootloader

def cmd_status(args) -> None:
    for p in serial.tools.list_ports.comports():
        if p.vid is not None:
            name = STATES.get((p.vid, p.pid), "-")
            log(f"{p.device}  {p.vid:04x}:{p.pid:04x}  {name}  {p.description}")
    state, _ = find()
    if state == "dygma":
        with open_focus() as port:
            for c in ("version", "hardware.version"):
                log(f"{c}: {focus(port, c)}")


def ready(port: serial.Serial) -> bool:
    return focus(port, "upgrade.isReady").strip().lower() in ("1", "true")


def cmd_bootloader(args) -> None:
    state, path = find()
    if state == "bootloader":
        log(f"already in the bootloader: {path}")
        return
    if state == "dygma":
        if not args.yes:
            sys.exit("Dygma's firmware erases its settings when it enters the bootloader.\n"
                     "Run `backup` first, then repeat with --yes.")
        with serial.Serial(path, 115200, timeout=0.1) as port:
            # Dygma's firmware ignores upgrade.neuron until upgrade.start has
            # run and the top-left key (row 0, column 0) has been pressed:
            # Bazecor's "press Esc" step.
            # As Bazecor does: make position 0 (the top-left key) a plain Esc,
            # so that no Superkey or layer key on it swallows the press.
            keymap = focus(port, "keymap.custom").split()
            original = list(keymap)
            if keymap and keymap[0] != "41":
                log(f"setting keymap position 0 from {keymap[0]} to 41 (Esc)")
                keymap[0] = "41"
                focus(port, "keymap.custom " + " ".join(keymap), timeout=10)
            log("sending upgrade.start")
            focus(port, "upgrade.start", timeout=10)
            if not ready(port):
                log(f"PRESS THE TOP-LEFT KEY on the keyboard now (waiting {args.wait} s)")
                deadline = time.monotonic() + args.wait
                while not ready(port):
                    if time.monotonic() > deadline:
                        focus(port, "upgrade.end")
                        if keymap != original:
                            focus(port, "keymap.custom " + " ".join(original), timeout=10)
                            log("restored keymap position 0")
                        sys.exit("the top-left key press was not seen; nothing changed")
                    time.sleep(0.3)
            log("key pressed; sending upgrade.neuron")
            port.write(b"upgrade.neuron\n")
            port.flush()
            time.sleep(1)  # let it act before closing the port drops DTR
    elif args.key:
        # The keymap's bootloader key: no touch, someone at the keyboard.
        log(f"PRESS THE BOOTLOADER KEY on the keyboard now (waiting {args.wait} s)")
        log(f"bootloader at {wait_for('bootloader', args.wait)}")
        return
    elif state == "zmk":
        # A logging build has a second serial port (the console); touch them all.
        for p in serial.tools.list_ports.comports():
            if (p.vid, p.pid) != ZMK_APP:
                continue
            log(f"1200-baud touch on {p.device}")
            port = serial.Serial()
            port.port, port.baudrate = p.device, 1200
            port.dtr = False
            port.open()
            port.close()
    else:
        sys.exit("no Sonsei found")
    # From ZMK with a Bluetooth host connected, writing the request can take a while.
    log(f"bootloader at {wait_for('bootloader', 45)}")


def cmd_defaults(args) -> None:
    """Make Dygma's firmware usable after its settings were erased.

    Entering the bootloader from Dygma's firmware erases its settings: the
    custom keymap reads all 65535 (no key) while keymap.onlyCustom reads 255,
    and the palette is black. This switches to the built-in keymap and
    writes a palette (from a backup, or white) with every LED on entry 0.
    It does nothing when the custom keymap is not erased.
    """
    with open_focus() as port:
        custom = focus(port, "keymap.custom").split()
        if not custom or any(v != "65535" for v in custom):
            log("the custom keymap is not erased; nothing changed")
            return
        focus(port, "keymap.onlyCustom 0")
        palette = ["255", "255", "255"] + ["0"] * 45
        if args.backup:
            saved = json.load(open(args.backup))["values"].get("palette", "").split()
            if len(saved) == 48:
                palette = saved
        focus(port, "palette " + " ".join(palette), timeout=10)
        leds = len(focus(port, "colormap.map").split())
        if leds:
            focus(port, "colormap.map " + " ".join(["0"] * leds), timeout=10)
        log(f"built-in keymap on; palette written; {leds} colormap entries set to 0")


class Bootloader:
    def __init__(self, path: str):
        self.port = serial.Serial(path, 115200, timeout=0.05)
        self.port.reset_input_buffer()

    def close(self) -> None:
        self.port.close()

    def answer(self, timeout: float) -> bytes:
        deadline = time.monotonic() + timeout
        data = b""
        while time.monotonic() < deadline:
            chunk = self.port.read(256)
            if chunk:
                data += chunk
                deadline = min(deadline, time.monotonic() + 0.05)  # gather the rest
            elif data:
                break
        return data

    def send(self, payload: bytes, timeout: float = 1.0, expect_ack: bool = True) -> bytes:
        self.port.write(payload)
        self.port.flush()
        ans = self.answer(timeout)
        if expect_ack and (not ans or ans[0] != ACK):
            raise RuntimeError(f"{payload[:24]!r}: answer {ans!r}")
        return ans

    def info(self) -> dict:
        raw = self.send(b"I#", expect_ack=False)
        if len(raw) < 48:
            raise RuntimeError(f"short info block: {raw!r}")
        words = struct.unpack_from("<7I", raw, 20)
        return {
            "device_id": raw[0:4].decode(errors="replace"),
            "bootloader_version": ".".join(str(b) for b in raw[4:7]),
            "seal_version": raw[8],
            "hw_version": raw[12],
            "fw_version": ".".join(str(b) for b in raw[16:19]),
            "flash_start": words[0],
            "program_start": words[1],
            "seal_address": words[2],
            "flash_size": words[3],
            "erase_alignment": words[4],
            "write_alignment": words[5],
            "max_data_length": words[6],
        }


def show_info(info: dict) -> None:
    for k, v in info.items():
        log(f"  {k}: {hex(v) if isinstance(v, int) and v > 255 else v}")


def cmd_info(args) -> None:
    _, path = find("bootloader")
    if not path:
        sys.exit("not in the bootloader: run `bootloader` first")
    bl = Bootloader(path)
    try:
        show_info(bl.info())
    finally:
        bl.close()


def cmd_flash(args) -> None:
    image = open(args.image, "rb").read()
    seal = struct.unpack_from("<8I", image)
    version, size, _, device, start, prog_size, prog_crc, prog_version = seal
    program = image[SEAL_PAGE:SEAL_PAGE + prog_size]
    if version != SEAL_VERSION or size != SEAL_SIZE or device != DEVICE_SONSEI:
        sys.exit("not a sealed Sonsei image (seal version, size or device id)")
    if len(program) != prog_size or zlib.crc32(program) != prog_crc:
        sys.exit("the program does not match its seal")
    log(f"{args.image}: program 0x{start:x}, {prog_size} bytes, CRC 0x{prog_crc:08x}")

    _, path = find("bootloader")
    if not path:
        sys.exit("not in the bootloader: run `bootloader` first")
    bl = Bootloader(path)
    try:
        info = bl.info()
        show_info(info)
        if info["program_start"] != start:
            sys.exit(f"the bootloader's program start 0x{info['program_start']:x} "
                     f"differs from the image's 0x{start:x}")
        if prog_size > info["flash_size"]:
            sys.exit("the program does not fit the bootloader's program space")
        erase_align = info["erase_alignment"] or BLOCK

        words = [SEAL_VERSION, SEAL_SIZE, 0, DEVICE_SONSEI, start, prog_size, prog_crc, prog_version]
        words[2] = zlib.crc32(struct.pack("<8I", *words))
        log("seal")
        bl.send(f"S{SEAL_SIZE:08X}#".encode())
        bl.send(struct.pack("<8I", *words))

        erased_to = 0
        for offset in range(0, prog_size, BLOCK):
            chunk = program[offset:offset + BLOCK]
            addr = start + offset
            erase_from = max(erased_to, addr - addr % erase_align)
            erase_end = -(-(addr + len(chunk)) // erase_align) * erase_align
            if erase_from < erase_end:
                bl.send(f"E{erase_from:08X},{erase_end - erase_from:08X}#".encode(), timeout=10)
                erased_to = erase_end
            bl.send(f"U{len(chunk):08X}#".encode())
            bl.send(chunk, expect_ack=False, timeout=0.2)
            bl.send(f"W{addr:08X},{len(chunk):08X}#".encode(), timeout=2)
            log(f"  0x{addr:x} {offset + len(chunk)}/{prog_size}")

        log("finish")
        bl.send(b"F#", expect_ack=False)
    finally:
        bl.close()

    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        state, port = find()
        if state in ("dygma", "zmk"):
            log(f"started: {state} at {port}")
            return
        time.sleep(0.2)
    log("the keyboard did not come back as an application within 15 s")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("status", help="list ports and the keyboard's state")
    p = sub.add_parser("backup", help="save Dygma's settings over Focus")
    p.add_argument("output")
    p = sub.add_parser("bootloader", help="restart into Dygma's bootloader")
    p.add_argument("--yes", action="store_true",
                   help="from Dygma's firmware, accept that its settings are erased")
    p.add_argument("--key", action="store_true",
                   help="from ZMK, wait for the keymap's bootloader key instead of a 1200-baud touch")
    p.add_argument("--wait", type=int, default=60,
                   help="seconds to wait for a key press (the top-left key in Dygma's firmware, "
                        "the bootloader key with --key)")
    sub.add_parser("info", help="print the bootloader's info block")
    p = sub.add_parser("defaults", help="after Dygma's settings were erased: built-in keymap, lit LEDs")
    p.add_argument("--backup", help="take the palette from this backup file")
    p = sub.add_parser("flash", help="write a sealed Wireless_neuron.bin")
    p.add_argument("image")
    args = parser.parse_args()
    try:
        {"status": cmd_status, "backup": cmd_backup, "bootloader": cmd_bootloader,
         "info": cmd_info, "flash": cmd_flash, "defaults": cmd_defaults}[args.command](args)
    except serial.SerialException as e:
        hint = " (is Bazecor or another program holding the port? Quit it.)" if "busy" in str(e).lower() else ""
        sys.exit(f"serial port error: {e}{hint}")


if __name__ == "__main__":
    main()
