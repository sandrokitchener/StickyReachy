"""USB setup and updates for an explicitly selected StickS3. Requires esptool 4.9.0."""
import contextlib
import hashlib
import io
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import socket
import struct
import sys
from types import SimpleNamespace
import zlib

BUNDLE = Path(__file__).parent
CONFIG = 0x190000
MAGIC = b"STICKY01"
TOKEN_KEYS = ("http_token", "dxl_token", "motion_token")


class SetupError(Exception):
    """Only fixed, non-sensitive messages can cross the command boundary."""


def options():
    import psutil
    from serial.tools.list_ports import comports

    ports = sorted({p.device for p in comports() if (p.vid, p.pid) == (0x303A, 0x1001)
                    and re.fullmatch(r"COM[1-9]\d*", p.device)})
    interfaces = set()
    stats = psutil.net_if_stats()
    for name, addresses in psutil.net_if_addrs().items():
        if name not in stats or not stats[name].isup:
            continue
        for item in addresses:
            if item.family != socket.AF_INET or not item.netmask:
                continue
            iface = ipaddress.IPv4Interface(f"{item.address}/{item.netmask}")
            ip = iface.ip
            if (ip.is_private and not ip.is_loopback and not ip.is_link_local
                    and not ip.is_unspecified and not ip.is_reserved and iface.network.prefixlen < 31):
                interfaces.add(str(iface))
    return dict(ports=ports, interfaces=sorted(interfaces))


def credentials(data):
    result = []
    for field, minimum, maximum in (("ssid", 1, 32), ("password", 8, 63)):
        value = data.get(field)
        if (not isinstance(value, str) or "\0" in value
                or not minimum <= len(value.encode()) <= maximum):
            raise SetupError(f"Wi-Fi {field} must be {minimum}–{maximum} UTF-8 bytes.")
        result.append(value.encode())
    return result


def partition(wifi, profile):
    # paired.h has no padding before its little-endian CRC at offset 300.
    tokens = [profile[k].encode("ascii") for k in TOKEN_KEYS]
    if len(set(tokens)) != 3 or any(not re.fullmatch(b"[0-9a-f]{64}", t) for t in tokens):
        raise SetupError("The saved pairing keys are invalid.")
    body = struct.pack("<8s33s64s65s65s65s", MAGIC, *wifi, *tokens)
    return body + struct.pack("<I", zlib.crc32(body))


def images():
    files = []
    for offset, size, name in ((0, 0x8000, "bootloader.bin"), (0x8000, 0x1000, "partitions.bin"),
                               (0x10000, 0x180000, "firmware.bin")):
        image = (BUNDLE / name).read_bytes()
        if offset == 0x8000:
            valid = image[96:128] == struct.pack("<HBBII16sI", 0x50AA, 1, 0x40, CONFIG, 4096, b"sticky", 0)
        else:
            valid = image.startswith(b"\xe9") and image[12:14] == b"\x09\x00"
        if not valid or len(image) > size:
            raise SetupError("Wrong firmware bundle. Reinstall the Sticky Reachy package.")
        files.append((offset, name, image))
    return files


def flash(tool, chip, files):
    # esptool 4.9 accepts seekable streams. Wi-Fi secrets never touch a local file.
    streams = []
    for address, name, content in files:
        stream = io.BytesIO(content)
        stream.name = name
        streams.append((address, stream))
    args = SimpleNamespace(addr_filename=streams, chip="esp32s3", erase_all=False,
                           compress=True, no_stub=False, force=False, encrypt=False,
                           encrypt_files=None, flash_mode="keep", flash_freq="keep", flash_size="keep")
    chip.WRITE_FLASH_ATTEMPTS = 1  # Never silently reconnect to a different device.
    tool.write_flash(chip, args)
    for _, stream in streams:
        stream.seek(0)
    tool.verify_flash(chip, args)
    chip.watchdog_reset()


def save(path, profile):
    with path.open("x", encoding="ascii") as out:
        json.dump(profile, out)
        out.flush()
        os.fsync(out.fileno())


def update_firmware(tool, rom, profile, files):
    # The 0.9.36 and current paired builds share the same factory partition.
    # Confirm the installed table before treating any flash bytes as pairing data.
    _, (table_offset, _, table), app = files
    offset, _, image = app
    factory = struct.pack("<HBBII16sI", 0x50AA, 0, 0, 0x10000, CONFIG - 0x10000, b"factory", 0)
    if (table_offset != 0x8000 or len(table) != 0xC00 or table[64:96] != factory
            or offset != 0x10000 or len(image) > CONFIG - offset
            or image[32:36] != struct.pack("<I", 0xABCD5432)
            or not image[80:112].startswith(b"reachy_sticks3\0") or MAGIC not in image
            or image[23] != 1 or hashlib.sha256(image[:-32]).digest() != image[-32:]):
        raise SetupError("Invalid paired firmware bundle. Reinstall Sticky Reachy.")
    chip = rom.run_stub()
    if chip.read_flash(table_offset, len(table)) != table:
        raise SetupError("The StickS3 partition layout does not match this standalone firmware.")
    old = chip.read_flash(CONFIG, 304)
    # Rebuild the exact record from its original Wi-Fi bytes and saved keys.
    # Comparing all 304 bytes checks magic, every key and CRC without exposing Wi-Fi.
    if len(old) != 304 or old != partition((old[8:41], old[41:105]), profile):
        raise SetupError("The StickS3 pairing is damaged or differs from this PC's saved keys.")
    flash(tool, chip, [app])


def program(tool, rom, folder, data, wifi, files, action):
    if (rom.CHIP_NAME != "ESP32-S3" or rom.secure_download_mode or
            rom.get_secure_boot_enabled() or rom.get_flash_encryption_enabled()):
        raise SetupError("Select a StickS3 without secure boot or flash encryption.")
    mac = bytes(rom.read_mac()).hex(":")
    final = folder / "lan-motion.json"
    pending = folder / "lan-motion.pending"
    update = action != "install"
    source = final if update else pending
    resume = source.exists()
    if resume:
        profile = json.loads(source.read_text(encoding="utf-8-sig"))
        if profile["mac"] != mac:
            raise SetupError("Connect the same StickS3 used for this pairing.")
    else:
        if update:
            raise SetupError("Pair this StickS3 first.")
        profile = dict(mac=mac, interface=data["interface"])
        profile.update({key: secrets.token_hex(32) for key in TOKEN_KEYS})
    if action == "firmware":
        return update_firmware(tool, rom, profile, files)
    config = partition(wifi, profile)
    chip = rom.run_stub()
    old = chip.read_flash(CONFIG, 304)
    if update:
        if old[:8] != MAGIC or old[105:300] != config[105:300]:
            raise SetupError("The connected StickS3 does not match the saved pairing keys.")
    else:
        if not resume and (old.startswith(MAGIC) or
                           chip.read_flash(0x10000 + 80, 32).startswith(b"reachy_sticks3\0")):
            raise SetupError("This StickS3 already has Reachy firmware. Restore its existing profile.")
        if not resume:
            save(pending, profile)
    # A failed install can be repeated on the same MAC without losing its keys.
    files.append((CONFIG, "sticky.bin", config))
    flash(tool, chip, files)
    if not update:
        os.link(pending, final)  # Atomic and exclusive, even if another install finished.
        pending.unlink()
    if profile["interface"] != data["interface"]:
        profile["interface"] = data["interface"]
        temp = folder / ("lan-motion-" + secrets.token_hex(8) + ".tmp")
        save(temp, profile)
        os.replace(temp, final)


def run(action, data):
    if action == "list":
        return options()
    if action not in ("install", "reconfigure", "firmware"):
        raise SetupError("Unknown setup action.")
    update = action != "install"
    folder = Path(os.environ["LOCALAPPDATA"]) / "Sticky Reachy Standalone"
    if (folder / "lan-motion.json").exists() != update:
        raise SetupError("Pair this StickS3 first." if update else "A Sticky Reachy profile already exists.")
    if action == "firmware":
        if set(data) != {"port"} or data["port"] not in options()["ports"]:
            raise SetupError("Refresh and select the paired StickS3 USB port.")
        wifi = None
    else:
        wifi = credentials(data)
        available = options()
        if data.get("port") not in available["ports"] or data.get("interface") not in available["interfaces"]:
            raise SetupError("Refresh and select the StickS3 USB port and your local network.")
    files = [] if action == "reconfigure" else images()
    folder.mkdir(parents=True, exist_ok=True)
    import esptool
    try:
        rom = esptool.detect_chip(port=data["port"], connect_mode="no_reset", connect_attempts=3)
    except Exception:
        raise SetupError("Put the StickS3 in USB download mode and try again.") from None
    try:
        program(esptool, rom, folder, data, wifi, files, action)
    finally:
        rom._port.close()
    return {}


def main():
    try:
        with open(os.devnull, "w") as sink, contextlib.redirect_stdout(sink), contextlib.redirect_stderr(sink):
            data = json.loads(sys.stdin.buffer.readline().decode("utf8"))
            result = run(sys.argv[1], data)
        reply = dict(ok=True, **result)
    except SetupError as error:
        reply = dict(ok=False, error=str(error))
    except (Exception, SystemExit):
        reply = dict(ok=False, error="Setup failed. Check the firmware files and reconnect the same StickS3 in download mode.")
    print(json.dumps(reply))


if __name__ == "__main__":
    main()
