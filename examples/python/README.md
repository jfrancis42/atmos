# Python examples for the atmos-server REST API

Standard library only, Python 3.8 or later, Linux / macOS / Windows. Every script has `--help` and a
docstring. The API itself is documented in [`docs/api.md`](../../docs/api.md); the audio WebSocket in
[`docs/server.md`](../../docs/server.md).

| script | what it does |
|---|---|
| `atmos_api.py` | the reusable module: `AtmosClient` (every REST endpoint), `WebSocket` (a one-file RFC 6455 client), `parse_audio()`, and the shared command-line options. Run on its own it prints `GET /api/state` |
| `atmos_state.py` | a one-screen summary: frequency, clock, space weather and its sources, ionosphere, stations, paths, who may change what (`--json` for the raw state) |
| `atmos_spaceweather.py` | `manual --sfi 150 --kp 4` (manual space weather), `swpc [--wait]` (back to live NOAA SWPC values; **fetches from NOAA**), `show`, `iono --foF2 9.5` / `iono --clear foF2` |
| `atmos_clock.py` | `--utc "2026-06-21 12:00"`, `--now`, `--rate 60` |
| `atmos_frequency.py` | change the centre frequency (`7185`) or restart the band (`--restart`). **Disruptive**: shows who would be cut off and asks first; `--yes` for scripts; refuses without a terminal and without `--yes` |
| `atmos_watch.py` | live view: who is transmitting and who hears them at what SNR (`--interval`, `--count`, `--all`) |
| `atmos_station.py` | a whole station: registers, streams audio over its WebSocket in lockstep, records what it hears to a WAV, optionally transmits a tone, **reconnects by itself** after a frequency change, band restart or server restart |

## Connecting

Every script takes:

- `--url ADDR` (or `--server ADDR`) — the server (default `$ATMOS_URL`, else `http://127.0.0.1:8080`):
  `host` tries `https://host`, then `http://host` and `http://host:8080`; `host:port` tries https then
  http on that port; `https://...` / `http://...` only that. Plain http to another machine prints a
  WARNING on stderr (passwords and tokens are then unencrypted). Same rules as atmos-client and
  atmos-radio: [`docs/api.md`](../../docs/api.md#clients-server-addresses-https-and-the-fallback-to-http)
- `--ca-file FILE` — trust only the CA certificates in that PEM file (default `$ATMOS_CA_BUNDLE`, else the
  system's); `--insecure` — do not check the certificate (warns). A certificate that fails the check is
  an error, never a reason to fall back to http
- `--user NAME --password PASS` — the login on a server run with `--web-user`/`--web-password` (default
  `$ATMOS_WEB_USER` / `$ATMOS_WEB_PASSWORD`; prefer the variables, a command line is visible to other users)
- `--token TOKEN` — the admin token on a server run with `--web-token` (default `$ATMOS_WEB_TOKEN`)
- registering a station on a server run with `--station-password`: `$ATMOS_STATION_PASSWORD`

Authentication is off on a default server, so none of these is needed there. Over plain HTTP the
password and token are readable on the network: use a TLS proxy in front for anything public; the scripts
then use https for the REST calls and `wss://` for `atmos_station.py`'s audio (Python's `ssl` module, still
standard library only). With Python 3.13 and later the certificate check is strict (RFC 5280): a home-made
CA certificate needs `basicConstraints=critical,CA:TRUE` and `keyUsage=keyCertSign`.

## Examples

```
./atmos_state.py --url atmos.example.org          # https, else http (warns)
./atmos_state.py --url http://atmos:8080
./atmos_spaceweather.py manual --sfi 180 --kp 5
./atmos_spaceweather.py iono --foF2 9.5
./atmos_clock.py --utc "2026-06-21 12:00" --rate 60
./atmos_watch.py --interval 1
./atmos_frequency.py 7185            # asks first; every station is cut off and reconnects
./atmos_station.py --call N0CALL --lat 39.5 --lon -104.7 --seconds 20 --record heard.wav
```

In your own code:

```python
from atmos_api import AtmosClient, parse_audio

api = AtmosClient("atmos.example.org")             # user=..., password=... or token=...; ca_file=..., insecure=...
print(api.state()["wx"]["sfi"])
api.settings(kp=5, foF2=None)                      # None clears an override

reg = api.register_station(call="N0CALL", lat=39.5, lon=-104.7)
ws = api.open_audio(reg)
while True:
    kind, data = ws.recv()                         # pings are answered inside recv()
    if kind == "binary":
        seq, flags, samples = parse_audio(data)    # 192 samples at 9600 Hz every 20 ms
        ws.send_audio(seq, [0] * len(samples))     # answer every block (lockstep)
    elif kind == "close":
        break                                      # code 4001: frequency changed; see atmos_station.py
api.delete_station(reg["id"], reg["token"])
```

> **Warning:** `set_frequency(..., confirm=True)` and `restart(confirm=True)` disconnect every station on
> the server. Never call them from a loop or a timer; the server allows one every 3 s.

The tests run every script against a test server: `tests/python_examples_test.py` (part of `make test`).
