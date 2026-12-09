#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Runs every Python example in examples/python against a test atmos-server (loopback, an ephemeral port,
empty SWPC cache, manual space weather). Two stations from examples/atmos-client are on the air, one
transmitting, so the read-only examples have something to show. Checks --help, the read-only examples,
the setters, the frequency change (--yes, the refusal without a terminal, the clients coming back by
themselves), the Python station (atmos_station.py: REST + WebSocket, hears the other station's tone,
reconnects after a frequency change), and the token and login (--user/--password, $ATMOS_WEB_*) handling.

The SWPC refresh (`atmos_spaceweather.py swpc`) is not run: it would fetch from NOAA, and the tests never
touch the network. Needs ../server/atmos-server and ../examples/atmos-client built. About 10 s.
"""
import json
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "..", "server", "atmos-server")
CLIENT = os.path.join(HERE, "..", "examples", "atmos-client")
EX = os.path.join(HERE, "..", "examples", "python")
SCRIPTS = ["atmos_api.py", "atmos_state.py", "atmos_spaceweather.py", "atmos_clock.py", "atmos_frequency.py", "atmos_watch.py",
           "atmos_station.py"]

passed = failed = 0


def check(ok, what):
    global passed, failed
    print("  %s  %s" % ("PASS" if ok else "FAIL", what), flush=True)
    if ok:
        passed += 1
    else:
        failed += 1


def start_server(extra, cache):
    env = dict(os.environ)
    for v in ("ATMOS_WEB_TOKEN", "ATMOS_WEB_USER", "ATMOS_WEB_PASSWORD", "ATMOS_STATION_PASSWORD"):
        env.pop(v, None)
    p = subprocess.Popen([SERVER, "--bind", "127.0.0.1", "--port", "0", "--threads", "1", "--restart-min-interval", "3", "--station-loss", "0",
                          "--cache", cache, "--utc", "2026-12-06 18:00", "--no-es"] + extra,
                         stdout=subprocess.PIPE, stderr=None if os.environ.get("PY_TEST_VERBOSE") else subprocess.DEVNULL, env=env, text=True)
    port = int(p.stdout.readline().split()[2])
    return p, port, port


def run(script, *args, env_token=None, env=None, stdin=subprocess.DEVNULL, timeout=60):
    e = dict(os.environ)
    for v in ("ATMOS_WEB_TOKEN", "ATMOS_WEB_USER", "ATMOS_WEB_PASSWORD", "ATMOS_STATION_PASSWORD", "ATMOS_URL"):
        e.pop(v, None)
    if env_token:
        e["ATMOS_WEB_TOKEN"] = env_token
    e.update(env or {})
    env = e
    r = subprocess.run([sys.executable, os.path.join(EX, script)] + list(args), cwd=EX, env=env, stdin=stdin,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
    return r.returncode, r.stdout


def main():
    for f in (SERVER, CLIENT):
        if not os.access(f, os.X_OK):
            print("python_examples_test: %s not built" % f)
            return 1
    cache = tempfile.mkdtemp(prefix="atmos-py-test-")
    print("python_examples_test: examples/python against a test server")
    for s in SCRIPTS:
        rc, out = run(s, "--help")
        check(rc == 0 and "usage:" in out, "%s --help" % s)

    srv, port, web = start_server([], cache)
    url = "http://127.0.0.1:%d" % web
    clients = [subprocess.Popen([CLIENT, "--port", str(port), "--call", "W0PYA", "--lat", "39.74", "--lon", "-104.99", "--tone", "1000",
                                 "--tx-at", "0.5", "--tx-len", "30", "--duration", "40"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL),
               subprocess.Popen([CLIENT, "--port", str(port), "--call", "K0PYB", "--lat", "39.1", "--lon", "-94.58", "--duration", "40"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)]
    try:
        time.sleep(2.0)
        rc, out = run("atmos_api.py", "--url", url)
        ok = rc == 0
        try:
            ok = ok and json.loads(out)["centre_khz"] == 14300
        except ValueError:
            ok = False
        check(ok, "atmos_api.py prints the state as JSON")

        rc, out = run("atmos_state.py", "--url", url)
        check(rc == 0 and "14 300.0 kHz" in out and "W0PYA" in out and "K0PYB" in out and "->" in out, "atmos_state.py summary (frequency, stations, paths)")
        rc, out = run("atmos_state.py", "--url", url, "--json")
        check(rc == 0 and '"centre_khz"' in out, "atmos_state.py --json")

        rc, out = run("atmos_watch.py", "--url", url, "--count", "2", "--interval", "0.3", "--all")
        check(rc == 0 and "transmitting: W0PYA" in out and "W0PYA" in out and "K0PYB" in out and " dB" in out,
              "atmos_watch.py shows the transmitting station and its path SNR")

        rc, out = run("atmos_spaceweather.py", "--url", url, "manual", "--sfi", "180", "--kp", "5")
        check(rc == 0 and "source manual" in out and "180.00" in out and "5.00" in out, "atmos_spaceweather.py manual --sfi 180 --kp 5")
        rc, out = run("atmos_spaceweather.py", "--url", url, "manual", "--kp", "11")
        check(rc != 0 and "400" in out and "kp" in out, "atmos_spaceweather.py: Kp 11 refused with the server's message")
        rc, out = run("atmos_spaceweather.py", "--url", url, "iono", "--foF2", "9.5")
        check(rc == 0 and "foF2=9.5" in out, "atmos_spaceweather.py iono --foF2 9.5")
        rc, out = run("atmos_spaceweather.py", "--url", url, "iono", "--clear", "foF2")
        check(rc == 0 and "none (model)" in out, "atmos_spaceweather.py iono --clear foF2")
        rc, out = run("atmos_spaceweather.py", "--url", url, "show")
        check(rc == 0 and "source manual" in out, "atmos_spaceweather.py show")

        rc, out = run("atmos_clock.py", "--url", url, "--utc", "2026-06-21 12:00", "--rate", "60")
        check(rc == 0 and "2026-06-21T12" in out and "x60" in out, "atmos_clock.py --utc ... --rate 60")
        rc, out = run("atmos_clock.py", "--url", url, "--now")
        check(rc == 0 and "LIVE" in out, "atmos_clock.py --now")

        rc, out = run("atmos_frequency.py", "--url", url, "7200")
        check(rc != 0 and "WARNING" in out and "W0PYA" in out and "not confirmed" in out, "atmos_frequency.py 7200 without --yes and no terminal: warns, refuses")
        rc, out = run("atmos_state.py", "--url", url)
        check("14 300.0 kHz" in out, "... and nothing changed")
        # the Python station: hears W0PYA's tone, and rides through the frequency change below
        wav = os.path.join(cache, "py-heard.wav")
        st = subprocess.Popen([sys.executable, os.path.join(EX, "atmos_station.py"), "--url", url, "--call", "N0PY", "--lat", "39.0",
                               "--lon", "-94.5", "--seconds", "6", "--record", wav], cwd=EX, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        time.sleep(2.5)
        rc, out = run("atmos_frequency.py", "--url", url, "7200", "--yes")
        check(rc == 0 and "now on 7 200.0 kHz" in out and "3 station(s) disconnected" in out, "atmos_frequency.py 7200 --yes: moved, 3 stations disconnected")
        sout = st.communicate(timeout=30)[0]
        check(st.returncode == 0 and "registered N0PY" in sout and "still registered" in sout and "done: 6.0 s heard" in sout and "7200.0 kHz" in sout,
              "atmos_station.py: registered, reconnected after the frequency change keeping its id, heard 6 s, ended on 7200 kHz")
        try:
            import wave
            import array
            with wave.open(wav) as w:
                x = array.array("h", w.readframes(w.getnframes()))
            loud = max(abs(v) for v in x[:9600 * 2]) if len(x) > 9600 else 0
            check(w.getframerate() == 9600 and len(x) >= 9600 * 5 and loud > 1000, "atmos_station.py recorded %d samples, W0PYA's tone audible (peak %d)" % (len(x), loud))
        except Exception as e:
            check(False, "atmos_station.py's recording: %s" % e)
        time.sleep(1.5)
        rc, out = run("atmos_state.py", "--url", url)
        check(rc == 0 and "7 200.0 kHz" in out and "W0PYA" in out and "K0PYB" in out, "atmos-client stations came back by themselves on 7200 kHz")
        rc, out = run("atmos_frequency.py", "--url", url, "7200", "--yes")
        check(rc == 0 and "already on" in out, "atmos_frequency.py to the same frequency: nothing to do")
        rc, out = run("atmos_frequency.py", "--url", url, "40000", "--yes")
        check(rc != 0 and "400" in out, "atmos_frequency.py 40000: refused (range)")
        time.sleep(3.1)   # this test server allows one band restart every 3 s (--restart-min-interval 3)
        rc, out = run("atmos_frequency.py", "--url", url, "--restart", "--yes")
        check(rc == 0 and "restarted" in out, "atmos_frequency.py --restart --yes")
    finally:
        for c in clients:
            c.kill()
            c.wait()
        srv.terminate()
        srv.wait()

    srv, port, web = start_server(["--web-token", "pyt0ken"], cache)
    url = "http://127.0.0.1:%d" % web
    try:
        rc, out = run("atmos_state.py", "--url", url)
        check(rc == 0 and "need the token" in out, "token server: reads stay open")
        rc, out = run("atmos_spaceweather.py", "--url", url, "manual", "--sfi", "150")
        check(rc != 0 and "401" in out, "token server: a change without the token gets 401")
        rc, out = run("atmos_spaceweather.py", "--url", url, "--token", "pyt0ken", "manual", "--sfi", "150")
        check(rc == 0 and "150.00" in out, "token server: --token works")
        rc, out = run("atmos_clock.py", "--url", url, "--rate", "10", env_token="pyt0ken")
        check(rc == 0 and "x10" in out, "token server: $ATMOS_WEB_TOKEN works")
    finally:
        srv.terminate()
        srv.wait()

    srv, port, web = start_server(["--web-user", "op", "--web-password", "hunter2"], cache)
    url = "http://127.0.0.1:%d" % web
    try:
        rc, out = run("atmos_state.py", "--url", url)
        check(rc != 0 and "401" in out, "login server: reads need the login (401 without)")
        rc, out = run("atmos_state.py", "--url", url, "--user", "op", "--password", "hunter2")
        check(rc == 0 and "need the login" in out, "login server: --user/--password works")
        rc, out = run("atmos_state.py", "--url", url, "--user", "op", "--password", "wrong")
        check(rc != 0 and "401" in out, "login server: a wrong password gets 401")
        rc, out = run("atmos_spaceweather.py", "--url", url, "manual", "--kp", "4", env={"ATMOS_WEB_USER": "op", "ATMOS_WEB_PASSWORD": "hunter2"})
        check(rc == 0 and "4.00" in out, "login server: $ATMOS_WEB_USER/$ATMOS_WEB_PASSWORD work for changes")
        rc, out = run("atmos_station.py", "--url", url, "--call", "K0LOG", "--lat", "40", "--lon", "-100", "--seconds", "1")
        check(rc == 0 and "done: 1.0 s heard" in out, "login server: a station registers without the login (stations stay open)")
    finally:
        srv.terminate()
        srv.wait()
    for f in os.listdir(cache):
        os.remove(os.path.join(cache, f))
    os.rmdir(cache)
    print("python_examples_test: %d passed, %d failed" % (passed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
