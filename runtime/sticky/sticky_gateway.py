"""Single loopback listener for the desktop. Local clients share this trust boundary."""
import asyncio
import json
import math
import re
import time

from starlette.requests import Request
from starlette.responses import JSONResponse
from starlette.websockets import WebSocket


CONTROL = '/api/sticky/control'
STATUS = '/api/sticky/status'
OBSERVE_WS = {'/api/move/ws/updates', '/api/state/ws/full'}
TARGET_WS = '/api/move/ws/set_target'
CONTROL_WS = {'/ws/sdk', TARGET_WS}
# Pollen's generic SDK socket also understands daemon updates, uploads, and
# operating-system volume changes. Keep those out of this simulator.
SDK_MESSAGES = {
    'task', 'set_target', 'set_head_joints', 'set_body_yaw', 'set_antennas',
    'set_full_target', 'goto_target', 'wake_up', 'goto_sleep', 'set_motor_mode',
    'set_torque', 'get_motor_mode', 'set_gravity_compensation', 'set_automatic_body_yaw',
    'get_state', 'get_version', 'get_hardware_id', 'get_tracked_face', 'set_head_tracking',
    'set_speech_offsets', 'set_wobbling', 'clear_incoming_audio', 'play_sound',
}
SDK_OBSERVE_MESSAGES = {'get_motor_mode', 'get_state', 'get_version', 'get_hardware_id', 'get_tracked_face'}
GET_PATHS = {
    '/api/daemon/status', '/api/daemon/hardware-id', '/api/daemon/robot-app-lock-status',
    '/api/apps/current-app-status', '/api/apps/list-available',
    '/api/apps/list-available/installed', '/api/apps/check-updates',
    '/api/move/running', '/api/motors/status',
    '/api/media/status', '/api/media/sounds', '/api/media/tracking/face',
    '/api/kinematics/info', '/api/kinematics/urdf', '/api/camera/specs',
    '/api/state/present_head_pose', '/api/state/present_body_yaw',
    '/api/state/present_antenna_joint_positions', '/api/state/full', '/api/state/doa',
    '/openapi.json',
}
POST_PATHS = {
    '/api/move/goto', '/api/move/set_target', '/api/move/stop',
    '/api/move/play/wake_up', '/api/move/play/goto_sleep',
    '/api/motors/set_mode/enabled', '/api/motors/set_mode/disabled',
    '/api/motors/set_mode/gravity_compensation',
    '/api/media/wobbling/enable', '/api/media/wobbling/disable',
    '/api/media/tracking/enable', '/api/media/tracking/disable',
    '/api/media/clear_incoming_audio', '/api/media/play_sound', '/api/media/stop_sound',
}
PHYSICAL_POST_PATHS = {
    '/api/move/goto', '/api/move/set_target', '/api/move/stop',
    '/api/move/play/wake_up', '/api/move/play/goto_sleep',
    '/api/motors/set_mode/enabled', '/api/motors/set_mode/disabled',
}
APP_JOB = re.compile(r'/api/apps/job-status/[a-zA-Z0-9_-]+')
APP_CHANGE = re.compile(r'/api/apps/(?:install|(?:update|remove)/[a-zA-Z0-9_][a-zA-Z0-9_.-]*)')
APP_START = re.compile(r'/api/apps/start-app/[a-zA-Z0-9_][a-zA-Z0-9_.-]*')
APP_STOP = '/api/apps/stop-current-app'
DESKTOP_ORIGINS = {b'http://tauri.localhost', b'https://tauri.localhost', b'tauri://localhost'}
DATASET = r'[A-Za-z0-9_-]+/[A-Za-z0-9_.-]+'
LIST_MOVES = re.compile('/api/move/recorded-move-datasets/list/' + DATASET)
PLAY_MOVE = re.compile('/api/move/play/recorded-move-dataset/' + DATASET + r'/[^/]+')
MESH = re.compile(r'/api/kinematics/stl/[\w.-]+\.stl')


def _unique_fields(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError
    return result


def sdk_allowed(event):
    try:
        message = json.loads(event.get('text', ''), object_pairs_hook=_unique_fields)
        return isinstance(message, dict) and message.get('type') in SDK_MESSAGES
    except (ValueError, TypeError, RecursionError):
        return False


async def requested_owner(scope, receive):
    data = bytearray()
    async for chunk in Request(scope, receive).stream():
        if len(data) + len(chunk) > 256:
            raise ValueError
        data.extend(chunk)
    obj = json.loads(data, object_pairs_hook=_unique_fields)
    if (not isinstance(obj, dict) or set(obj) != {'owner'}
            or obj['owner'] not in ('desktop', None)):
        raise ValueError
    return obj['owner']


async def target_frame(receive, revoked):
    """Wake an idle controller on release, even if it sends no more targets."""
    frame = asyncio.create_task(receive())
    changed = asyncio.create_task(revoked.wait())
    try:
        await asyncio.wait((frame, changed), return_when=asyncio.FIRST_COMPLETED)
    finally:
        frame.cancel()
        changed.cancel()
        await asyncio.gather(frame, changed, return_exceptions=True)
    return None if frame.cancelled() else frame.result()


class StickyGateway:
    """ASGI gate for a single local desktop session."""

    def __init__(self, app, desktop_port, *, ready, moving, managed, origin_regex,
                 transport='simulation', motion_state=None, move_running=None, confirm_idle=None, camera=None):
        if not 1 <= desktop_port <= 65535:
            raise ValueError('Invalid desktop port')
        self.app = app
        self.desktop_port = desktop_port
        self.ready = ready
        self.moving = moving
        self.managed = managed
        self.origins = re.compile(origin_regex)
        self.transport = transport
        self.motion_state = motion_state
        self.move_running = move_running
        self.confirm_idle = confirm_idle
        self.camera = camera
        self.camera_revoked = None
        self.owner = None
        self.writers = 0
        self.sdk_busy_until = 0.0
        self.revoked = asyncio.Event()

    def stop_camera(self):
        if self.camera_revoked is not None:
            self.camera_revoked.set()

    def invalidate(self):
        """Revoke every client after a physical link failure. No automatic reclaim."""
        self.owner = None
        self.stop_camera()
        self.sdk_busy_until = 0.0
        self.revoked.set()
        self.revoked = asyncio.Event()

    def control(self, client):
        return {'owner': self.owner, 'client': client}

    async def transfer(self, client, owner):
        if self.owner is not None and client != self.owner:
            return 'Control is held by another client'
        if self.owner is None and owner not in (None, client):
            return 'Clients can claim only their own role'
        if owner == self.owner:
            return None
        if self.writers or self.moving() or self.managed() or time.monotonic() < self.sdk_busy_until:
            return 'Control is busy'
        if self.confirm_idle:
            # Reserve across the physical readback. Stop and disable remain
            # available. Link loss must invalidate even an in-flight claim.
            revoked = self.revoked
            self.writers += 1
            try:
                idle = await self.confirm_idle()
            finally:
                self.writers -= 1
            if (not idle or revoked.is_set() or not self.ready() or self.writers
                    or self.moving() or self.managed()):
                return 'Disable motors and wait for the Stick to be idle'
        self.owner = owner
        if owner is None:
            self.stop_camera()
        self.revoked.set()
        self.revoked = asyncio.Event()
        return None

    async def __call__(self, scope, receive, send):
        if scope['type'] == 'lifespan':
            self.owner = None
            return await self.app(scope, receive, send)
        ws = scope['type'] == 'websocket'
        server = scope.get('server')
        client = 'desktop' if server and server[1] == self.desktop_port else None
        path, method = scope['path'], scope.get('method')

        async def reply(body, status=200):
            if ws:
                return await send({'type': 'websocket.close', 'code': 1008})
            response = JSONResponse(body, status_code=status, headers={'Cache-Control': 'no-store'})
            return await response(scope, receive, send)

        if not client or any(
            name.lower() == b'origin' and not self.origins.fullmatch(value.decode('latin1'))
            for name, value in scope['headers']
        ):
            return await reply({'detail': 'Invalid Sticky listener or origin'}, 403)
        if ws and path == '/api/sticky/camera':
            # Allow a preview before enabling, without acquiring motor control.
            # Only the installed webview may subscribe, never an app SDK socket.
            origins = [v for k, v in scope['headers'] if k.lower() == b'origin']
            if (len(origins) != 1 or origins[0] not in DESKTOP_ORIGINS or not self.camera
                    or self.camera_revoked is not None or self.owner not in (None, client)
                    or not self.ready() or self.managed()):
                return await reply({'detail': 'Preview unavailable'}, 403)
            self.camera_revoked = asyncio.Event()
            try:
                return await self.camera(WebSocket(scope, receive, send), self.camera_revoked)
            finally:
                self.camera_revoked = None
        if method == 'GET' and path == STATUS:
            data = {'protocol': 'sticky-reachy-v1', 'transport': self.transport,
                    'mode': 'interactive', 'connected': self.ready(), 'media': False}
            if self.transport == 'simulation':
                data['simulated'] = True
            if self.motion_state:
                data.update(self.motion_state())
            return await reply(data)
        if path == CONTROL and method in ('GET', 'POST'):
            if method == 'POST':
                try:
                    owner = await requested_owner(scope, receive)
                except ValueError:
                    return await reply({'detail': 'Expected one owner field'}, 400)
                if owner is not None and not self.ready():
                    return await reply({'detail': 'Desktop service unavailable'}, 503)
                error = await self.transfer(client, owner)
                if error:
                    return await reply({'detail': error, **self.control(client)}, 409)
            return await reply(self.control(client))
        if (ws and path in OBSERVE_WS) or (method == 'GET' and (
                path in GET_PATHS or APP_JOB.fullmatch(path) or LIST_MOVES.fullmatch(path) or MESH.fullmatch(path))):
            return await self.app(scope, receive, send)
        if method == 'POST' and (path == APP_STOP or APP_CHANGE.fullmatch(path) or APP_START.fullmatch(path)):
            # Installing and starting apps runs code on this PC. Restrict these
            # actions to requests from the packaged desktop webview.
            origins = [v for k, v in scope['headers'] if k.lower() == b'origin']
            if len(origins) != 1 or origins[0] not in DESKTOP_ORIGINS:
                return await reply({'detail': 'Use the installed desktop app'}, 403)
            if path != APP_STOP and self.managed():
                return await reply({'detail': 'Stop the running app first'}, 409)
            if APP_START.fullmatch(path) and (not self.ready() or self.owner != client
                    or (self.motion_state and not self.motion_state().get('motors_enabled'))
                    or self.writers or (self.move_running and self.move_running())
                    or time.monotonic() < self.sdk_busy_until):
                return await reply({'detail': 'Enable motors and finish the current move first'}, 409)
            if APP_START.fullmatch(path):
                self.stop_camera()
            return await self.app(scope, receive, send)
        posts = PHYSICAL_POST_PATHS if self.transport == 'sticks3' else POST_PATHS
        if not ((ws and path in CONTROL_WS) or
                (method == 'POST' and (path in posts or PLAY_MOVE.fullmatch(path)))):
            return await reply({'detail': 'Operation unavailable in Sticky Reachy'}, 403)
        safe_stop = method == 'POST' and path in ('/api/move/stop', '/api/motors/set_mode/disabled')
        enabling = path == '/api/motors/set_mode/enabled'
        if enabling and self.transport == 'sticks3':
            # Only the explicit desktop button authorizes an enable. Generic
            # SDK mode changes, startup and animation requests cannot do so.
            headers = dict(scope['headers'])
            if (headers.get(b'origin') not in DESKTOP_ORIGINS
                    or headers.get(b'x-sticky-action') != b'enable'):
                return await reply({'detail': 'Use Enable motors in Sticky Reachy'}, 403)
            if self.owner is None and self.ready():
                error = await self.transfer(client, client)
                if error:
                    return await reply({'detail': error}, 409)
        # A local Pollen app holds the app lock and uses its own SDK socket.
        # Do not give an existing desktop socket control when the lock changes.
        app_socket = ws and path == '/ws/sdk' and self.managed() and not any(
            key.lower() == b'origin' for key, _ in scope['headers'])
        if not safe_stop and (client != self.owner or (self.managed() and not app_socket)):
            return await reply({'detail': 'Control is busy', **self.control(client)}, 409)
        if not self.ready():
            return await reply({'detail': 'Desktop service unavailable'}, 503)
        if self.motion_state:
            state = self.motion_state()
            if enabling and (state.get('transport_error') or state.get('armed') or state.get('motors_enabled')):
                return await reply({'detail': 'Check the Stick status before enabling'}, 409)
            if not safe_stop and not enabling and not state.get('motors_enabled'):
                return await reply({'detail': 'Enable Sticky motors first'}, 409)
            if method == 'POST' and not safe_stop and self.move_running and (
                    self.writers or self.move_running() or time.monotonic() < self.sdk_busy_until):
                return await reply({'detail': 'Wait for the current move to finish'}, 409)

        revoked = self.revoked
        connecting = True

        async def guarded_receive():
            nonlocal connecting
            if path in CONTROL_WS and not connecting:
                # The desktop keeps its controller open even while idle.
                # Reserve during application of a frame, release only while
                # waiting for input. A transfer invalidates this connection
                # permanently, including immediate reacquisition.
                self.writers -= 1
                try:
                    event = await target_frame(receive, revoked)
                finally:
                    self.writers += 1
            else:
                event = await receive()
                connecting = False
            if event is not None and event['type'] == 'websocket.disconnect':
                return event
            if event is None or revoked.is_set() or (event['type'] == 'websocket.receive' and (
                    self.managed() != app_socket or not self.ready() or client != self.owner
                    or (self.motion_state and not self.motion_state().get('motors_enabled'))
                    or (path == TARGET_WS and self.move_running and self.move_running())
                    or (path == '/ws/sdk' and not sdk_allowed(event)))):
                await send({'type': 'websocket.close', 'code': 1008})
                return {'type': 'websocket.disconnect', 'code': 1008}
            if path == '/ws/sdk' and event['type'] == 'websocket.receive':
                message = json.loads(event['text'])
                kind = message['type']
                safe_stop = ((kind == 'set_torque' and message.get('on') is False and message.get('ids') is None)
                             or (kind == 'set_motor_mode' and message.get('mode') == 'disabled'))
                unsupported = self.transport == 'sticks3' and not safe_stop and kind in {
                    'set_torque', 'set_motor_mode', 'set_gravity_compensation'}
                if unsupported or (self.move_running and self.move_running() and not (safe_stop or kind in SDK_OBSERVE_MESSAGES)):
                    await send({'type': 'websocket.close', 'code': 1008})
                    return {'type': 'websocket.disconnect', 'code': 1008}
                if kind == 'task':
                    # Pollen schedules goto tasks after receiving the frame. Reserve
                    # control through their duration, including the scheduling gap.
                    req = message.get('req')
                    duration = req.get('duration') if isinstance(req, dict) else None
                    if (type(duration) not in (int, float) or not math.isfinite(duration)
                            or not 0 < duration <= 60):
                        await send({'type': 'websocket.close', 'code': 1008})
                        return {'type': 'websocket.disconnect', 'code': 1008}
                    self.sdk_busy_until = max(self.sdk_busy_until, time.monotonic() + duration + .25)
            return event

        # Reserve before handing off to FastAPI, even before it reads a POST
        # body or accepts a socket. Pollen registers move_tasks before the
        # recorded-move endpoint returns, covering the remainder of playback.
        self.writers += 1
        try:
            return await self.app(scope, guarded_receive if ws else receive, send)
        finally:
            self.writers -= 1
