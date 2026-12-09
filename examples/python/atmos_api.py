#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Small client for the atmos-server REST API and audio WebSocket (docs/api.md, docs/server.md).
Standard library only, Python 3.8+.

    from atmos_api import AtmosClient
    api = AtmosClient("http://atmos:8080", user="admin", password="...")   # or token=..., or nothing
    state = api.state()
    api.settings(kp=5, foF2=None)        # partial update; None clears an override
    api.refresh_swpc()
    api.set_frequency(7200, confirm=True) # DISRUPTIVE: every station's audio connection is closed

    st = api.register_station(call="N0CALL", lat=39.5, lon=-104.7)   # 201: id, token, ws_url, ...
    ws = api.open_audio(st)              # a WebSocket (class WebSocket below)
    kind, data = ws.recv()               # ("binary", bytes) audio / ("text", str) event / ("close", (code, reason))

Errors from the server raise AtmosError (status, message, body). The other examples import this module and
use add_common_args() / client_from_args() for --url, --user/--password (default $ATMOS_WEB_USER /
$ATMOS_WEB_PASSWORD) and --token (default $ATMOS_WEB_TOKEN).
"""
import argparse
import base64
import hashlib
import json
import os
import socket
import struct
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_URL = "http://127.0.0.1:8080"


class AtmosError(Exception):
    """An HTTP error from atmos-server (or no answer at all: status 0)."""

    def __init__(self, status, message, body=None):
        super().__init__("HTTP %d: %s" % (status, message) if status else message)
        self.status = status
        self.message = message
        self.body = body or {}


class AtmosClient:
    """One atmos-server's web API. Credentials are only needed when the server was started with a login
    (--web-user/--web-password: pass user and password) or a token (--web-token: pass token)."""

    def __init__(self, url=DEFAULT_URL, token=None, timeout=10.0, user=None, password=None, station_password=None):
        self.url = url.rstrip("/")
        self.token = token
        self.user = user
        self.password = password
        self.station_password = station_password
        self.timeout = timeout

    # ---- transport
    def _request(self, method, path, body=None, headers=None):
        data = None
        hdrs = {"Accept": "application/json"}
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            hdrs["Content-Type"] = "application/json"   # required: the server answers 415 otherwise
        if self.user is not None and self.password is not None:
            cred = base64.b64encode(("%s:%s" % (self.user, self.password)).encode("utf-8")).decode("ascii")
            hdrs["Authorization"] = "Basic " + cred
        elif self.token:
            hdrs["Authorization"] = "Bearer " + self.token
        hdrs.update(headers or {})
        headers = hdrs
        req = urllib.request.Request(self.url + path, data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                return json.loads(r.read().decode("utf-8") or "{}")
        except urllib.error.HTTPError as e:
            try:
                j = json.loads(e.read().decode("utf-8") or "{}")
            except ValueError:
                j = {}
            raise AtmosError(e.code, j.get("error", e.reason), j) from None
        except (urllib.error.URLError, OSError) as e:
            raise AtmosError(0, "cannot reach %s: %s" % (self.url, getattr(e, "reason", e))) from None

    # ---- endpoints
    def state(self):
        """GET /api/state: everything the web page shows."""
        return self._request("GET", "/api/state")

    def settings(self, **changes):
        """POST /api/settings with the given keys (docs/api.md). None is sent as null (clears an override)."""
        return self._request("POST", "/api/settings", changes)

    def refresh_swpc(self):
        """POST /api/swpc/refresh: space weather from SWPC, overrides cleared, fetch now (202)."""
        return self._request("POST", "/api/swpc/refresh", {})

    def set_frequency(self, khz, confirm=False):
        """POST /api/frequency. DISRUPTIVE: with confirm=True every station is disconnected and must reconnect.
        With confirm=False the server only explains (AtmosError 409, body has 'stations' and 'calls')."""
        return self._request("POST", "/api/frequency", {"khz": khz, "confirm": bool(confirm)})

    def restart(self, confirm=False):
        """POST /api/restart. DISRUPTIVE: drops every station and resets every path at the current settings."""
        return self._request("POST", "/api/restart", {"confirm": bool(confirm)})

    # ---- stations (docs/api.md "Stations")
    def register_station(self, **fields):
        """POST /api/stations: call, lat, lon (required), noise, antenna, tx_w, keying, interference.
        Returns the 201 body: id, token (keep it: it authorises PATCH/DELETE and the audio socket), ws_url, ..."""
        h = {"X-Atmos-Station-Password": self.station_password} if self.station_password else None
        return self._request("POST", "/api/stations", fields, h)

    def stations(self):
        """GET /api/stations"""
        return self._request("GET", "/api/stations")

    def station(self, sid, token=None):
        """GET /api/stations/{id}: the station, its view of the band ('status') and the current centre_khz."""
        return self._request("GET", "/api/stations/%d" % sid, None, {"X-Atmos-Station-Token": token} if token else None)

    def update_station(self, sid, token, **changes):
        """PATCH /api/stations/{id}: tx_w, antenna, lat+lon, noise, keying, interference (applied at the next tick)."""
        return self._request("PATCH", "/api/stations/%d" % sid, changes, {"X-Atmos-Station-Token": token})

    def delete_station(self, sid, token):
        """DELETE /api/stations/{id}"""
        return self._request("DELETE", "/api/stations/%d" % sid, None, {"X-Atmos-Station-Token": token})

    def open_audio(self, reg, timeout=10.0):
        """Open the station's audio WebSocket (reg: the register_station() answer). The server sends a
        'welcome' text event first, then binary audio every block (20 ms) and a 'status' event now and then."""
        u = urllib.parse.urlsplit(self.url)
        return WebSocket(u.hostname, u.port or (443 if u.scheme == "https" else 80), reg["ws_url"], timeout=timeout)


# ---- a one-file WebSocket client (RFC 6455, client side, no extensions). Plain ws:// only.
class WebSocketClosed(Exception):
    def __init__(self, code, reason):
        super().__init__("WebSocket closed: %s %s" % (code, reason))
        self.code = code
        self.reason = reason


class WebSocket:
    def __init__(self, host, port, path, timeout=10.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = ("GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, host, port, key))
        self.sock.sendall(req.encode("ascii"))
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            d = self.sock.recv(4096)
            if not d:
                raise AtmosError(0, "WebSocket handshake: connection closed")
            self.buf += d
            if len(self.buf) > 65536:
                raise AtmosError(0, "WebSocket handshake: response too long")
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        lines = head.decode("latin-1").split("\r\n")
        status = int(lines[0].split()[1])
        if status != 101:
            body = self.buf.decode("utf-8", "replace")
            try:
                msg = json.loads(body).get("error", body)
            except ValueError:
                msg = body or lines[0]
            raise AtmosError(status, msg)
        hdr = {l.split(":", 1)[0].strip().lower(): l.split(":", 1)[1].strip() for l in lines[1:] if ":" in l}
        want = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        if hdr.get("sec-websocket-accept") != want:
            raise AtmosError(0, "WebSocket handshake: bad Sec-WebSocket-Accept")
        self.closed = None

    def _read(self, n):
        while len(self.buf) < n:
            d = self.sock.recv(65536)
            if not d:
                raise WebSocketClosed(1006, "connection lost")
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send(self, opcode, payload):
        """Send one frame (masked, as every client frame must be)."""
        n = len(payload)
        h = bytes([0x80 | opcode])
        if n < 126:
            h += bytes([0x80 | n])
        elif n < 65536:
            h += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            h += bytes([0x80 | 127]) + struct.pack(">Q", n)
        mk = os.urandom(4)
        masked = bytes(b ^ mk[i & 3] for i, b in enumerate(payload)) if n < 4096 else _mask(payload, mk)
        self.sock.sendall(h + mk + masked)

    def send_audio(self, seq, samples, ptt=False):
        """One binary audio message: u64 seq, u32 flags (1 = keyed), S16LE samples (a list of ints)."""
        self.send(0x2, struct.pack("<QI", seq, 1 if ptt else 0) + struct.pack("<%dh" % len(samples), *samples))

    def recv(self):
        """Next message: ('binary', bytes) | ('text', str) | ('close', (code, reason)). Answers pings itself."""
        frag, frag_op = b"", None
        while True:
            b0, b1 = self._read(2)
            op, fin, n = b0 & 0x0F, b0 & 0x80, b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._read(8))[0]
            data = self._read(n)
            if op == 0x9:
                self.send(0xA, data)
                continue
            if op == 0xA:
                continue
            if op == 0x8:
                code = struct.unpack(">H", data[:2])[0] if len(data) >= 2 else 1005
                reason = data[2:].decode("utf-8", "replace")
                try:
                    self.send(0x8, data[:2])
                except OSError:
                    pass
                self.closed = (code, reason)
                self.sock.close()
                return "close", (code, reason)
            if op != 0:
                frag_op = op
            frag += data
            if fin:
                return ("text", frag.decode("utf-8")) if frag_op == 1 else ("binary", frag)

    def close(self, code=1000):
        try:
            self.send(0x8, struct.pack(">H", code))
        except OSError:
            pass
        self.sock.close()


def parse_audio(data):
    """A binary audio message -> (seq, flags, samples). flags: 1 muted (you were keyed), 2 underrun, 4 overrun."""
    seq, flags = struct.unpack_from("<QI", data)
    n = (len(data) - 12) // 2
    return seq, flags, list(struct.unpack_from("<%dh" % n, data, 12))


def _mask(payload, mk):
    m = int.from_bytes(mk * ((len(payload) + 3) // 4), "little")
    return (int.from_bytes(payload, "little") ^ m).to_bytes(len(payload) + 4, "little")[:len(payload)]


# ---- shared command-line handling for the examples
def add_common_args(parser):
    parser.add_argument("--url", default=os.environ.get("ATMOS_URL", DEFAULT_URL),
                        help="atmos-server web address (default $ATMOS_URL or %s)" % DEFAULT_URL)
    parser.add_argument("--user", default=os.environ.get("ATMOS_WEB_USER"),
                        help="login on a server run with --web-user/--web-password (default $ATMOS_WEB_USER)")
    parser.add_argument("--password", default=os.environ.get("ATMOS_WEB_PASSWORD"),
                        help="its password (default $ATMOS_WEB_PASSWORD; prefer the variable: a command line is visible to other users)")
    parser.add_argument("--token", default=os.environ.get("ATMOS_WEB_TOKEN"),
                        help="the admin token on a server run with --web-token (default $ATMOS_WEB_TOKEN)")
    return parser


def client_from_args(args):
    return AtmosClient(args.url, args.token, user=args.user, password=args.password,
                       station_password=os.environ.get("ATMOS_STATION_PASSWORD"))


def khz(v):
    """14300 -> '14 300.0'"""
    whole, frac = ("%.1f" % v).split(".")
    return "{:,}".format(int(whole)).replace(",", " ") + "." + frac


if __name__ == "__main__":
    p = add_common_args(argparse.ArgumentParser(description="Print GET /api/state as JSON (the module is meant to be imported)."))
    a = p.parse_args()
    try:
        print(json.dumps(client_from_args(a).state(), indent=2))
    except AtmosError as e:
        raise SystemExit("atmos_api: %s" % e)
