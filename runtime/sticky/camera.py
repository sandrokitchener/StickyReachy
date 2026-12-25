"""One camera stream per desktop. Only the isolated 3.13 worker opens TLS."""
import asyncio
from contextlib import suppress
import hmac
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys

MAX_FRAME = 128 * 1024
HIDDEN = getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def frame_size(header):
    if len(header) != 4:
        raise EOFError
    size = int.from_bytes(header, 'big')
    if not 4 <= size <= MAX_FRAME:
        raise ValueError('No usable camera frame')
    return size


def relay_frames(conn, output):
    conn.sendall(b'CAM1')
    with conn.makefile('rb') as stream:
        while header := stream.read(4):
            size = frame_size(header)
            frame = stream.read(size)
            if len(frame) != size or not frame.startswith(b'\xff\xd8') or not frame.endswith(b'\xff\xd9'):
                raise ValueError('Incomplete JPEG')
            output.write(header + frame)
            output.flush()


def worker(address, source, key):
    if not getattr(ssl, 'HAS_PSK', False) or len(key) != 32:
        raise RuntimeError('Camera requires TLS PSK and a paired key')
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.maximum_version = ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    # Offer only the authenticated PSK cipher, with no certificate fallback.
    ctx.set_ciphers('PSK-AES128-GCM-SHA256')
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.set_psk_client_callback(lambda hint: ('reachy-video-v1', key))
    with socket.create_connection((address, 8095), timeout=5, source_address=(source, 0)) as sock:
        with ctx.wrap_socket(sock) as conn:
            relay_frames(conn, sys.stdout.buffer)


def worker_env():
    env = os.environ.copy()
    for name in ('PYTHONHOME', 'UV_INTERNAL__PYTHONHOME', 'PYTHONPATH', 'GST_PYTHONPATH_1_0',
                 'VIRTUAL_ENV', 'STICKS3_SERIAL_TOKEN', 'SSLKEYLOGFILE'):
        env.pop(name, None)
    return env


async def reap(process):
    if process.returncode is None:
        with suppress(ProcessLookupError):
            process.kill()
    await process.communicate()


async def camera_python():
    # The motor extension uses Python 3.12. Resolve a separate interpreter
    # only when a preview opens so closing it reaps the actual socket owner.
    if getattr(ssl, 'HAS_PSK', False):
        return sys.executable
    uv = os.getenv('STICKY_CAMERA_UV')
    if not uv:
        raise OSError('Missing camera runtime launcher')
    command = await asyncio.create_subprocess_exec(
        uv, 'run', '--no-project', '--isolated', '--python', '3.13',
        'python', '-I', '-c', 'import sys; sys.stdout.buffer.write(sys._base_executable.encode())',
        stdin=subprocess.DEVNULL, stdout=asyncio.subprocess.PIPE, creationflags=HIDDEN, env=worker_env(),
    )
    try:
        output, _ = await asyncio.wait_for(command.communicate(), 60)
    finally:
        if command.returncode is None:
            await reap(command)
    if command.returncode or not output.strip():
        raise OSError('Camera interpreter unavailable')
    return output.strip().decode()


async def preview(socket, revoked, address, source, motion_token):
    from starlette.websockets import WebSocketDisconnect

    process = None
    latest = asyncio.Queue(maxsize=1)
    acknowledged = asyncio.Event()
    acknowledged.set()

    async def capture():
        nonlocal process
        python = await camera_python()
        if revoked.is_set():
            return
        process = await asyncio.create_subprocess_exec(
            python, '-I', '-B', str(Path(__file__).resolve()), str(address), str(source),
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
            creationflags=HIDDEN, env=worker_env(),
        )
        # The worker gets only a domain-separated camera key via a private pipe.
        process.stdin.write(hmac.digest(motion_token.encode('ascii'), b'sticky-camera-v1', 'sha256'))
        await process.stdin.drain()
        process.stdin.close()
        while not revoked.is_set():
            async with asyncio.timeout(12):
                header = await process.stdout.readexactly(4)
                frame = await process.stdout.readexactly(frame_size(header))
            if latest.full():
                latest.get_nowait()
            latest.put_nowait(frame)

    async def forward():
        # One JPEG in flight. Keep only the newest frame while the webview
        # decodes the previous one. No browser commands go to the robot.
        while True:
            frame = await latest.get()
            if revoked.is_set():
                return
            acknowledged.clear()
            async with asyncio.timeout(12):
                await socket.send_bytes(frame)
                await acknowledged.wait()

    async def receive():
        while True:
            event = await socket.receive()
            if event['type'] == 'websocket.disconnect':
                raise WebSocketDisconnect
            if event.get('text') != 'next' or acknowledged.is_set():
                raise ValueError('Invalid camera acknowledgement')
            acknowledged.set()

    await socket.accept()
    tasks = [asyncio.create_task(coro) for coro in (capture(), forward(), receive(), revoked.wait())]
    try:
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in done:
            task.result()
        await socket.close(code=1000 if revoked.is_set() else 1011)
    except WebSocketDisconnect:
        return
    except (OSError, ValueError, EOFError):
        await socket.close(code=1011)
    finally:
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        if process is not None:
            await reap(process)


if __name__ == '__main__':
    try:
        worker(sys.argv[1], sys.argv[2], sys.stdin.buffer.read(32))
    except (OSError, ValueError, EOFError, RuntimeError):
        sys.exit(1)
