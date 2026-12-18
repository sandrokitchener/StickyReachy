"""Discover a provisioned Stick and read its diagnostics on the local LAN."""

import argparse
import hmac
import http.client
import ipaddress
import json
import re
import secrets
import socket
import time
from pathlib import Path


def discovery_address(data, sender, interface, expected_mac, nonce, token):
    try:
        reply = json.loads(data)
        address = ipaddress.IPv4Address(sender[0])
    except (ValueError, UnicodeError):
        return None
    if not isinstance(reply, dict) or address not in interface.network or address == interface.ip:
        return None
    if (
        reply.get("protocol") != "sticky-reachy-v1"
        or reply.get("nonce") != nonce
        or reply.get("ip") != str(address)
        or reply.get("mac") != expected_mac
    ):
        return None
    proof = reply.get("proof")
    if not isinstance(proof, str) or not re.fullmatch(r"[a-f0-9]{64}", proof):
        return None
    message = f"STICKY-REACHY/2\n{nonce}\n{address}\n{expected_mac}".encode("ascii")
    signature = hmac.digest(token, message, "sha256").hex()
    return address if hmac.compare_digest(proof, signature) else None


def discover(interface, expected_mac, token, timeout=6):
    nonce = secrets.token_hex(16)
    query = f"STICKY-REACHY/2? {nonce}".encode("ascii")
    deadline = time.monotonic() + timeout
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.bind((str(interface.ip), 0))
        while time.monotonic() < deadline:
            sock.sendto(query, (str(interface.network.broadcast_address), 8082))
            next_send = min(deadline, time.monotonic() + .5)
            while time.monotonic() < next_send:
                sock.settimeout(max(.001, next_send - time.monotonic()))
                try:
                    data, sender = sock.recvfrom(1024)
                except TimeoutError:
                    break
                address = discovery_address(data, sender, interface, expected_mac, nonce, token)
                if address:
                    return address
    raise TimeoutError("The Stick did not answer authenticated discovery on the selected LAN")


def read_diagnostics(address, interface, mac, token, path):
    conn = http.client.HTTPConnection(str(address), 8080, timeout=5,
                                      source_address=(str(interface.ip), 0))
    try:
        result = {}
        for endpoint in dict.fromkeys(("status", path)):
            conn.request("GET", f"/{endpoint}", headers={"Authorization": f"Bearer {token}"})
            response = conn.getresponse()
            body = response.read(8193)
            if response.status != 200 or len(body) > 8192:
                raise RuntimeError(f"/{endpoint} returned HTTP {response.status}")
            data = json.loads(body)
            if endpoint == "status" and (
                data.get("network_mode") != "station"
                or data.get("station_ip") != str(address)
                or data.get("station_mac") != mac
                or data.get("read_only") is not True
                or data.get("dxl_tcp_motion") is not False
            ):
                raise RuntimeError("The Stick did not report the expected LAN diagnostics mode")
            result[endpoint] = data
        return result
    finally:
        conn.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interface", type=ipaddress.IPv4Interface, required=True,
                        help="Local address and prefix length of the home Wi-Fi connection")
    parser.add_argument("--mac", required=True, help="Stick station MAC address")
    parser.add_argument("--credentials", type=Path, required=True)
    parser.add_argument("--read", choices=("status", "faults", "joints"), default="faults")
    args = parser.parse_args()
    mac = args.mac.lower().replace("-", ":")
    if not re.fullmatch(r"(?:[a-f0-9]{2}:){5}[a-f0-9]{2}", mac):
        parser.error("Invalid station MAC address")
    credentials = json.loads(args.credentials.read_text(encoding="ascii"))
    try:
        address = discover(args.interface, mac, credentials["dxl_token"].encode("ascii"))
        data = read_diagnostics(address, args.interface, mac, credentials["http_token"], args.read)
    except (OSError, RuntimeError, ValueError) as exc:
        raise SystemExit(str(exc)) from None
    print(json.dumps(data, indent=2))


if __name__ == "__main__":
    main()
