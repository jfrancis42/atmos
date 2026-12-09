#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Small client for the atmos-server REST API and audio WebSocket (docs/api.md, docs/server.md).
Standard library only, Python 3.8+.

    from atmos_api import AtmosClient
    api = AtmosClient("atmos.example.org", user="admin", password="...")   # or token=..., or nothing
    state = api.state()
    api.settings(kp=5, foF2=None)        # partial update; None clears an override
    api.refresh_swpc()
    api.set_frequency(7200, confirm=True) # DISRUPTIVE: every station's audio connection is closed

    st = api.register_station(call="N0CALL", lat=39.5, lon=-104.7)   # 201: id, token, ws_url, ...
    ws = api.open_audio(st)              # a WebSocket (class WebSocket below)
    kind, data = ws.recv()               # ("binary", bytes) audio / ("text", str) event / ("close", (code, reason))

Server address (the same rules as atmos-client and atmos-radio):
    host                 https://host:443, then http://host:80, then http://host:8080
    host:port            https://host:port, then http://host:port
    https://host[:port]  only that (443 by default)     http://host[:port]  only that (80 by default)
The first that answers GET /api/state as an atmos server is used for everything, the audio WebSocket too
(wss:// over https). Landing on plain http to another machine prints a WARNING on stderr: passwords and
station tokens then cross the network unencrypted. Certificates are always checked (chain and host name);
one that fails raises AtmosError and is never a reason to try plain http. ca_file= (default
$ATMOS_CA_BUNDLE) trusts only the certificates in that PEM file; insecure=True skips the check (warns).
After 3 requests in a row get no answer at all, the next request tries the address list again.

Errors from the server raise AtmosError (status, message, body). The other examples import this module and
use add_common_args() / client_from_args() for --url, --ca-file, --insecure, --user/--password (default
$ATMOS_WEB_USER / $ATMOS_WEB_PASSWORD) and --token (default $ATMOS_WEB_TOKEN).
"""
import argparse
import base64
import hashlib
import json
import os
import socket
import ssl
import struct
import sys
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


# ---- server addresses and TLS (the rules in the module docstring)
def server_candidates(spec):
    """A server address -> [(scheme, host, port), ...] in the order to try. Raises ValueError if malformed.
    $ATMOS_BARE_PORTS ("https:8443,http:8081") replaces the list for a bare host (for tests)."""
    s, scheme = spec.strip(), None
    for pre, sch in (("https://", "https"), ("wss://", "https"), ("http://", "http"), ("ws://", "http")):
        if s.startswith(pre):
            s, scheme = s[len(pre):], sch
            break
    if scheme is None and "://" in s:
        raise ValueError("unknown scheme in %r (https://, http://, wss:// or ws://)" % spec)
    s = s.split("/", 1)[0]
    port = None
    if s.startswith("["):
        host, _, rest = s[1:].partition("]")
        if rest:
            if not rest.startswith(":"):
                raise ValueError("bad server address %r" % spec)
            port = rest[1:]
    elif s.count(":") > 1:
        host = s                     # a bare IPv6 literal
    else:
        host, _, p = s.partition(":")
        port = p if _ else None
    if port is not None:
        if not port.isdigit() or not 0 < int(port) < 65536:
            raise ValueError("bad port in %r" % spec)
        port = int(port)
    if not host:
        raise ValueError("bad server address %r (host, host:port, https://host[:port] or http://host[:port])" % spec)
    if scheme:
        return [(scheme, host, port or (443 if scheme == "https" else 80))]
    if port:
        return [("https", host, port), ("http", host, port)]
    bare = []
    for item in os.environ.get("ATMOS_BARE_PORTS", "").split(","):
        sch, _, p = item.partition(":")
        if sch in ("https", "http") and p.isdigit() and 0 < int(p) < 65536:
            bare.append((sch, host, int(p)))
    return bare or [("https", host, 443), ("http", host, 80), ("http", host, 8080)]


def endpoint_url(scheme, host, port):
    h = "[%s]" % host if ":" in host else host
    default = 443 if scheme == "https" else 80
    return "%s://%s" % (scheme, h if port == default else "%s:%d" % (h, port))


def is_loopback(host):
    return host == "localhost" or host == "::1" or host.startswith("127.")


def tls_context(ca_file=None, insecure=False):
    """Certificate checking for https: ca_file (default $ATMOS_CA_BUNDLE) = trust only that PEM file, else
    the system's store; insecure = no check."""
    if insecure:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        return ctx
    return ssl.create_default_context(cafile=ca_file or os.environ.get("ATMOS_CA_BUNDLE") or None)


class _Next(Exception):
    """Nothing there, or not TLS: try the next endpoint."""


class _Stalled(_Next):
    """The port accepted the TLS hello and said nothing (a plain-HTTP server waiting for a request)."""


_NOT_TLS = ("WRONG_VERSION_NUMBER", "HTTP_REQUEST", "PACKET_LENGTH_TOO_LONG", "RECORD_LAYER_FAILURE", "UNEXPECTED_EOF",
            "RECORD_LENGTH_MISMATCH", "UNKNOWN_PROTOCOL")


def _connect(scheme, host, port, ctx, timeout, first_byte=None):
    """A connected socket (TLS-wrapped for https). Raises _Next / _Stalled, or AtmosError for a certificate or
    TLS handshake failure (hard: never fall back to http after that)."""
    url = endpoint_url(scheme, host, port)
    try:
        sock = socket.create_connection((host, port), timeout=timeout)
    except OSError as e:
        raise _Next("cannot connect to %s: %s" % (url, e)) from None
    if scheme == "http":
        return sock
    try:
        t = ctx.wrap_socket(sock, server_hostname=host, do_handshake_on_connect=False)
        t.settimeout(first_byte or timeout)
        t.do_handshake()
        t.settimeout(timeout)
        return t
    except ssl.SSLCertVerificationError as e:
        sock.close()
        raise AtmosError(0, "certificate verification failed for %s: %s. Not falling back to plain http: anyone on the path "
                            "could cause this failure. If the server uses a private CA, give its certificate with --ca-file "
                            "FILE (or $ATMOS_CA_BUNDLE); --insecure skips the check (unsafe)." % (url, str(e.verify_message or e).rstrip("."))) from None
    except socket.timeout:
        sock.close()
        if first_byte:
            raise _Stalled("%s: no answer to the TLS hello within %d ms" % (url, first_byte * 1000)) from None
        raise _Next("%s: no answer to the TLS hello (timed out)" % url) from None
    except (ssl.SSLEOFError, ConnectionError) as e:
        sock.close()
        raise _Next("%s: the server closed the connection without a TLS answer (%s)" % (url, e)) from None
    except ssl.SSLError as e:
        sock.close()
        if any(r in str(e) for r in _NOT_TLS):
            raise _Next("%s: the server does not speak TLS on this port" % url) from None
        raise AtmosError(0, "%s: TLS handshake failed: %s" % (url, e)) from None
    except OSError as e:
        sock.close()
        raise _Next("%s: %s" % (url, e)) from None


def _get(sock, host, port, scheme, path):
    """GET path on a connected socket (closed afterwards) -> (status, head bytes, body bytes); status 0: no answer."""
    h = endpoint_url(scheme, host, port).split("://", 1)[1]
    sock.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nAccept: application/json\r\nConnection: close\r\n\r\n" % (path, h)).encode("ascii"))
    buf = b""
    while True:
        try:
            d = sock.recv(65536)
        except OSError:
            break
        if not d:
            break
        buf += d
        head, sep, body = buf.partition(b"\r\n\r\n")
        if sep:
            m = [l for l in head.split(b"\r\n") if l.lower().startswith(b"content-length:")]
            if m and len(body) >= int(m[0].split(b":", 1)[1]):
                break
        if len(buf) > (8 << 20):
            break
    sock.close()
    head, _, body = buf.partition(b"\r\n\r\n")
    try:
        return int(head.split(b" ", 2)[1]), head, body
    except (IndexError, ValueError):
        return 0, head, body


def _healthz(sock, host, port, scheme):
    st, _, body = _get(sock, host, port, scheme, "/healthz")
    return st == 200 and body.startswith(b"ok")


def _looks_like_atmos(sock, host, port, scheme):
    """GET /api/state on a connected socket: an atmos server answers 200 with "server": "atmos-server ...",
    or 401 with an atmos challenge. -> (ok, status)"""
    status, head, body = _get(sock, host, port, scheme, "/api/state")
    if status == 200:
        try:
            return str(json.loads(body.decode("utf-8")).get("server", "")).startswith("atmos-server"), status
        except ValueError:
            return False, status
    return status == 401 and b'realm="atmos"' in head.lower(), status


def resolve_server(spec, ctx=None, timeout=5.0):
    """Try the endpoints for a server address in order; return (base_url, warning). warning is "" unless the
    result is plain http to another machine (or ctx skips certificate checks). Raises AtmosError if nothing
    answers, or at once on a certificate / TLS handshake failure."""
    ctx = ctx or tls_context()
    cands = server_candidates(spec)
    notes, tls_failed = [], None

    def check(c, first_byte=None):
        sch, host, port = c
        to = timeout if len(cands) > 1 else max(timeout, 10.0)
        ok, st = _looks_like_atmos(_connect(sch, host, port, ctx, to, first_byte), host, port, sch)
        if not ok and st == 404:     # a server run with --no-web has no /api/state; /healthz answers "ok"
            ok = _healthz(_connect(sch, host, port, ctx, to), host, port, sch)
        if not ok:
            raise _Next("%s: answered, but not as an atmos server (HTTP %d)" % (endpoint_url(*c), st))

    def done(c):
        url = endpoint_url(*c)
        sch, host = c[0], c[1]
        if sch == "https":
            return url, ("WARNING: certificate checking is off (--insecure): anyone on the path can pose as %s." % url
                         if ctx.verify_mode == ssl.CERT_NONE else "")
        if is_loopback(host):
            return url, ""
        if tls_failed:
            return url, ("WARNING: https failed (%s); falling back to plain http at %s: all traffic, including the station "
                         "token and any passwords, is unencrypted." % (tls_failed, url))
        return url, "WARNING: %s is plain http: all traffic, including the station token and any passwords, is unencrypted." % url

    i = 0
    while i < len(cands):
        c = cands[i]
        pair = c[0] == "https" and i + 1 < len(cands) and cands[i + 1][0] == "http" and cands[i + 1][1:] == c[1:]
        try:
            check(c, 0.4 if pair else None)
            return done(c)
        except _Stalled as e:
            try:                     # does the port answer plain HTTP? then it is not TLS
                check(cands[i + 1])
                tls_failed = "%s: the port answers plain HTTP, not TLS" % endpoint_url(*c)
                return done(cands[i + 1])
            except _Next as e2:
                try:                 # perhaps a slow TLS server: its full time
                    check(c)
                    return done(c)
                except _Next as e3:
                    notes += [str(e3), str(e2)]
                    tls_failed = tls_failed or str(e3)
                    i += 2
                    continue
        except _Next as e:
            notes.append(str(e))
            if c[0] == "https":
                tls_failed = tls_failed or str(e)
        i += 1
    raise AtmosError(0, "no atmos server found (%s)" % "; ".join(notes))


class AtmosClient:
    """One atmos-server's web API. Credentials are only needed when the server was started with a login
    (--web-user/--web-password: pass user and password) or a token (--web-token: pass token).
    url: a server address (module docstring); it is resolved to an endpoint at the first request."""

    def __init__(self, url=DEFAULT_URL, token=None, timeout=10.0, user=None, password=None, station_password=None,
                 ca_file=None, insecure=False, warn=None):
        self.spec = url.rstrip("/")
        self.url = None              # the resolved base URL (https://host or http://host:port)
        self.token = token
        self.user = user
        self.password = password
        self.station_password = station_password
        self.timeout = timeout
        self.ctx = tls_context(ca_file, insecure)
        self.warning = ""
        self.warn = warn or (lambda m: print("atmos: " + m, file=sys.stderr))
        self._no_answer = 0

    def resolve(self):
        """Find the endpoint (done by the first request; again after 3 requests in a row got no answer)."""
        url, warning = resolve_server(self.spec, self.ctx, min(self.timeout, 5.0))
        if url != self.url or warning != self.warning:
            if self.url and url != self.url:
                self.warn("the server is now at %s (was %s)" % (url, self.url))
            if warning:
                self.warn(warning)
        self.url, self.warning = url, warning
        return url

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
        if self.url is None or self._no_answer >= 3:
            self._no_answer = 0
            self.resolve()
        req = urllib.request.Request(self.url + path, data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout, context=self.ctx if self.url.startswith("https:") else None) as r:
                self._no_answer = 0
                return json.loads(r.read().decode("utf-8") or "{}")
        except urllib.error.HTTPError as e:
            self._no_answer = 0
            try:
                j = json.loads(e.read().decode("utf-8") or "{}")
            except ValueError:
                j = {}
            raise AtmosError(e.code, j.get("error", e.reason), j) from None
        except (urllib.error.URLError, OSError) as e:
            self._no_answer += 1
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
        if self.url is None:
            self.resolve()
        u = urllib.parse.urlsplit(self.url)
        tls = u.scheme == "https"
        return WebSocket(u.hostname, u.port or (443 if tls else 80), reg["ws_url"], timeout=timeout, ctx=self.ctx if tls else None)


# ---- a one-file WebSocket client (RFC 6455, client side, no extensions). ws://, or wss:// with ctx (an
# ssl.SSLContext: the certificate is checked against host).
class WebSocketClosed(Exception):
    def __init__(self, code, reason):
        super().__init__("WebSocket closed: %s %s" % (code, reason))
        self.code = code
        self.reason = reason


class WebSocket:
    def __init__(self, host, port, path, timeout=10.0, ctx=None):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        if ctx is not None:
            try:
                self.sock = ctx.wrap_socket(self.sock, server_hostname=host)
            except ssl.SSLError as e:
                self.sock.close()
                raise AtmosError(0, "wss://%s:%d: %s" % (host, port, e)) from None
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = ("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n"
               % (path, endpoint_url("https" if ctx else "http", host, port).split("://", 1)[1], key))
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
    parser.add_argument("--url", "--server", dest="url", default=os.environ.get("ATMOS_URL", DEFAULT_URL),
                        help="the server (default $ATMOS_URL or %s): host (tries https://host, then http://host and "
                             "http://host:8080), host:port (https, then http), or https://host[:port] / http://host[:port] "
                             "(only that). Plain http to another machine prints a WARNING: passwords and tokens are then "
                             "unencrypted" % DEFAULT_URL)
    parser.add_argument("--ca-file", default=None,
                        help="trust only the CA certificates in this PEM file for https (default $ATMOS_CA_BUNDLE, else the "
                             "system's). A certificate that fails the check is an error, never a reason to use http")
    parser.add_argument("--insecure", action="store_true", help="do not check the server's certificate (warns)")
    parser.add_argument("--user", default=os.environ.get("ATMOS_WEB_USER"),
                        help="login on a server run with --web-user/--web-password (default $ATMOS_WEB_USER)")
    parser.add_argument("--password", default=os.environ.get("ATMOS_WEB_PASSWORD"),
                        help="its password (default $ATMOS_WEB_PASSWORD; prefer the variable: a command line is visible to other users)")
    parser.add_argument("--token", default=os.environ.get("ATMOS_WEB_TOKEN"),
                        help="the admin token on a server run with --web-token (default $ATMOS_WEB_TOKEN)")
    return parser


def client_from_args(args):
    return AtmosClient(args.url, args.token, user=args.user, password=args.password,
                       station_password=os.environ.get("ATMOS_STATION_PASSWORD"), ca_file=args.ca_file, insecure=args.insecure)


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
