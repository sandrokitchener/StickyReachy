"""Check the staged Rust controller against a paired, in-memory firmware bus.

Only a local ephemeral TCP listener is used. No device, saved pairing, SDK,
camera, or running desktop service is required.
"""
import argparse
import ctypes as C
import hmac
import importlib.util
import multiprocessing
import os
from pathlib import Path
import secrets
import socket
import struct
import time


HELLO = b"STICKY-DXL/4\n"
CLOCK = C.CFUNCTYPE(C.c_uint32, C.c_void_p)
# Synthetic rest poses. During the first two preloads an antenna drifts
# one tick after the desktop sample. Change sides, then restore both.
REST = (2030, 1412, 2860, 1840, 2240, 1248, 2650)
CYCLES = [
    (REST + (1, 2130), REST + (0, 2130), 0x17F),
    (REST + (1840, 4094), REST + (1840, 4095), 0x0FF),
    (REST + (1840, 2130), REST + (1840, 2130), 0x1FF),
]


def run_controller(extension, port, token):
    # Isolate the native extension in a child. Its synchronous calls hold the
    # GIL while the parent must respond within the normal firmware deadlines.
    spec = importlib.util.spec_from_file_location("reachy_mini_motor_controller", extension)
    native = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(native)
    assert native.ANTENNA_ISOLATION == native.MOTION_HOLD == 1
    os.environ.update(STICKS3_SERIAL_TOKEN=token, STICKS3_LOCAL_LOOP="3", STICKS3_HOLD="1",
                      STICKS3_SLEEP_HOLD="1", STICKS3_ANTENNA_ISOLATION="1",
                      STICKS3_ANTENNA_JITTER="1")
    controller = native.ReachyMiniMotorController(f"sticky-motion://127.0.0.1:{port}")
    for _ in CYCLES:
        time.sleep(0.25)  # Wait for the firmware's 200 ms key-release interval.
        controller.enable_torque()
        controller.disable_torque()


def clock_ms(_=None):
    return (time.perf_counter_ns() // 1_000_000) & 0xFFFFFFFF


def read_exact(conn, length):
    data = conn.recv(length)
    while len(data) < length:
        chunk = conn.recv(length - len(data))
        if not chunk:
            raise EOFError("Controller closed the loopback session early")
        data += chunk
    return data


def serve(conn, token, abi):
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    conn.settimeout(3)
    assert read_exact(conn, len(HELLO)) == HELLO
    nonce = secrets.token_bytes(16)
    challenge = nonce + struct.pack("<I", clock_ms())
    conn.sendall(challenge)

    def sign(data):
        return hmac.digest(token.encode("ascii"), data, "sha256")

    assert hmac.compare_digest(read_exact(conn, 32), sign(HELLO + challenge))
    abi.relay_new.restype = C.c_void_p
    abi.relay_free.argtypes = [C.c_void_p]
    abi.relay_free.restype = None
    abi.relay_memory_open.argtypes = [C.c_void_p, CLOCK]
    abi.relay_poll.argtypes = [C.c_void_p, C.c_int, C.c_int]
    abi.relay_verified.argtypes = [C.c_void_p]
    abi.relay_sample.argtypes = [C.c_void_p, C.c_void_p]
    abi.relay_process.argtypes = [C.c_void_p, C.c_uint64, C.c_uint32, C.c_uint32,
                                  C.c_void_p, C.c_size_t, C.c_void_p, C.c_size_t]
    engine = abi.relay_new()
    clock = CLOCK(clock_ms)
    ticks = C.c_int32 * 9
    try:
        assert engine and abi.relay_memory_open(engine, clock)
        conn.sendall(b"OK\n")
        for sample, local, mask in CYCLES:
            assert abi.relay_set_pose(ticks(*sample))
            events = []
            while True:
                header = read_exact(conn, 10)
                length, sequence, issued = struct.unpack("<HII", header)
                frame = read_exact(conn, length)
                assert hmac.compare_digest(read_exact(conn, 32), sign(nonce + header + frame))
                assert abi.relay_poll(engine, 0, 1)
                if frame == b"STICKY-ARM":
                    events.append("arm")
                if frame[7:9] == b"\x83\x74":
                    events.append("preload")
                    assert abi.relay_set_pose(ticks(*local))
                output = C.create_string_buffer(288)
                size = abi.relay_process(engine, 1, sequence, issued, frame, length, output, len(output))
                assert 0 <= size <= len(output), f"Firmware rejected frame {sequence} after {events}"
                if frame[7:9] == b"\x83\x40":
                    if frame[13]:
                        events.append("enable")
                        assert abi.relay_torque_mask() == mask
                        assert tuple(abi.relay_goal(i) for i in range(9)) == local
                        sample_bytes = C.create_string_buffer(139)
                        assert abi.relay_sample(engine, sample_bytes) == len(sample_bytes)
                        receipt = struct.pack("<BI", 6, sequence) + sample_bytes.raw
                        conn.sendall(receipt + sign(b"FB3" + nonce + receipt))
                        continue
                    assert events == ["arm", "preload", "enable"]
                    assert abi.relay_verified(engine) and not abi.relay_torque_mask()
                    conn.sendall(b"\x06")
                    break
                assert not abi.relay_torque_mask()
                # Model a USB transaction. Sub-millisecond host callbacks can
                # otherwise put all three reads in the same tick as the arm.
                time.sleep(0.003)
                conn.sendall(b"\x06" + output.raw[:size])
    finally:
        abi.relay_free(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine-dll", type=Path, required=True)
    parser.add_argument("--extension-dir", type=Path,
                        default=Path(__file__).resolve().parents[1] / "desktop/src-tauri/sticky-runtime")
    args = parser.parse_args()
    if not __debug__:
        parser.error("Run with assertions enabled")
    extension = (args.extension_dir / "reachy_mini_motor_controller.pyd").resolve(strict=True)
    abi = C.CDLL(str(args.engine_dll.resolve(strict=True)))
    token = secrets.token_hex(32)
    with socket.create_server(("127.0.0.1", 0)) as server:
        server.settimeout(8)
        child = multiprocessing.get_context("spawn").Process(
            target=run_controller, args=(extension, server.getsockname()[1], token))
        child.start()
        try:
            with server.accept()[0] as conn:
                serve(conn, token, abi)
        finally:
            child.join(5)
            if child.is_alive():
                child.terminate()
                child.join()
    assert child.exitcode == 0
    print("Passed three paired enable and disable cycles on one connection.")


if __name__ == "__main__":
    main()
