"""Exercise the desktop gate without any USB device, network connection or robot."""
import asyncio
import hmac
import io
import re
import unittest
from unittest.mock import AsyncMock, Mock, patch

import httpx
from starlette.responses import JSONResponse

from sticky.sticky_gateway import StickyGateway
from sticky.sticky_motion_daemon import DESKTOP_PORT, serve
from sticky import camera


class TransportTests(unittest.TestCase):
    @patch.dict('os.environ', {})
    def test_negotiate_and_fall_back(self):
        import os
        from types import SimpleNamespace
        from sticky.sticky_motion_daemon import configure_transport, antenna_warning
        controller = SimpleNamespace(MOTION_HOLD=1, ANTENNA_ISOLATION=1)
        status = dict(motion_protocol=3, motion_hold=True, antenna_isolation=1,
                      sleep_hold=1, antenna_jitter=1)
        configure_transport(status, controller)
        self.assertEqual(os.environ['STICKS3_HOLD'], '1')
        self.assertEqual(os.environ['STICKS3_ANTENNA_ISOLATION'], '1')
        self.assertEqual(os.environ['STICKS3_SLEEP_HOLD'], '1')
        self.assertEqual(os.environ['STICKS3_ANTENNA_JITTER'], '1')
        configure_transport(dict(motion_protocol=3, motion_hold=True, antenna_isolation=1), controller)
        self.assertEqual(os.environ['STICKS3_HOLD'], '1')
        self.assertNotIn('STICKS3_SLEEP_HOLD', os.environ)
        self.assertNotIn('STICKS3_ANTENNA_JITTER', os.environ)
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

    async def test_camera_is_desktop_only_and_releases_without_torque(self):
        started = asyncio.Event()

        async def preview(socket, revoked):
            await socket.accept()
            started.set()
            await revoked.wait()
            await socket.close()

        async def subscribe(headers, port=DESKTOP_PORT):
            scope = dict(type='websocket', path='/api/sticky/camera', headers=headers,
                         server=('127.0.0.1', port))
            send = AsyncMock()
            await self.gateway(scope, AsyncMock(return_value={'type': 'websocket.connect'}), send)
            return send.await_args.args[0]['code']

        headers = [(b'origin', b'http://tauri.localhost')]
        self.gateway.origins = re.compile('http://tauri.localhost|http://localhost')
        self.assertEqual(await subscribe(headers), 1008)  # no preview support
        self.gateway.camera = preview
        for bad in ([], headers * 2, [(b'origin', b'http://localhost')], [(b'origin', b'https://other.invalid')]):
            self.assertEqual(await subscribe(bad), 1008)
        self.assertEqual(await subscribe(headers, 9999), 1008)
        self.gateway.managed = lambda: True
        self.assertEqual(await subscribe(headers), 1008)
        self.gateway.managed = lambda: False
        for release in (True, False):
            started.clear()
            stream = asyncio.create_task(subscribe(headers))
            await asyncio.wait_for(started.wait(), 2)
            self.assertIsNone(self.gateway.owner)
            self.assertEqual(await subscribe(headers), 1008)
            self.assertIsNone(await self.gateway.transfer('desktop', 'desktop'))
            self.assertFalse(self.gateway.camera_revoked.is_set())
            if release:
                self.assertIsNone(await self.gateway.transfer('desktop', None))
            else:
                self.gateway.invalidate()
            self.assertEqual(await asyncio.wait_for(stream, 2), 1000)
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


class CameraTests(unittest.IsolatedAsyncioTestCase):
    def test_worker_bounds_and_checks_jpegs(self):
        conn = Mock()
        frame = b'\x00\x00\x00\x05\xff\xd8a\xff\xd9'
        conn.makefile.return_value = io.BytesIO(frame * 2)
        output = io.BytesIO()
        camera.relay_frames(conn, output)
        self.assertEqual(output.getvalue(), frame * 2)
        conn.sendall.assert_called_once_with(b'CAM1')
        for invalid in (frame[:3], frame[:-1], frame[:-1] + b'x', bytes(4),
                        (camera.MAX_FRAME + 1).to_bytes(4, 'big')):
            conn.makefile.return_value = io.BytesIO(invalid)
            with self.assertRaises((EOFError, ValueError)):
                camera.relay_frames(conn, output)
        self.assertEqual(output.getvalue(), frame * 2)

    async def test_preview_drops_stale_frames_and_closes_worker(self):
        from types import SimpleNamespace

        stream = asyncio.StreamReader()
        proc = SimpleNamespace(stdin=Mock(drain=AsyncMock()), stdout=stream, returncode=None,
                               kill=Mock(), communicate=AsyncMock())
        incoming, outgoing = asyncio.Queue(), asyncio.Queue()
        ws = SimpleNamespace(accept=AsyncMock(), close=AsyncMock(), send_bytes=outgoing.put,
                             receive=incoming.get)
        revoked = asyncio.Event()
        token = 'synthetic-motion-token'

        def frame(byte):
            return b'\x00\x00\x00\x05\xff\xd8' + byte + b'\xff\xd9'

        with patch.object(camera, 'camera_python', return_value='python'), \
                patch('asyncio.create_subprocess_exec', return_value=proc) as spawn:
            task = asyncio.create_task(camera.preview(ws, revoked, 'target', 'source', token))
            stream.feed_data(frame(b'a'))
            self.assertEqual(await asyncio.wait_for(outgoing.get(), 2), frame(b'a')[4:])
            self.assertNotIn(token, str(spawn.call_args))
            proc.stdin.write.assert_called_once_with(hmac.digest(token.encode(), b'sticky-camera-v1', 'sha256'))
            stream.feed_data(frame(b'b') + frame(b'c'))
            await asyncio.sleep(0)
            self.assertTrue(outgoing.empty())
            await incoming.put(dict(type='websocket.receive', text='next'))
            self.assertEqual(await asyncio.wait_for(outgoing.get(), 2), frame(b'c')[4:])
            revoked.set()
            await asyncio.wait_for(task, 2)
            ws.close.assert_awaited_once_with(code=1000)
            proc.kill.assert_called_once()
            proc.communicate.assert_awaited_once()


if __name__ == "__main__":
    unittest.main()

