#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""A station on an atmos server, in Python: registers over REST, streams audio over its WebSocket, records
what it hears to a WAV file, optionally transmits a tone, and reconnects by itself after any disconnect
(a frequency change, a band restart, the server going away). Standard library only, Python 3.8+.

    ./atmos_station.py --call N0CALL --lat 39.5 --lon -104.7 --seconds 20 --record heard.wav
    ./atmos_station.py --call W0TX --lat 40 --lon -105 --tone 1000 --tx-at 2 --tx-len 3 --seconds 8

The protocol in brief (docs/api.md, docs/server.md):
  1. POST /api/stations {call, lat, lon, ...} -> 201 {id, token, ws_url, block, centre_khz, ...}
  2. open ws_url (a WebSocket); the server sends a "welcome" text event, then one binary audio message per
     block (20 ms): u64 seq, u32 flags, S16LE samples at 9600 Hz; and a "status" text event now and then
  3. answer every audio message with one of your own (same layout, flags 1 = keyed): lockstep
  4. on a close: code 4001 = frequency changed (registration kept), 4002 = band restart (register again),
     anything else = reconnect; GET /api/stations/{id} says whether the registration still exists
  5. DELETE /api/stations/{id} when done (or just go: the server removes it after the grace period)
"""
import argparse
import json
import math
import random
import sys
import time
import wave

from atmos_api import AtmosError, WebSocketClosed, add_common_args, client_from_args, parse_audio


def main():
    p = add_common_args(argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter))
    p.add_argument("--call", required=True)
    p.add_argument("--lat", type=float, required=True)
    p.add_argument("--lon", type=float, required=True)
    p.add_argument("--noise", default="residential", help="business|residential|rural|quiet")
    p.add_argument("--tx-w", type=float, default=100)
    p.add_argument("--seconds", type=float, default=10, help="how long to stay on (default 10; 0 = until Ctrl-C)")
    p.add_argument("--record", help="write what this station hears to a WAV file (9600 Hz mono 16-bit)")
    p.add_argument("--tone", type=float, help="transmit a tone of this frequency (Hz)")
    p.add_argument("--tx-at", type=float, default=2, help="start transmitting this many seconds in (default 2)")
    p.add_argument("--tx-len", type=float, default=3, help="transmit for this many seconds (default 3)")
    p.add_argument("--no-reconnect", action="store_true", help="exit when the connection drops")
    a = p.parse_args()

    api = client_from_args(a)
    fields = dict(call=a.call, lat=a.lat, lon=a.lon, noise=a.noise, tx_w=a.tx_w, keying="ptt")
    try:
        reg = api.register_station(**fields)
    except AtmosError as e:
        sys.exit("atmos_station: %s" % e)
    print("registered %s as id %d on %.1f kHz" % (reg["call"], reg["id"], reg["centre_khz"]), file=sys.stderr)

    rec = wave.open(a.record, "wb") if a.record else None
    if rec:
        rec.setnchannels(1)
        rec.setsampwidth(2)
        rec.setframerate(9600)
    total = int(a.seconds * 9600) if a.seconds > 0 else None
    n = 0          # samples heard
    phase = 0
    statuses = 0
    delay = 0.5
    ws = None
    try:
        while total is None or n < total:
            if ws is None:
                try:
                    ws = api.open_audio(reg)
                    delay = 0.5
                except (AtmosError, OSError) as e:
                    if a.no_reconnect:
                        sys.exit("atmos_station: %s" % e)
                    print("audio connection failed (%s); retrying" % e, file=sys.stderr)
                    ws = None
                    time.sleep(delay * random.uniform(0.75, 1.25))
                    delay = min(10.0, delay * 2)
                    reg = recheck(api, reg, fields)
                    continue
            try:
                kind, data = ws.recv()
            except (WebSocketClosed, OSError) as e:
                kind, data = "close", (getattr(e, "code", 1006), str(e))
            if kind == "text":
                ev = json.loads(data)
                if ev.get("type") == "status":
                    statuses += 1
                elif ev.get("type") == "closing":
                    print("server: %s" % ev.get("message"), file=sys.stderr)
                continue
            if kind == "close":
                code, reason = data
                print("disconnected (%s %s)" % (code, reason), file=sys.stderr)
                ws = None
                if a.no_reconnect:
                    break
                time.sleep(delay * random.uniform(0.75, 1.25))
                delay = min(10.0, delay * 2)
                reg = recheck(api, reg, fields)
                continue
            seq, flags, samples = parse_audio(data)
            if rec:
                rec.writeframes(data[12:])
            tx = [0] * len(samples)
            keyed = False
            if a.tone:
                for i in range(len(tx)):
                    t = (n + i) / 9600.0
                    if a.tx_at <= t < a.tx_at + a.tx_len:
                        tx[i] = int(8000 * math.sin(2 * math.pi * a.tone * phase / 9600.0))
                        phase += 1
                        keyed = True
            try:
                ws.send_audio(seq, tx, keyed)
            except OSError:
                pass   # noticed by the next recv
            n += len(samples)
    except KeyboardInterrupt:
        pass
    finally:
        if ws:
            ws.close()
        try:
            api.delete_station(reg["id"], reg["token"])
        except AtmosError:
            pass
        if rec:
            rec.close()
    print("%s done: %.1f s heard, %d status events, on %.1f kHz" % (reg["call"], n / 9600.0, statuses, reg["centre_khz"]), file=sys.stderr)


def recheck(api, reg, fields):
    """After a disconnect: is the registration still there? (yes after a frequency change: read the new
    centre; no after a band restart or a server restart: register again). Returns the registration to use."""
    try:
        st = api.station(reg["id"], reg["token"])
        reg["centre_khz"] = st["centre_khz"]
        print("still registered as id %d; centre now %.1f kHz; reconnecting" % (reg["id"], reg["centre_khz"]), file=sys.stderr)
        return reg
    except AtmosError as e:
        if e.status not in (404, 401):
            print("server not reachable yet (%s)" % e, file=sys.stderr)
            return reg
    try:
        new = api.register_station(**fields)
        print("registered again as id %d on %.1f kHz" % (new["id"], new["centre_khz"]), file=sys.stderr)
        return new
    except AtmosError as e:
        print("cannot register yet (%s)" % e, file=sys.stderr)
        return reg


if __name__ == "__main__":
    main()
