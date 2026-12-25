"""Offline tests. No serial, flash, Wi-Fi or user profile access."""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import zlib

if __package__:
    from . import pair
else:
    import pair


class ListTest(unittest.TestCase):
    def test_filters_serial_and_network(self):
        ports = Mock()
        ports.comports.return_value = [
            Mock(vid=0x303A, pid=0x1001, device="COM11"),
            Mock(vid=0x303A, pid=0x1002, device="COM12"),
            Mock(vid=0x0000, pid=0x1001, device="COM13"),
        ]
        psutil = Mock()
        psutil.net_if_stats.return_value = {"wifi": Mock(isup=True), "offline": Mock(isup=False)}
        psutil.net_if_addrs.return_value = {
            "wifi": [Mock(address=address, netmask="255.255.255.0", family=pair.socket.AF_INET)
                     for address in ("127.0.0.1", "169.254.10.20", "192.168.1.5", "8.8.8.8")],
            "offline": [Mock(address="10.0.0.1", netmask="255.255.255.0", family=pair.socket.AF_INET)],
        }
        with patch.dict(sys.modules, {"psutil": psutil, "serial.tools.list_ports": ports}):
            self.assertEqual(pair.options(), dict(ports=["COM11"], interfaces=["192.168.1.5/24"]))


class PairTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name) / "Sticky Reachy Standalone"
        self.saved = self.folder / "lan-motion.json"
        self.payload = dict(port="COM12", interface="192.168.1.2/24", ssid="Wävë", password="only-a-test")
        self.options = dict(ports=["COM12"], interfaces=[self.payload["interface"]])
        self.tool = Mock()
        self.rom = self.tool.detect_chip.return_value
        self.rom.CHIP_NAME = "ESP32-S3"
        self.rom.secure_download_mode = False
        self.rom.get_secure_boot_enabled.return_value = False
        self.rom.get_flash_encryption_enabled.return_value = False
        self.rom.read_mac.return_value = range(6)
        self.chip = self.rom.run_stub.return_value
        self.chip.read_flash.return_value = b"\xff" * 304
        self.enterContext(patch.dict(os.environ, LOCALAPPDATA=tmp.name))
        self.enterContext(patch.dict(sys.modules, esptool=self.tool))
        self.enterContext(patch.object(pair, "options", return_value=self.options))
        self.bundle_images = pair.images
        self.enterContext(patch.object(pair, "images", side_effect=lambda: [
            (0, "bootloader.bin", b"boot"), (0x8000, "partitions.bin", b"parts"),
            (0x10000, "firmware.bin", b"app")]))
        self.writes = {}
        self.tool.write_flash.side_effect = self.write

    def write(self, chip, args):
        self.writes = {a: stream.read() for a, stream in args.addr_filename}

    def invoke(self, action):
        stdin = io.TextIOWrapper(io.BytesIO((json.dumps(self.payload, ensure_ascii=False) + "\n").encode()))
        with stdin, patch.object(sys, "argv", ["pair.py", action]), patch.object(sys, "stdin", stdin), \
                contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()) as err:
            pair.main()
        self.assertEqual(err.getvalue(), "")
        self.assertNotIn(self.payload.get("password", "only-a-test"), out.getvalue())
        return json.loads(out.getvalue())

    def test_install(self):
        self.assertEqual(self.invoke("list"), dict(ok=True, **self.options))
        self.assertEqual(self.invoke("install"), {"ok": True})
        self.assertEqual(list(self.writes), [0, 0x8000, 0x10000, 0x190000])
        config = self.writes[0x190000]
        self.assertEqual(len(config), 304)
        self.assertEqual(config[:8], b"STICKY01")
        self.assertEqual(config[8:41].rstrip(b"\0"), self.payload["ssid"].encode())
        self.assertEqual(config[41:105].rstrip(b"\0"), self.payload["password"].encode())
        self.assertEqual(struct.unpack("<I", config[300:])[0], zlib.crc32(config[:300]))
        profile = json.loads(self.saved.read_text())
        self.assertEqual(profile["mac"], "00:01:02:03:04:05")
        self.assertNotIn(self.payload["password"], self.saved.read_text())
        for offset, key in zip([105, 170, 235], ["http_token", "dxl_token", "motion_token"]):
            self.assertEqual(config[offset:offset+65], profile[key].encode() + b"\0")
        self.tool.verify_flash.assert_called_once()
        self.chip.watchdog_reset.assert_called_once()
        self.assertFalse(self.invoke("install")["ok"])
        self.tool.detect_chip.assert_called_once()

    def test_update(self):
        self.invoke("install")
        old = self.writes[0x190000]
        self.payload["password"] = "replacement"
        self.assertFalse(self.invoke("reconfigure")["ok"])
        self.chip.read_flash.return_value = old
        self.assertTrue(self.invoke("reconfigure")["ok"])
        self.assertEqual(list(self.writes), [0x190000])
        self.assertEqual(old[105:300], self.writes[0x190000][105:300])
        self.assertNotEqual(old[41:105], self.writes[0x190000][41:105])

    def prepare_firmware(self):
        self.assertTrue(self.invoke("install")["ok"])
        self.before = self.saved.read_bytes()
        self.payload = dict(port="COM12")
        self.options["interfaces"] = []  # Updating a paired Stick works offline.
        self.enterContext(patch.object(pair, "BUNDLE", self.folder))
        pair.images.side_effect = self.bundle_images
        table = bytearray(b"\xff" * 0xC00)
        struct.pack_into("<HBBII16sI", table, 64, 0x50AA, 0, 0, 0x10000, 0x180000, b"factory", 0)
        struct.pack_into("<HBBII16sI", table, 96, 0x50AA, 1, 0x40, pair.CONFIG, 4096, b"sticky", 0)
        image = bytearray(512)
        image[0], image[12], image[23] = 0xE9, 9, 1
        struct.pack_into("<I", image, 32, 0xABCD5432)
        image[80:95] = b"reachy_sticks3\0"
        image[160:168] = pair.MAGIC
        self.app = bytes(image) + hashlib.sha256(image).digest()
        (self.folder / "bootloader.bin").write_bytes(image)
        (self.folder / "partitions.bin").write_bytes(table)
        (self.folder / "firmware.bin").write_bytes(self.app)
        self.flash = {pair.CONFIG: self.writes[pair.CONFIG], 0x8000: bytes(table)}
        self.chip.read_flash.side_effect = lambda offset, size: self.flash[offset][:size]
        self.writes.clear()
        self.tool.reset_mock()

    def test_firmware_only_preserves_pairing_and_verifies_app(self):
        self.prepare_firmware()
        self.assertEqual(self.invoke("firmware"), {"ok": True})
        self.assertEqual(self.writes, {0x10000: self.app})
        self.assertEqual(self.saved.read_bytes(), self.before)
        self.tool.write_flash.assert_called_once()
        self.tool.verify_flash.assert_called_once()
        args = self.tool.verify_flash.call_args.args[1]
        self.assertFalse(args.erase_all)
        self.assertEqual([(a, f.read()) for a, f in args.addr_filename], [(0x10000, self.app)])
        self.chip.watchdog_reset.assert_called_once()

    def test_firmware_requires_matching_mac_keys_crc_and_layout(self):
        self.assertFalse(self.invoke("firmware")["ok"])
        self.tool.detect_chip.assert_not_called()
        self.prepare_firmware()
        with patch.dict(self.payload, interface="192.168.1.5/24"):
            self.assertFalse(self.invoke("firmware")["ok"])
        with patch.dict(self.payload, port="COM1"):
            self.assertFalse(self.invoke("firmware")["ok"])
        self.tool.detect_chip.assert_not_called()
        self.rom.read_mac.return_value = range(1, 7)
        self.assertFalse(self.invoke("firmware")["ok"])
        self.rom.read_mac.return_value = range(6)
        old = self.flash[pair.CONFIG]
        for index in (0, 105, 170, 235, 300):
            changed = bytearray(old)
            changed[index] ^= 1
            if index < 300:  # wrong magic or keys, even with a valid CRC
                struct.pack_into("<I", changed, 300, zlib.crc32(changed[:300]))
            with self.subTest(index=index), patch.dict(self.flash, {pair.CONFIG: bytes(changed)}):
                self.assertFalse(self.invoke("firmware")["ok"])
        for field in (68, 72):  # application offset and length
            bad = bytearray(self.flash[0x8000])
            bad[field] ^= 1
            with self.subTest(field=field), patch.dict(self.flash, {0x8000: bytes(bad)}):
                self.assertFalse(self.invoke("firmware")["ok"])
        self.tool.write_flash.assert_not_called()
        self.assertEqual(self.saved.read_bytes(), self.before)

    def test_invalid_firmware_and_interrupted_upgrade(self):
        self.prepare_firmware()
        image = self.folder / "firmware.bin"
        image.write_bytes(self.app[:-1])
        self.assertFalse(self.invoke("firmware")["ok"])
        self.tool.write_flash.assert_not_called()
        image.write_bytes(self.app)
        self.tool.verify_flash.side_effect = RuntimeError("only-a-test")
        self.assertFalse(self.invoke("firmware")["ok"])
        self.assertEqual(self.writes, {0x10000: self.app})
        self.assertEqual(self.saved.read_bytes(), self.before)
        self.chip.watchdog_reset.assert_not_called()
        self.tool.verify_flash.side_effect = None
        self.assertTrue(self.invoke("firmware")["ok"])

    def test_wrong_target(self):
        self.chip.read_flash.return_value = b"reachy_sticks3\0"
        self.assertFalse(self.invoke("install")["ok"])
        self.chip.read_flash.return_value = b"STICKY01"
        self.assertFalse(self.invoke("install")["ok"])
        self.rom.CHIP_NAME = "ESP32"
        self.assertFalse(self.invoke("install")["ok"])
        self.tool.write_flash.assert_not_called()

    def test_interrupted(self):
        self.tool.verify_flash.side_effect = RuntimeError(self.payload["password"])
        self.assertFalse(self.invoke("install")["ok"])
        self.chip.watchdog_reset.assert_not_called()
        self.assertFalse(self.saved.exists())
        first = self.writes[0x190000]
        self.tool.verify_flash.side_effect = None
        self.rom.read_mac.return_value = reversed(range(6))
        self.assertFalse(self.invoke("install")["ok"])
        self.rom.read_mac.return_value = range(6)
        self.assertTrue(self.invoke("install")["ok"])
        self.assertEqual(self.writes[0x190000], first)

    def test_input_errors(self):
        for field, value in (("ssid", "é"*17), ("ssid", "bad\0name"), ("password", "short"),
                             ("password", "x"*64), ("port", "COM1"), ("interface", "127.0.0.1/8")):
            with patch.dict(self.payload, {field: value}):
                self.assertFalse(self.invoke("install")["ok"])
        self.tool.detect_chip.assert_not_called()


if __name__ == "__main__":
    unittest.main()

