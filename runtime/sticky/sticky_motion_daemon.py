"""Windows launcher for a provisioned StickS3 motion relay.

Discovery and HTTP checks are read-only. Starting this process opens one
authenticated Pollen transport. An explicit desktop enable requests a verified
preload. A remains the physical stop. A link failure latches the launcher offline.
"""
import argparse
import asyncio
from contextlib import asynccontextmanager, suppress
from dataclasses import dataclass, field
from importlib.metadata import version
import http.client
import ipaddress
import json
import logging
import math
import os
from pathlib import Path
import re
import sys
import time

from .lan_diagnostics import discover
from .sticky_gateway import StickyGateway

LOG = logging.getLogger(__name__)
HOST = '127.0.0.1'
DESKTOP_PORT = 18001
IDS = tuple(range(10, 19))
MAC = re.compile(r'(?:[a-f0-9]{2}:){5}[a-f0-9]{2}')
RECORDED_MOVE_ENTRY_SECONDS = 6.0
RELAY_FAILURES = {
    'wire_expired': 'The Stick rejected a command with an expired timestamp.',
    'wire_future': 'The PC and Stick disagreed about a command timestamp.',
    'dispatch_expired': 'A command expired while waiting for the Stick motor bus.',
    'enable_guard': 'The Stick rejected motor enable at its final safety check.',
    'usb_tx_timeout': 'The Stick timed out sending to the Reachy over USB.',
    'usb_rx_timeout': 'The Stick timed out waiting for a Reachy motor reply.',
    'usb_rx_malformed': 'The Stick received an invalid Reachy motor reply.',
    'usb_disconnect': 'The Stick lost its USB connection to the Reachy.',
    'link': 'The Stick lost its Wi-Fi association or USB connection.',
    'key': 'The StickÃ¢â‚¬â„¢s A button cancelled the motion session.',
    'policy': 'A Stick motor safety check rejected a command.',
    'wire_header': 'The motor connection closed while the Stick was waiting for a command.',
}
ENABLE_FAILURES = {
    'initial_config': 'The initial drive or position mode check failed',
    'initial_feedback': 'The Stick could not read the initial motor positions',
    'initial_torque': 'Unexpected torque at the initial position check',
    'initial_range': 'The resting position exceeded a configured limit',
    'preload_request': 'The resting position differed from the requested starting pose',
    'preload_policy': 'The Stick rejected the starting pose during authorization',
    'preload_age': 'The starting pose command arrived too late',
    'preload_usb': 'USB delivery of the starting pose failed',
    'preload_config': 'The motor configuration check failed during preload',
    'preload_health': 'The motor health check failed during preload',
    'preload_torque': 'Unexpected torque during preload',
    'preload_feedback': 'The Stick could not read back the starting pose',
    'preload_voltage': 'Motor voltage was outside the allowed range during preload',
    'preload_temp': 'Motor temperature was outside the allowed range during preload',
    'preload_goal': 'The stored goal differed from the requested starting pose',
    'preload_present': 'The measured position changed during preload',
    'preload_pwm': 'The Stick could not verify the PWM setting during preload',
    'preload_watchdog': 'The Stick could not verify the watchdog during preload',
    'pre_config': 'The watchdog, PWM or motor mode check failed before torque-on',
    'pre_health': 'A motor health reading failed before torque-on',
    'pre_feedback': 'The Stick could not read the goal or position before torque-on',
    'pre_torque': 'Unexpected torque state before motor enable',
    'pre_goal': 'The saved goal and motor goal differed before torque-on',
    'pre_present': 'The motor position differed from the saved pose before torque-on',
    'pre_policy': 'The Stick rejected motor enable during its authorization check',
    'preload_lease': 'The pose preload expired before torque-on',
    'enable_age': 'The motor-enable command expired before torque-on',
    'enable_usb': 'The Stick did not confirm delivery of motor enable over USB',
    'post_feedback': 'The Stick could not read back the motors after enabling torque',
    'post_torque': 'Unexpected torque state during verification after enable',
    'post_goal': 'The saved goal and motor goal differed after enabling torque',
    'post_present': 'The motor position differed from the saved pose after enabling torque',
    'post_lease': 'The motion lease expired during motor-enable verification',
}


class StickyStatusError(RuntimeError):
    """A status mismatch with a safe, field-name-only diagnostic."""


@dataclass(frozen=True)
class Access:
    http_token: str = field(repr=False)
    dxl_token: str = field(repr=False)
    motion_token: str = field(repr=False)


def load_access(path):
    data = json.loads(path.read_text(encoding='ascii'))
    if not isinstance(data, dict):
        raise ValueError('Invalid private relay credentials')
    tokens = [data.get(key) for key in ('http_token', 'dxl_token', 'motion_token')]
    if any(not isinstance(t, str) or not 32 <= len(t) <= 128
           or any(ord(c) <= 32 or ord(c) >= 127 for c in t) for t in tokens):
        raise ValueError('Invalid private relay credentials')
    if len(set(tokens)) != 3:
        raise ValueError('Relay credentials must be distinct')
    return Access(*tokens)


def read_endpoint(address, interface, token, path):
    if path not in ('/status', '/torque', '/faults'):
        raise ValueError('Unsupported diagnostic')
    conn = http.client.HTTPConnection(str(address), 8080, timeout=10,
                                      source_address=(str(interface.ip), 0))
    try:
        conn.request('GET', path, headers={'Authorization': f'Bearer {token}'})
        response = conn.getresponse()
        body = response.read(16385)
        if response.status != 200 or len(body) > 16384:
            raise RuntimeError(f'Stick {path} unavailable')
        if response.length:
            raise http.client.IncompleteRead(body, response.length)
        data = json.loads(body)
        if not isinstance(data, dict):
            raise RuntimeError(f'Invalid Stick {path} response')
        return data
    finally:
        conn.close()


def validate_status(status, address, mac, *, session, waiting_for_usb=False):
    expected = {'network_mode': 'station', 'station_ip': str(address), 'station_mac': mac,
                'usb_connected': True, 'motor_only': True, 'dxl_tcp_motion': True,
                'read_only': False, 'motion_session': session, 'motion_stop_pending': False}
    invalid = [key for key, value in expected.items()
               if type(status.get(key)) is not type(value) or status.get(key) != value]
    invalid += [key for key in ('motion_armed', 'motion_active') if type(status.get(key)) is not bool]
    if waiting_for_usb and invalid == ['usb_connected'] and status.get('usb_connected') is False:
        invalid.clear()
    if invalid:
        raise StickyStatusError('invalid fields: ' + ', '.join(invalid))
    if not session and (status['motion_armed'] or status['motion_active']):
        raise StickyStatusError('existing motion authorization')
    return status


def wait_for_dock(address, interface, token, mac):
    """Allow a cold dock to finish USB enumeration before the first session."""
    deadline = time.monotonic() + 40
    while True:
        status = read_endpoint(address, interface, token, '/status')
        validate_status(status, address, mac, session=False, waiting_for_usb=True)
        if status['usb_connected']:
            return
        if time.monotonic() >= deadline:
            raise TimeoutError('The powered dock did not detect Reachy')
        time.sleep(1)


def last_session_failure(status, previous, address, mac):
    if (not status or not previous or status.get('station_ip') != str(address)
            or status.get('station_mac') != mac or status.get('motion_session') is not False):
        return None
    failure = status.get('motion_failure')
    if not isinstance(failure, dict) or not isinstance(failure.get('stage'), str):
        return None
    reported, last_healthy, now = failure.get('at_ms'), previous.get('uptime_ms'), status.get('uptime_ms')
    if any(type(value) is not int or not 0 <= value < 2**32 for value in (reported, last_healthy, now)):
        return None
    # Uptime uses the Stick's wrapping 32-bit clock. Disregard an older or future receipt.
    elapsed = (now - last_healthy) % 2**32
    if elapsed >= 2**31 or (reported - last_healthy) % 2**32 > elapsed:
        return None
    check = failure.get('enable_check')
    if isinstance(check, str) and check in ENABLE_FAILURES:
        reason = ENABLE_FAILURES[check]
        motor, delta = failure.get('mismatch_id'), failure.get('delta_ticks')
        if type(motor) is int and motor in IDS:
            reason += f' on motor {motor}'
            if (check in ('pre_goal', 'pre_present', 'post_goal', 'post_present',
                          'preload_request', 'preload_goal', 'preload_present')
                    and type(delta) is int and -4095 <= delta <= 4095):
                reason += f' ({delta:+d} ticks)'
        return reason + '.'
    stage = failure['stage']
    return RELAY_FAILURES.get(stage)


def require_torque_off(data):
    rows = data.get('motors')
    if (data.get('all_off') is not True or not isinstance(rows, list) or len(rows) != 9
            or any(not isinstance(row, dict) or row.get('id') != mid
                   or type(row.get('torque')) is not int or row['torque'] != 0
                   or type(row.get('alert')) is not bool for mid, row in zip(IDS, rows))):
        raise RuntimeError('Cannot independently confirm all nine motors torque off')


def require_healthy_faults(data):
    rows = data.get('faults')
    if not isinstance(rows, list) or len(rows) != 9:
        raise RuntimeError('Incomplete Stick fault report')
    for mid, row in zip(IDS, rows):
        if (not isinstance(row, dict) or row.get('id') != mid
                or row.get('error') is not None or row.get('telemetry_error') is not None
                or type(row.get('hardware_error_status')) is not int
                or row['hardware_error_status'] not in (0, 1)
                or type(row.get('input_voltage_decivolts')) is not int
                or not 68 <= row['input_voltage_decivolts'] <= 76
                or type(row.get('temperature_c')) is not int
                or not 0 < row['temperature_c'] <= 45):
            raise RuntimeError(f'Motor {mid} failed the read-only health check')


def configure_transport(status, controller):
    # A saved pairing may still be running the original /3 firmware.
    for key in ('STICKS3_LOCAL_LOOP', 'STICKS3_HOLD', 'STICKS3_SLEEP_HOLD',
                'STICKS3_ANTENNA_ISOLATION', 'STICKS3_ANTENNA_JITTER'):
        os.environ.pop(key, None)
    if (status.get('motion_protocol') != 3 or status.get('motion_hold') is not True
            or getattr(controller, 'MOTION_HOLD', None) != 1):
        return
    os.environ['STICKS3_LOCAL_LOOP'] = '3'
    os.environ['STICKS3_HOLD'] = '1'
    if status.get('sleep_hold') == 1:
        os.environ['STICKS3_SLEEP_HOLD'] = '1'
    if (status.get('antenna_isolation') == 1
            and getattr(controller, 'ANTENNA_ISOLATION', None) == 1):
        os.environ['STICKS3_ANTENNA_ISOLATION'] = '1'
        if status.get('antenna_jitter') == 1:
            os.environ['STICKS3_ANTENNA_JITTER'] = '1'


def antenna_warning(positions, *, isolation=False):
    # The native controller reports signed XL330 angles relative to tick 2048.
    # Consume existing cached feedback only. Never wrap or clamp a starting goal.
    if any(not -math.pi <= angle < math.pi
           and not (isolation and math.isfinite(angle)
                    and round(angle * 2048 / math.pi + 2048) in (-1, 4096))
           for angle in positions):
        return ('An antenna crossed its single-turn limit. With motors off, position the antennas '
                'halfway up and cycle Reachy motor power before enabling.')
    return None


# ID 10 (body) and the six coupled Stewart joints, in the same order as
# the firmware's calibrated registers. Never clip individual Stewart arms.
HEAD_LIMITS = ((0, 4095), (1502, 2958), (1138, 2844), (1502, 2958),
               (1138, 2594), (1252, 2958), (1138, 2594))


def fit_recording(move, kinematics):
    """Keep original timing and reachable samples. Work on a per-play copy."""
    from copy import copy
    import numpy as np
    from reachy_mini.motion.recorded_move import linear_pose_interpolation

    neutral = np.eye(4)
    step = math.tau / 4096

    def reachable(pose, yaw):
        joints = kinematics.ik(pose, body_yaw=yaw)
        return joints is not None and len(joints) == 7 and all(
            lo <= (angle + math.pi) / step < hi + 1
            for angle, (lo, hi) in zip(joints, HEAD_LIMITS))

    def evaluate(t):
        head, ears, yaw = move.evaluate(min(t, math.nextafter(move.timestamps[-1], 0.0)))
        if not (np.isfinite(head).all() and np.isfinite(ears).all() and math.isfinite(yaw)):
            raise ValueError('Non-finite recorded target')
        if not reachable(head, yaw):
            # Move the entire pose toward neutral along one continuous path,
            # including body yaw. Each candidate must satisfy all seven axes.
            low, high = 0.0, 1.0
            best = neutral
            for _ in range(10):
                amount = (low + high) / 2
                candidate = linear_pose_interpolation(neutral, head, amount)
                if reachable(candidate, yaw * amount):
                    best, low = candidate, amount
                else:
                    high = amount
            if not low and not reachable(neutral, 0.0):
                raise ValueError('Neutral pose unavailable')
            head, yaw = best, yaw * low
        if np.any(ears < -math.pi) or np.any(ears >= math.pi):
            ears = np.clip(ears, -math.pi, math.pi - step)
        return head, ears, yaw

    fitted = copy(move)
    fitted.evaluate = evaluate
    return fitted


def configure_recorded_move_entry(backend):
    from reachy_mini.motion.recorded_move import RecordedMove

    play_move = backend.play_move

    async def play_with_entry(move, play_frequency=100.0, initial_goto_duration=0.0,
                              audio_lead_s=0.0, cancel_token=None):
        if isinstance(move, RecordedMove):
            move = fit_recording(move, backend.head_kinematics)
            # The stock REST route begins at the recorded pose immediately.
            # Use Pollen's measured-pose, min-jerk entry on the physical relay.
            initial_goto_duration = max(initial_goto_duration, RECORDED_MOVE_ENTRY_SECONDS)
        return await play_move(move, play_frequency=play_frequency,
                               initial_goto_duration=initial_goto_duration,
                               audio_lead_s=audio_lead_s, cancel_token=cancel_token)

    backend.play_move = play_with_entry


def build_app(factory, args, address, mac, access, interface, *, reader=read_endpoint,
              desktop_port=DESKTOP_PORT, transport_port=8081):
    from reachy_mini.daemon.app.main import CORS_ORIGIN_REGEX
    from reachy_mini.daemon.app.routers import move
    from starlette.middleware.cors import CORSMiddleware

    locator = f'sticky-motion://{address}:{transport_port}'
    app = factory(args)
    daemon = app.state.daemon
    from .app_runner import configure_launcher
    app.state.startup_app_antenna_watcher_task = None
    configure_launcher(app.state.app_manager, desktop_port)
    original_setup = daemon._setup_backend
    state = {'healthy': False, 'status': None, 'transport_error': None}
    stop_task = None

    def guarded_setup(**options):
        if (options.get('serialport') != locator or options.get('sim') is not False
                or options.get('mockup_sim') is not False):
            raise RuntimeError('Only the discovered Sticky motion transport is permitted')
        options['reflash_motors_on_start'] = False
        options['hardware_config_filepath'] = None
        backend = original_setup(**options)
        # Pollen 1.9.0 otherwise queues up to 18 individual register reads in
        # one burst each second. Sticky checks faults before opening the
        # session, again on motor preparation, and independently on the Stick
        # during motion. Avoid competing with its 50 Hz position stream.
        if (not hasattr(backend, 'hardware_error_check_period')
                or not callable(getattr(backend, 'read_hardware_errors', None))):
            raise RuntimeError('Unsupported Pollen hardware monitoring interface')
        backend.hardware_error_check_period = float('inf')
        configure_recorded_move_entry(backend)
        return backend

    daemon._setup_backend = guarded_setup

    def ready():
        backend = daemon.backend
        if not state['healthy'] or backend is None or not backend.ready.is_set():
            return False
        status = daemon.status()
        return (getattr(status.state, 'value', status.state) == 'running' and not status.error
                and status.backend_status is not None and not status.backend_status.error)

    def motion_state():
        status = state['status'] or {}
        backend = daemon.backend
        enabled = False
        if state['healthy'] and backend is not None and status.get('motion_active') is True:
            mode = backend.get_motor_control_mode()
            enabled = getattr(mode, 'value', mode) == 'enabled'
        problem = state['transport_error']
        if state['healthy'] and backend is not None and not status.get('motion_active'):
            try:
                problem = antenna_warning(
                    backend.c.get_last_position().antennas,
                    isolation=os.getenv('STICKS3_ANTENNA_ISOLATION') == '1')
            except RuntimeError:
                problem = 'Motor feedback unavailable. Wait for the Stick connection.'
        return {'armed': status.get('motion_armed') is True and not problem,
                'motors_enabled': status.get('motion_active') is True and enabled,
                'camera_state': status.get('camera_state'),
                'motion_paused': status.get('motion_paused') is True,
                'passive_antennas': status.get('passive_antennas', 0),
                **({'transport_error': problem} if problem else {})}

    def move_running():
        return bool(move.move_tasks or getattr(daemon.backend, 'is_move_running', False))

    async def read(path):
        return await asyncio.to_thread(reader, address, interface, access.http_token, path)

    async def checked(session):
        return validate_status(await read('/status'), address, mac, session=session)

    def control_busy():
        backend = daemon.backend
        status = state['status']
        if (backend is None or not status or status['motion_armed'] or status.get('motion_arm_pending')
                or status['motion_active'] or move_running()):
            return True
        mode = backend.get_motor_control_mode()
        return getattr(mode, 'value', mode) != 'disabled'

    async def confirm_idle():
        # Pollen changes its mode when a command is queued. A read through
        # that same queue completes after any pending enable/disable and the
        # Stick's nine-motor check. Never use the UI poll as an off receipt.
        controller = daemon.backend.c
        if controller is None:
            return False
        try:
            async with asyncio.timeout(2):
                if not await asyncio.to_thread(controller.relay_idle):
                    return False
                status = await checked(True)
        except (OSError, RuntimeError, ValueError, http.client.HTTPException):
            return False
        return not (status['motion_armed'] or status['motion_active'] or status.get('motion_arm_pending'))

    async def camera(socket, revoked):
        from .camera import preview
        status = state['status'] or {}
        if status.get('camera_state') not in ('ready', 'open_failed', 'start_failed', 'timeout'):
            return await socket.close(code=1008)
        await preview(socket, revoked, address, interface.ip, access.motion_token)

    gateway = StickyGateway(app, desktop_port, ready=ready,
                            moving=control_busy, confirm_idle=confirm_idle,
                            managed=lambda: daemon.robot_app_lock.status().state.value != 'free',
                            origin_regex=CORS_ORIGIN_REGEX, transport='sticks3',
                            motion_state=motion_state, move_running=move_running, camera=camera)

    async def stop_daemon():
        nonlocal stop_task
        if stop_task is None:
            # Pollen 1.9.0 with media and sleep disabled still synchronously
            # joins the backend (up to 5 s) and closes the native controller.
            # Keep the disconnected status and ownership routes responsive.
            def stop_backend():
                asyncio.run(daemon.stop(goto_sleep_on_stop=False))

            stop_task = asyncio.create_task(asyncio.to_thread(stop_backend))
        # Lifespan shutdown may cancel watch() during cleanup. Wait for
        # that same close before reading torque, even in that case.
        await asyncio.shield(stop_task)

    async def watch():
        while True:
            await asyncio.sleep(.5)
            stage = 'status read'
            status = None
            previous = state['status']
            try:
                status = await read('/status')
                stage = 'status validation'
                state['status'] = validate_status(status, address, mac, session=True)
                stage = 'Pollen readiness'
                if not ready():
                    raise RuntimeError('Pollen backend unavailable')
                if gateway.camera_revoked is not None and gateway.managed():
                    gateway.stop_camera()
            except Exception as exc:
                if (stage == 'status read' and isinstance(exc, (OSError, http.client.IncompleteRead)) and previous
                        and previous.get('motion_active') is True and previous.get('hold_session') is True
                        and os.getenv('STICKS3_HOLD') == '1' and ready()):
                    # The authenticated native connection owns recovery.
                    continue
                state['healthy'] = False
                state['status'] = None
                reason = last_session_failure(status, previous, address, mac)
                state['transport_error'] = (reason or {
                    'status read': 'The Stick stopped answering status checks.',
                    'status validation': 'The Stick ended the motion session.',
                    'Pollen readiness': 'The Windows motor controller stopped responding.',
                }[stage])
                gateway.invalidate()
                detail = str(exc) if isinstance(exc, StickyStatusError) else type(exc).__name__
                LOG.error('Sticky link lost at %s (%s). %s Control revoked; reconnect and click Enable motors.',
                          stage, detail, state['transport_error'])
                tasks = list(move.move_tasks.values())
                for task in tasks:
                    task.cancel()
                if tasks:
                    await asyncio.gather(*tasks, return_exceptions=True)
                try:
                    await stop_daemon()
                except Exception:
                    LOG.exception('Sticky daemon shutdown failed after link loss')
                if app.state.app_manager.is_app_running():
                    try:
                        await app.state.app_manager.stop_current_app()
                    except Exception:
                        LOG.exception('Could not stop the app after losing the Stick')
                return

    @asynccontextmanager
    async def lifespan(_app):
        watcher = None
        try:
            import reachy_mini_motor_controller
            configure_transport(await checked(False), reachy_mini_motor_controller)
            require_torque_off(await read('/torque'))
            require_healthy_faults(await read('/faults'))
            # The native controller consumes the credentials at construction.
            # Never pass them on to app installers or launched applications.
            os.environ['STICKS3_SERIAL_TOKEN'] = access.motion_token
            os.environ['STICKS3_MOTION_TARGET'] = f'{address}:{transport_port}'
            try:
                await daemon.start(sim=False, mockup_sim=False, serialport=locator,
                                   headless=True, use_audio=False, wake_up_on_start=False,
                                   hardware_config_filepath=None)
            finally:
                os.environ.pop('STICKS3_SERIAL_TOKEN', None)
                os.environ.pop('STICKS3_MOTION_TARGET', None)
            if daemon.backend is None or not daemon.backend.ready.is_set():
                raise RuntimeError('Pollen backend did not start')
            # Two Sync Reads on the authenticated controller connection.
            if not await asyncio.to_thread(daemon.backend.c.relay_idle):
                raise RuntimeError('Expected torque and watchdog registers off on all nine motors')
            state['status'] = await checked(True)
            if state['status']['motion_armed'] or state['status']['motion_active']:
                raise RuntimeError('Unexpected motion authorization at startup')
            state['healthy'] = True
            watcher = asyncio.create_task(watch())
            yield
        finally:
            state['healthy'] = False
            gateway.invalidate()
            if watcher:
                watcher.cancel()
                with suppress(asyncio.CancelledError):
                    await watcher
            tasks = list(move.move_tasks.values())
            for task in tasks:
                task.cancel()
            if tasks:
                await asyncio.gather(*tasks, return_exceptions=True)
            # Stopping the motors must never wait for a third-party process.
            try:
                await stop_daemon()
            finally:
                await app.state.app_manager.close()
            try:
                require_torque_off(await read('/torque'))
                LOG.info('All nine motor torque-off registers verified at shutdown')
            except Exception:
                LOG.error('Shutdown torque-off could not be independently verified')

    app.router.lifespan_context = lifespan
    return CORSMiddleware(gateway, allow_origin_regex=CORS_ORIGIN_REGEX,
                          allow_methods=['GET', 'POST'], allow_headers=['*'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--interface', type=ipaddress.IPv4Interface)
    parser.add_argument('--mac')
    parser.add_argument('--credentials', type=Path)
    parser.add_argument('--profile', type=Path)
    parser.add_argument('--extension-dir', type=Path, required=True)
    parser.add_argument('--stop-on-stdin', action='store_true')
    args = parser.parse_args()
    explicit = (args.interface, args.mac, args.credentials)
    if args.profile:
        if any(value is not None for value in explicit):
            parser.error('Use the private profile or specify interface, MAC and credentials')
        try:
            profile = json.loads(args.profile.read_text(encoding='utf-8-sig'))
            if not isinstance(profile, dict) or not isinstance(profile.get('mac'), str):
                raise ValueError('Invalid Stick profile')
            args.interface = ipaddress.IPv4Interface(profile['interface'])
            args.mac = profile['mac']
            args.credentials = args.profile
        except (KeyError, TypeError, OSError, ValueError):
            parser.exit(1, 'The private Sticky profile is missing its LAN interface or Stick MAC.\n')
    elif any(value is None for value in explicit):
        parser.error('Supply a private profile or all of interface, MAC and credentials')
    mac = args.mac.lower().replace('-', ':')
    try:
        if not MAC.fullmatch(mac) or not args.interface.ip.is_private:
            raise ValueError('Invalid private interface or station MAC')
        access = load_access(args.credentials)
        isolated = args.extension_dir.resolve(strict=True)
        address = discover(args.interface, mac, access.dxl_token.encode('ascii'), timeout=30)
        if not address.is_private or address not in args.interface.network:
            raise ValueError('Discovered address is outside the selected private LAN')
        wait_for_dock(address, args.interface, access.http_token, mac)
    except (OSError, ValueError, RuntimeError):
        parser.exit(1, 'Sticky discovery or validation failed. Check the private configuration and LAN.\n')
    if version('reachy-mini') != '1.9.0':
        parser.exit(1, 'Sticky requires Pollen Reachy Mini 1.9.0.\n')
    # Public catalog queries use the app's own login, never a developer's
    # global CLI credentials. Pollen still reads cached moves locally first.
    profile_dir = args.credentials.resolve().parent
    if (profile_dir / 'uv.exe').is_file():
        os.environ['PATH'] = str(profile_dir) + os.pathsep + os.environ.get('PATH', '')
    os.environ.pop('HF_TOKEN', None)
    os.environ.pop('HUGGING_FACE_HUB_TOKEN', None)
    os.environ['HF_TOKEN_PATH'] = str(profile_dir / 'hf-token')
    os.environ['HF_HUB_DISABLE_IMPLICIT_TOKEN'] = '1'
    sys.path.insert(0, str(isolated))
    import reachy_mini_motor_controller
    if not Path(reachy_mini_motor_controller.__file__).resolve().is_relative_to(isolated):
        raise RuntimeError('Private motor controller was not selected')
    from reachy_mini.daemon.app.main import Args, create_app
    desktop_port = DESKTOP_PORT
    settings = Args(autostart=False, desktop_app_daemon=True, no_media=True, headless=True,
                    wake_up_on_start=False, goto_sleep_on_stop=False,
                    preload_datasets=False, dataset_update_interval_hours=0,
                    hardware_config_filepath=None, fastapi_host=HOST, fastapi_port=desktop_port)
    app = build_app(create_app, settings, address, mac, access, args.interface, desktop_port=desktop_port)
    serve(app, desktop_port, stop_on_stdin=args.stop_on_stdin)


def serve(app, port, *, stop_on_stdin=False):
    import socket
    import uvicorn
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        sock.bind((HOST, port))
        server = uvicorn.Server(uvicorn.Config(app, host=HOST, port=port, workers=1,
                                               proxy_headers=False, lifespan='on'))
        if stop_on_stdin:
            from threading import Thread

            def stop_when_parent_closes():
                try:
                    os.read(sys.stdin.fileno(), 1)
                except OSError:
                    pass
                server.should_exit = True

            Thread(target=stop_when_parent_closes, daemon=True).start()
        server.run(sockets=[sock])
        if not server.started:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
