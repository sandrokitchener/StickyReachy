"""Exercise the desktop gate without any USB device, network connection or robot."""
import asyncio
import re
import unittest
from unittest.mock import patch

import httpx
from starlette.responses import JSONResponse

from sticky.sticky_gateway import StickyGateway
from sticky.sticky_motion_daemon import DESKTOP_PORT, serve


class TransportTests(unittest.TestCase):
    @patch.dict('os.environ', {})
    def test_negotiate_and_fall_back(self):
        import os
        from types import SimpleNamespace
        from sticky.sticky_motion_daemon import configure_transport, antenna_warning
        controller = SimpleNamespace(MOTION_HOLD=1, ANTENNA_ISOLATION=1)
        status = dict(motion_protocol=3, motion_hold=True, antenna_isolation=1)
        configure_transport(status, controller)
        self.assertEqual(os.environ['STICKS3_HOLD'], '1')
        self.assertEqual(os.environ['STICKS3_ANTENNA_ISOLATION'], '1')
        for firmware, native in [({}, controller), (status, object())]:
            configure_transport(firmware, native)
            self.assertNotIn('STICKS3_LOCAL_LOOP', os.environ)
            self.assertNotIn('STICKS3_ANTENNA_ISOLATION', os.environ)
            self.assertNotIn('STICKS3_HOLD', os.environ)
        import math
        self.assertIsNone(antenna_warning([math.pi, 0], isolation=True))
        self.assertTrue(antenna_warning([math.pi, 0]))
        self.assertTrue(antenna_warning([math.pi + 0.1, 0], isolation=True))


class DockStartupTests(unittest.TestCase):
    def setUp(self):
        self.status = dict(network_mode='station', station_ip='192.168.1.5', station_mac='paired',
                           usb_connected=False, motor_only=True, dxl_tcp_motion=True,
                           read_only=False, motion_session=False, motion_stop_pending=False,
                           motion_armed=False, motion_active=False)

    def wait(self):
        from sticky.sticky_motion_daemon import wait_for_dock
        wait_for_dock('192.168.1.5', 'interface', 'token', 'paired')

    @patch('sticky.sticky_motion_daemon.time.sleep')
    @patch('sticky.sticky_motion_daemon.read_endpoint')
    def test_cold_dock(self, read, sleep):
        read.side_effect = [self.status, {**self.status, 'usb_connected': True}]
        self.wait()
        sleep.assert_called_once_with(1)
        self.assertEqual(read.call_count, 2)

    @patch('sticky.sticky_motion_daemon.time.sleep')
    @patch('sticky.sticky_motion_daemon.read_endpoint')
    def test_no_wait_on_unsafe_or_invalid_status(self, read, sleep):
        from sticky.sticky_motion_daemon import StickyStatusError
        for key, value in [('motion_session', True), ('motion_stop_pending', True),
                           ('motion_armed', True), ('motion_active', True),
                           ('station_mac', 'other'), ('usb_connected', 0)]:
            read.return_value = {**self.status, key: value}
            with self.subTest(key=key), self.assertRaises(StickyStatusError):
                self.wait()
        sleep.assert_not_called()

    @patch('sticky.sticky_motion_daemon.time.monotonic', side_effect=[0, 41])
    @patch('sticky.sticky_motion_daemon.read_endpoint')
    def test_wait_is_bounded(self, read, clock):
        read.return_value = self.status
        with self.assertRaises(TimeoutError):
            self.wait()


class DesktopTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.state = dict(armed=False, motors_enabled=False)
        self.calls = []
        self.idle = True

        async def backend(scope, receive, send):
            self.calls.append(scope["path"])
            await JSONResponse({})(scope, receive, send)

        async def idle():
            return self.idle

        self.gateway = StickyGateway(
            backend, DESKTOP_PORT, ready=lambda: True,
            moving=lambda: any(self.state.values()), managed=lambda: False,
            origin_regex="", transport="sticks3", motion_state=lambda: self.state,
            confirm_idle=idle,
        )
        self.client = httpx.AsyncClient(
            transport=httpx.ASGITransport(app=self.gateway),
            base_url=f"http://127.0.0.1:{DESKTOP_PORT}",
        )
        self.addAsyncCleanup(self.client.aclose)

    async def test_only_desktop_is_accepted(self):
        control = "/api/sticky/control"
        response = await self.client.get(control)
        self.assertEqual(response.json(), {"owner": None, "client": "desktop"})
        response = await self.client.get("http://127.0.0.1:9999" + control)
        self.assertEqual(response.status_code, 403)
        response = await self.client.post(control, json={"owner": "other"})
        self.assertEqual(response.status_code, 400)
        self.assertIsNone(self.gateway.owner)
        self.assertEqual(self.calls, [])

    async def test_app_catalog_without_motor_ownership(self):
        paths = ["/api/apps/list-available", "/api/apps/list-available/installed",
                 "/api/apps/check-updates"]
        for path in paths:
            self.assertEqual((await self.client.get(path)).status_code, 200)
            self.assertEqual((await self.client.post(path)).status_code, 403)
        self.assertIsNone(self.gateway.owner)
        self.assertEqual(self.calls, paths)

    async def test_one_click_enable_and_revoke(self):
        enable = "/api/motors/set_mode/enabled"
        headers = {"Origin": "http://tauri.localhost", "X-Sticky-Action": "enable"}
        self.gateway.origins = re.compile("http://tauri.localhost")
        self.assertEqual((await self.client.post(enable)).status_code, 403)
        self.assertIsNone(self.gateway.owner)
        self.idle = False
        self.assertEqual((await self.client.post(enable, headers=headers)).status_code, 409)
        self.idle = True
        self.assertEqual((await self.client.post(enable, headers=headers)).status_code, 200)
        self.assertEqual(self.gateway.owner, "desktop")
        self.assertEqual((await self.client.post("/api/move/goto")).status_code, 409)
        self.state["motors_enabled"] = True
        self.assertEqual((await self.client.post("/api/move/goto")).status_code, 200)
        self.gateway.invalidate()
        self.assertEqual((await self.client.post("/api/move/goto")).status_code, 409)
        self.assertEqual(self.calls, [enable, "/api/move/goto"])

    async def test_app_actions_and_emergency_stop(self):
        self.gateway.origins = re.compile("http://tauri.localhost")
        headers = {"Origin": "http://tauri.localhost"}
        start = "/api/apps/start-app/probe"
        self.assertEqual((await self.client.post("/api/apps/install")).status_code, 403)
        self.assertEqual((await self.client.post(start, headers=headers)).status_code, 409)
        self.gateway.owner = "desktop"
        self.state["motors_enabled"] = True
        self.assertEqual((await self.client.post(start, headers=headers)).status_code, 200)
        self.gateway.managed = lambda: True
        self.assertEqual((await self.client.post("/api/move/goto")).status_code, 409)
        for route in ("/api/move/stop", "/api/motors/set_mode/disabled", "/api/apps/stop-current-app"):
            self.assertEqual((await self.client.post(route, headers=headers)).status_code, 200)

    async def test_release_requires_idle_readback(self):
        control = "/api/sticky/control"
        await self.client.post(control, json={"owner": "desktop"})
        self.idle = False
        self.assertEqual((await self.client.post(control, json={"owner": None})).status_code, 409)
        self.assertEqual(self.gateway.owner, "desktop")
        self.idle = True
        self.assertEqual((await self.client.post(control, json={"owner": None})).status_code, 200)
        self.assertIsNone(self.gateway.owner)

    async def test_link_loss_during_claim(self):
        started = asyncio.Event()
        finish = asyncio.Event()

        async def readback():
            started.set()
            await finish.wait()
            return True

        self.gateway.confirm_idle = readback
        pending = asyncio.create_task(self.client.post("/api/sticky/control", json={"owner": "desktop"}))
        await asyncio.wait_for(started.wait(), 2)
        self.gateway.invalidate()
        finish.set()
        self.assertEqual((await pending).status_code, 409)
        self.assertIsNone(self.gateway.owner)

    def test_matching_firmware_and_app(self):
        from pathlib import Path
        root = Path(__file__).resolve().parents[1]
        for file in ("controller/src/tcp_serial.rs", "firmware/main/motion_wire.h"):
            self.assertIn(r'"STICKY-DXL/3\n"', (root / file).read_text(encoding="utf8"))
        for file in ("desktop/src/config/stickyPort.ts", "desktop/src-tauri/src/sticky_service.rs"):
            self.assertIn(f"= {DESKTOP_PORT};", (root / file).read_text(encoding="utf8"))

    async def test_single_loopback_socket(self):
        import uvicorn
        with patch("socket.socket") as factory, patch.object(uvicorn, "Server") as server:
            serve(self.gateway, DESKTOP_PORT)
            sock = factory.return_value.__enter__.return_value
            factory.assert_called_once()
            sock.bind.assert_called_once_with(("127.0.0.1", 18001))
            server.return_value.run.assert_called_once_with(sockets=[sock])


if __name__ == "__main__":
    unittest.main()

