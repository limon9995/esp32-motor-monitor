"""UDP discovery responder.

The ESP32 must not hard-code the PC's LAN address, because that address changes
with every new Wi-Fi / DHCP lease. On boot and after each reconnect the firmware
broadcasts ``ESP32-MOTOR-DISCOVER`` to UDP port 8099; this thread answers, and
the reply's *source address* is what the ESP32 adopts as the backend address.

mDNS (<hostname>.local) is tried first by the firmware; this responder is the
fallback for networks where multicast is filtered but broadcast still works.
"""
from __future__ import annotations

import logging
import socket
import threading

from . import config

log = logging.getLogger("esp32-monitor.discovery")

DISCOVERY_PORT = 8099
REQUEST = b"ESP32-MOTOR-DISCOVER"
REPLY = f"ESP32-MOTOR-SERVER {config.PORT}".encode()


def lan_ip() -> str:
    """Best-effort LAN address of this PC (no packets are sent)."""
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("8.8.8.8", 80))
            return s.getsockname()[0]
    except OSError:
        return "unknown"


class DiscoveryResponder(threading.Thread):
    """Answers ESP32 discovery broadcasts with the backend address."""

    daemon = True

    def __init__(self, port: int = DISCOVERY_PORT) -> None:
        super().__init__(name="udp-discovery", daemon=True)
        self.port = port
        self._stop = threading.Event()
        self._sock: socket.socket | None = None

    def run(self) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.settimeout(0.5)
        try:
            sock.bind(("", self.port))
        except OSError as exc:
            log.warning("UDP discovery disabled: cannot bind port %s (%s)", self.port, exc)
            sock.close()
            return

        self._sock = sock
        log.info("UDP discovery listening on :%s (reply from %s)", self.port, lan_ip())
        while not self._stop.is_set():
            try:
                data, addr = sock.recvfrom(512)
            except socket.timeout:
                continue
            except OSError:
                break
            if data.strip() != REQUEST:
                continue
            try:
                sock.sendto(REPLY, addr)
                log.info("Discovery request from %s:%s -> replied", addr[0], addr[1])
            except OSError as exc:
                log.warning("Discovery reply to %s failed: %s", addr, exc)

        sock.close()

    def stop(self) -> None:
        self._stop.set()
        sock = self._sock
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
