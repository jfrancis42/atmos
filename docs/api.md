# atmos-server REST API (version 2)

atmos-server 2.x has **one port** (default 8080) for everything: the web page, this REST API, and each
station's audio WebSocket (`docs/server.md`, "The audio WebSocket"). Everything a client controls goes
through REST; the WebSocket carries audio and a few server-pushed events, nothing else.

Python examples using this API (standard library only): [`examples/python/`](../examples/python/README.md).

- [Conventions](#conventions)
- [Authentication](#authentication)
- [Admin endpoints](#admin-endpoints): `GET /api/state`, `POST /api/settings`, `POST /api/swpc/refresh`,
  `POST /api/frequency` (**disruptive**), `POST /api/restart` (**disruptive**)
- [Station endpoints](#station-endpoints): `POST /api/stations`, `GET /api/stations`,
  `GET|PATCH|DELETE /api/stations/{id}`, the audio WebSocket `GET /ws/stations/{id}`
- [Status codes](#status-codes), [rate limits](#rate-limits), [persistence](#persistence)
- [Clients: server addresses, https and the fallback to http](#clients-server-addresses-https-and-the-fallback-to-http)
  (atmos-client, atmos-radio, the client library, the Python examples), and an
  [nginx configuration](#tls-in-front-nginx) for a public server

## Conventions

- **Base URL:** `http://HOST:8080` (`--bind` / `--port` change it). The server itself speaks plain HTTP;
  for https put a TLS proxy in front ([nginx below](#tls-in-front-nginx)), e.g. `https://HOST` on 443.
  `GET /healthz` answers `ok` (text/plain) and is never authenticated.
- **Bodies are JSON** and every `POST` / `PATCH` must carry `Content-Type: application/json` (else **415**)
  and a `Content-Length` (else **411**; chunked bodies get **501**). Bodies are at most 64 KiB. A cross-site
  HTML form cannot send that content type without a CORS preflight, and this server never answers one, so
  another web page open in a LAN user's browser cannot drive the API.
- **Errors** are `{"error": "a sentence saying what was wrong"}` with a 4xx/5xx status. A request is
  validated as a whole before anything changes: one bad field and nothing is applied.
- **Times** are UTC (`"2026-12-06T18:00:05Z"`, or seconds since 1970 in `*_t` fields). Frequencies are kHz.
- Unknown fields are refused (**400**), so a typo never passes silently.

## Authentication

**All of it is off by default.** Then anyone who can reach the port can change the band, move it, restart
it, and register stations. The page and the startup log say so. Three independent switches:

| switch | protects | how a client authenticates |
|---|---|---|
| `--web-user NAME --web-password PASS` (or `$ATMOS_WEB_USER` / `$ATMOS_WEB_PASSWORD`, or `--web-password-file FILE`) | the admin endpoints, and **also the page and every read** unless `--web-public-reads` | HTTP Basic: `Authorization: Basic base64(user:password)` |
| `--web-token SECRET` (or `$ATMOS_WEB_TOKEN`) | the admin changes; with a token alone the page and reads stay open | `Authorization: Bearer SECRET` |
| `--station-password P` (or `$ATMOS_STATION_PASSWORD`) | registering a station | `X-Atmos-Station-Password: P` on `POST /api/stations` |
| `--tx-password P` (or `$ATMOS_TX_PASSWORD`) | **transmitting**: anyone may register and listen; a station registered without it is receive-only | `X-Atmos-TX-Password: P` on `POST /api/stations` (the admin login/token also counts) |

- With a login **and** a token, either one authorises an admin request (the token is meant for scripts).
- A request that needs credentials and lacks them gets **401** with `WWW-Authenticate: Basic realm="atmos"`
  when a login is set (browsers then ask for it), or `WWW-Authenticate: Bearer realm="atmos"` with a token
  only. The web page sends `X-Atmos-UI: 1`; for it the challenge is not `Basic`, so the browser does not pop
  up its own dialog on top of the page's sign-in box.
- Comparisons are constant-time. Refused changes are logged with the client address.
- **Stations** are never asked for the admin credentials. A station's own requests (`GET`/`PATCH`/`DELETE
  /api/stations/{id}`, its WebSocket) are authorised by the **session token** it got when it registered.
  The admin credentials also work for `PATCH`/`DELETE` on any station.
- `GET /api/state` reports what is switched on: `"auth": {"login", "token", "reads_need_login",
  "station_password", "tx_password"}` and `"auth_required"` (true when any admin credential is set).
- **Read-only for everyone, read/write with the password:** `--web-user U --web-password P --web-public-reads`
  (anyone may look; every change needs the login), plus `--tx-password T` (anyone may listen; only stations
  that know `T` may transmit).
- **Receive-only stations.** With `--tx-password`, a registration without `X-Atmos-TX-Password` (or the admin
  credentials) succeeds with `"tx_allowed": false`: the server ignores that station's PTT flag and audio, so
  it is never keyed and nobody hears it. A **wrong** TX password is refused (401) rather than quietly
  registered receive-only, so a typo is noticed. `tx_allowed` is in the registration answer, the `welcome`
  event, the station JSON and the `status` event's `you`; clients older than 2.0.2 ignore it.
- **Public positions.** Anyone not presenting the admin credentials sees **other** stations' positions rounded
  to 0.1° (about 10 km) and distances rounded to 10 km, in every read: the station list, `/api/state` and the
  audio socket's `status` events. Exact distances from several listeners would otherwise give a station's
  position away. A station's own position comes back exact in its own registration, `GET` and `PATCH`
  answers; the admin login/token sees everything exact; the propagation always uses the exact values.
  `/api/state` says which in `"positions"`. With no credentials configured at all, everyone sees the rounded
  view.
- **Failed credentials are throttled:** 10 failures (admin login or token, station or TX password, station
  token) from one client address within 5 minutes hold that address off with **429** for 5 minutes, including
  its right password. Refused changes are logged at most once per address per 10 s, with a count.

### Running a server in public

- Put it behind a TLS reverse proxy (nginx: `docs/server.md`, "Behind nginx with TLS"). The atmos clients
  (2.0.2 and later) try `https://host` (443) first, then `http://host` (80), then `http://host:8080`, and warn
  when they end up on plain HTTP.
- Tell the server about the proxy: `--trusted-proxy ADDR` (repeatable). Then the proxy's `X-Forwarded-For` (the
  last hop) names the client in the log and for the per-address limits, and the proxy is exempt from the
  per-address connection cap. **Without it every client counts as the proxy:** four stations would fill the
  per-address station limit for everybody, and one password guesser would lock everyone out. The server logs a
  warning the first time a request with `X-Forwarded-For` arrives from an untrusted address.
- Per-address limits: 8 HTTP connections, `--max-per-address` live stations (default 4; the admin is
  exempt). Band restarts at most one per `--restart-min-interval` (default 10 s).
- **DNS rebinding:** with **no** login or token set, the admin endpoints accept changes only for a `Host` that
  is an IP address, `localhost`, or a name given with `--allowed-host` (repeatable); any other name gets
  **421**. This stops a web page in a LAN user's browser from reaching an open server through a name of its
  own. With a login or token set, the credentials already stop it.
- Anonymous reads do not show the state-file path or the cache directory.
- Prefer the station token in the `X-Atmos-Station-Token` header; the `?token=` form for WebSockets ends up in
  proxy access logs (the nginx example logs paths without query strings).

> **Plain HTTP sends the password and the tokens readable by anyone on the path.** Basic authentication is
> base64, not encryption. Use these switches as a lock on a network you trust, and put a TLS proxy (nginx,
> Caddy, ...; [below](#tls-in-front-nginx)) in front before exposing the port beyond it. The atmos clients
> try https first and warn when they end up on plain http. Prefer the environment variables or
> `--web-password-file`: a command line is visible to every user of the machine (`ps`).

## Admin endpoints

### `GET /api/state`

Everything the web page shows. Needs the login when one is set (unless `--web-public-reads`) or the token
when a login is set; open otherwise. Example (abridged, captured from a test server):

```json
{"version": "2.0.0", "server": "atmos-server 2.0.0", "auth_required": false,
 "auth": {"login": false, "token": false, "reads_need_login": false, "station_password": false},
 "centre_khz": 7185, "centre_khz_live": true, "segment_lo_khz": 7183.5, "segment_hi_khz": 7186.5,
 "last_restart": {"utc": "2026-12-09T17:10:11Z", "reason": "frequency_change", "from_khz": 7200,
                  "centre_khz": 7185, "disconnected": 2},
 "state_file": {"path": "/state/settings.json", "error": null},
 "clock": {"sim_utc": "2026-12-06T18:00:02Z", "sim_t": 1796580002, "compress": 1,
           "wall_utc": "2026-12-09T17:10:11Z", "wall_t": 1796836212, "offset_s": -256209.4, "live": false},
 "wx": {"source": "manual",
        "sfi": {"value": 120, "source": "manual", "text": "manual", "manual": 120},
        "kp":  {"value": 2, "source": "manual", "text": "manual", "manual": 2},
        "r12": {"value": 71.1, "source": "derived", "text": "derived from SFI (ITU-R P.371)", "manual": null},
        "swpc": {"network": true, "available": false, "fetching": false, "loaded_utc": null,
                 "sfi": {"value": null, "source": "none", "age_s": null, "time_tag": ""}, "kp": {...}, "ssn": {...},
                 "notes": []}},
 "iono": {"ref": {"lat": 39.42, "lon": -99.785, "what": "midpoint of 2 stations"},
          "foF2": {"value": 8.29, "override": null}, "foE": {"value": 3.03, "override": null},
          "hmF2": {"value": 320.7, "override": null}, "foEs": {"value": 0, "override": null},
          "muf3000": {"value": 24.86, "override": null}, "m3000": 3.0,
          "model": {"model": "ccir", "live_enabled": true, "essn": 44.4, "essn_utc": "2026-12-09T17:10:02Z",
                    "source": "kc2g", "ionosondes_used": 27, "ionosondes_listed": 101,
                    "correction_here": {"foF2_factor": 1.002, "weight": 0.007,
                                        "nearest": "MHJ45 Millstone Hill, MA, USA", "nearest_km": 1977.8}}},
 "sporadic_e": {"random": true, "seed": 1, "fixed_foEs": null},
 "stations": [{"id": 1, "call": "W0AAA", "lat": 39.74, "lon": -104.99, "noise": "residential",
               "antenna": {"type": "dipole", "height_m": 10}, "tx_w": 100, "keying": "vox", "keyed": false,
               "last_tx_s": null, "noise_dbm_3k": -90.4, "foF2": 8.28, "muf3000": 24.85, "connected": true}],
 "paths": [{"from": 1, "to": 2, "snr_db": 18.9, "verdict": "open", "mode": "1F2", "audible": true,
            "dist_km": 896.5, "taps": 3}],
 "stats": {"stations": 2, "max_stations": 16, "load": 0.005, "late_ticks": 0, "uptime_s": 2.1, "tick": 107}}
```

- `wx.*.source`: `swpc` (fetched), `cache` (the SWPC cache; `text` gives its age), `kc2g` / `kc2g-cache`
  (`r12` only: KC2G's effective sunspot number, fetched or cached), `manual`, `default`, or
  for R12 `derived`. `wx.swpc` is the last SWPC load whether or not it is in use; `notes` lists what that
  load logged (fetch failures, cache fallbacks).
- `iono` is the model at one reference point (the midpoint of the stations; 40N 95W with none). Each
  station also carries its own control-point `foF2` and `muf3000`.
- `stations` / `paths` come from a snapshot the mixer publishes every 200 ms. `keyed` = transmitting in that
  tick; `last_tx_s` = seconds since it last transmitted (`null`: not yet); `connected` = its audio WebSocket
  is open (a registered station without one is kept for the grace period). `paths` are ordered pairs
  (`from` transmits, `to` listens).
- `last_restart` is the most recent frequency change or band restart (`null` if none since start);
  `state_file` is `null` without `--state`.
  `iono.model` says which climatology runs (`ccir`, `ursi` or `parametric`, `--iono-model`) and, with
  the SWPC source and `--now`, what prop.kc2g.com supplied: the effective sunspot number (used as R12 unless
  `ssn` is set by hand; `wx.r12.source` is then `kc2g`), how many ionosondes are recent enough to correct the
  maps, and the correction at the reference point (`foF2_factor`, its weight against the map, and the
  nearest ionosonde). `correction_here` is absent when no ionosonde is in use.

### `POST /api/settings`

A partial update: any of the keys below. Admin credentials when any are set. **200** + the new state.

| key | value | effect |
|---|---|---|
| `wx_source` | `"swpc"` \| `"manual"` | to manual: SFI/Kp/R12 start from the values in use (the band does not jump); to SWPC: the overrides are cleared and a fetch runs if one is due |
| `sfi` (50–400), `kp` (0–9), `ssn` or `r12` (0–400) | number, or `null` | manual value; under SWPC a number **overrides** the fetched value and `null` clears the override; `ssn: null` = derived from SFI |
| `foF2` (0.5–30 MHz), `foE` (0.3–10), `hmF2` (100–800 km), `foEs` (0.5–30), `muf3000` (1–60) | number, or `null` / `0` | global ionosphere override (as `--foF2` etc.); `null` or 0 = back to the model |
| `sporadic_e` | bool | random sporadic-E patches on/off |
| `es_seed` | integer ≥ 0 | their seed |
| `utc` | `"now"` or `"YYYY-MM-DD HH:MM"` (UTC, 1950–2099) | jump the simulated clock |
| `compress` | number, (0, 100000] | the clock rate (× real time; audio is always real time) |
| `centre_khz` / `khz` | — | **409**: use `POST /api/frequency` |

Changes take effect at the mixer's next tick (20 ms) and force a propagation recompute (32 pairs a tick:
16 stations' 240 pairs in ~160 ms), not after the `--recompute` interval. A clock change is waited for (up
to 300 ms) so the reply already shows it.

```
curl -s -X POST -H 'Content-Type: application/json' -d '{"kp":5,"foF2":null}' http://atmos:8080/api/settings
```

### `POST /api/swpc/refresh`

Body `{}`. Source := SWPC, SFI/Kp/SSN overrides cleared, fetch from NOAA SWPC now. **202** + the state
(`wx.swpc.fetching` stays true until the fetch is done; poll `/api/state`). See *Rate limits*.

### `POST /api/frequency` — DISRUPTIVE

> **Warning.** Moving the band **disconnects every station's audio** and cuts off any over in progress;
> every propagation path starts again. Registrations are kept (ids, tokens, settings), and atmos 2.x clients
> (`atmos-client`, `atmos-radio`, the client library, `examples/python/atmos_station.py`) reconnect by
> themselves within a second or two and follow the new centre. Any other client has to notice the close
> and reconnect on its own. Do not drive this from a loop or a timer: one band restart is allowed every
> 3 s, and each one drops everybody.

Body: `{"khz": 7185, "confirm": true}` (`centre_khz` is accepted for `khz`). 1000–30000 kHz, rounded to
0.1 kHz. Admin credentials when any are set.

- Without `"confirm": true`: **409** and nothing happens; the body says who would be cut off:
  ```json
  {"error": "changing the frequency from 7200.0 to 7185.0 kHz disconnects every station (2 registered now) ...",
   "confirm_required": true, "stations": 2, "calls": ["W0AAA", "K0BBB"], "centre_khz": 7200, "new_khz": 7185}
  ```
- With it: **200** + the state, plus `"changed": true` and `"disconnected": N` (audio connections closed).
  Every station's WebSocket first gets a `closing` event, then a Close with code **4001** (see
  `docs/server.md`). Already on that frequency: **200** with `"changed": false` and nobody is disturbed.
- Out of range: **400**. Within 3 s of the last band restart: **429** with `Retry-After`.
- With `--state` the new frequency is saved and survives a server restart.

### `POST /api/restart` — DISRUPTIVE

> **Warning.** A band restart **drops every registration** and closes every audio WebSocket (code **4002**),
> resets every path and noise generator, at the current settings and frequency. Each station must register
> again (atmos 2.x clients do it by themselves; they get a new id and token). The same 3 s limit applies.

Body `{"confirm": true}`; without it **409** as above. **200** + the state with `"disconnected": N`.

## Station endpoints

Registering is open unless `--station-password` is set; admin credentials are never needed for it.

### `POST /api/stations` — register

```json
{"call": "W0AAA", "lat": 39.74, "lon": -104.99, "noise": "residential", "antenna": {"type": "dipole", "height_m": 10},
 "tx_w": 100, "keying": "vox", "interference": true}
```

- required: `call` (1–16 of A–Z 0–9 / -, upper-cased; unique on the frequency), `lat` (−90…90), `lon`
  (−180…180).
- `noise`: `business` (also `urban`, `industrial`, `city`) \| `residential` (default) \| `rural` \| `quiet`.
- `antenna`: `type` = `isotropic` \| `dipole` (default, 10 m) \| `vertical` \| `yagi` \| `loop`, with `height_m`
  (0–300), and `gain_dbi` (−10…25), `fb_db` (0–60), `azimuth_deg` (−360…360), `efficiency_db` (−30…0) as in
  `hfprop.hpp`'s `Antenna`. Numbers must be finite JSON numbers (no `NaN`, `Infinity`).
- `tx_w`: watts, (0, 10000], default 100. `keying`: `vox` (default: keyed by the PTT flag **or** audio above
  the VOX threshold, 20 ms hang) or `ptt` (the flag only). `interference`: site interference for this
  receiver (default true).
- `rate` and `proto`, if present, must be 9600 and 2.

**201** with `Location: /api/stations/{id}` and:

```json
{"proto": 2, "server": "atmos-server 2.0.0", "id": 1, "call": "W0AAA", "rate": 9600, "block": 192,
 "centre_khz": 7200, "noise_dbfs": -60, "tx_ref_rms": 5657, "keying": "vox", "vox_threshold": 500,
 "interference": true, "fading": true, "max_stations": 16,
 "token": "3b4653be58b370923a9cbee90cdabd34",
 "ws_url": "/ws/stations/1?token=3b4653be58b370923a9cbee90cdabd34", "ws_path": "/ws/stations/1", "grace_s": 30,
 "station": {"id": 1, "call": "W0AAA", "lat": 39.74, "lon": -104.99, "noise": "residential",
             "antenna": {"type": "dipole", "height_m": 10}, "tx_w": 100, "keying": "vox", "interference": true,
             "connected": false}}
```

Keep `token` (128 random bits): it authorises everything else this station does. Then open `ws_url` on the
same host and port. The answer also has `"tx_allowed"` (false: registered receive-only, see
Authentication). Errors: **400** (a field, with its name in the message), **401** (station password, or a
wrong TX password), **409** (that call is already on the frequency), **415**, **429** (this client address
already has `--max-per-address` stations), **503** with `Retry-After` (server full, `--max-stations`).

**Grace period.** A registration whose audio WebSocket is closed (or never opened) for `--station-grace`
seconds (default **30**) is removed. Within it a reconnecting client keeps its id, token and settings, and
others keep seeing it in the station list with `"connected": false`.

### `GET /api/stations`

`{"centre_khz": 7200, "max_stations": 16, "stations": [ {station}, ... ]}`. Same access rule as
`/api/state`.

### `GET /api/stations/{id}`

The station, `centre_khz` (read this after a disconnect: it is how a client learns the band moved) and
`status` (that station's view of the band, the same JSON as the WebSocket's `status` event). Its own
`X-Atmos-Station-Token`, or the read rule of `/api/state`. **404** when the station is gone (deleted, grace
period over, band restart, server restarted): register again.

### `PATCH /api/stations/{id}`

Any of `lat`+`lon` (together), `noise`, `antenna`, `tx_w`, `keying`, `interference`; `call` cannot change
(**400**). Authorised by `X-Atmos-Station-Token: <token>` (or the admin credentials). **200** + the station.
Applied by the mixer at its next tick (20 ms): that station's paths are recomputed and its noise generator
rebuilt.

```
curl -s -X PATCH -H 'Content-Type: application/json' -H "X-Atmos-Station-Token: $TOKEN" \
     -d '{"tx_w": 5, "antenna": {"type": "vertical", "height_m": 2}}' http://atmos:8080/api/stations/1
```

### `DELETE /api/stations/{id}`

Leave. Same authorisation as PATCH. **200** `{"deleted": id}`; its WebSocket closes with code **4000**.

### `GET /ws/stations/{id}?token=TOKEN` — the audio WebSocket

The WebSocket handshake (RFC 6455, version 13). The token can also come as `X-Atmos-Station-Token`. **101**
on success; **401** wrong token, **404** no such station, **400** missing upgrade headers or a bad key,
**426** another WebSocket version. Frames, events and close codes: `docs/server.md`, "The audio WebSocket".

## Status codes

| code | when |
|---|---|
| 200 / 201 / 202 | done / registered / SWPC fetch started |
| 101 | WebSocket accepted |
| 400 | invalid JSON or field (the message names it), bad WebSocket handshake |
| 401 | credentials missing or wrong (admin login/token, station token, station or TX password) |
| 404 | no such path or station |
| 405 | wrong method (`Allow` says which) |
| 408 | the request did not arrive within 10 s |
| 409 | `confirm` missing on a disruptive endpoint; call sign taken; `centre_khz` in `/api/settings` |
| 411 / 413 / 415 / 431 | no Content-Length / body over 64 KiB / not `application/json` / head over 16 KiB or 100 lines |
| 426 | WebSocket version other than 13 |
| 421 | a change for a `Host` that is not an address, `localhost` or `--allowed-host`, on a server with no credentials set |
| 429 | band restart within `--restart-min-interval` of the last; too many failed credentials from this address; too many stations from this address (`Retry-After` where it applies) |
| 501 | `Transfer-Encoding` (chunked bodies are not supported) |
| 503 | server full (stations), or more than 64 HTTP connections, or more than 8 from one address |

## Rate limits

- **SWPC:** a forced fetch (`POST /api/swpc/refresh`) runs at most once a minute. Inside that minute a
  refresh still happens, but each file is fetched only when its normal interval is due (SFI 1 h, Kp 15
  min, SSN 1 day; `"forced": false` in the reply). NOAA's servers are not ours to hammer, and the page may be
  public.
- **Band restarts** (`/api/frequency`, `/api/restart`): one per `--restart-min-interval`, default 10 s
  (**429** + `Retry-After`).
- **Failed credentials:** 10 in 5 minutes from one address → **429** for 5 minutes.
- **Per address:** 8 HTTP connections, `--max-per-address` live stations (default 4).
- The HTTP server also caps connections (64 in all), request sizes and times (see `docs/server.md`).

## Persistence

With `--state FILE`, what the API changes is saved (atomic write) in three groups, each restored whole at
startup **over** the command line, with a log line naming every restored group:

- `frequency` — `{"centre_khz": 7185}`
- `propagation` — the space-weather source, SFI/Kp/SSN, the ionosphere overrides, sporadic E and its seed,
  and `iono_model` / `iono_live` (set only from the command line or by editing the file; not by the API)
- `clock` — `{"live": true}` or `{"sim_t", "wall_t", "compress"}` (the simulated clock keeps running while
  the server is down, as if it had never stopped)

Stations are not persisted: after a server restart every client registers again (atmos 2.x clients do it
by themselves).

## Clients: server addresses, https and the fallback to http

`atmos-client`, `atmos-radio`, the client library (`include/atmos/client.hpp`, transport in
`include/atmos/net.hpp`) and the Python examples (`examples/python/atmos_api.py`) read a server address the
same way:

| `--server` | tried, in order |
|---|---|
| `host` | `https://host:443`, then `http://host:80`, then `http://host:8080` |
| `host:port` | `https://host:port`, then `http://host:port` |
| `https://host[:port]` (or `wss://`) | only that; port 443 by default |
| `http://host[:port]` (or `ws://`) | only that; port 80 by default |

A path after the address is ignored; IPv6 literals go in brackets (`[::1]:8080`). The first endpoint that
answers `GET /api/state` like an atmos server (200 with `"server": "atmos-server ..."`, or 401 with
`realm="atmos"`; a server run with `--no-web` answers 404 there and is recognised by `GET /healthz`
answering `ok`) is used for everything: the REST calls and the audio WebSocket (`wss://` over https,
`ws://` over http). The probe sends no credentials. `atmos-client --host H --port N` (the old form) is
plain `http://H:N`, as before; the clients' default is `http://127.0.0.1:8080`, a server on the same
machine.

So `--server atmos.example.org` reaches a public server behind a TLS proxy on 443, and the same command
still works against a LAN server on 8080 that has no proxy (the server needs no root to listen on 8080).

**The fallback to plain http warns.** Landing on plain http to another machine prints, on stderr (and on
atmos-radio's front panel, `PLAIN HTTP: NOT ENCRYPTED`):

```
WARNING: https failed (cannot connect to https://atmos.example.org: Connection refused); falling back to plain
http at http://atmos.example.org: all traffic, including the station token and any passwords, is unencrypted.
```

Asking for `http://` on purpose gets a shorter warning; plain http to `127.x.x.x`, `::1` or `localhost`
gets none (it never leaves the machine). The client library returns the text from
`Client::transport_warning()` and sends it as an `Event::Warning`.

**Certificates are always checked**: the chain against the trusted CAs and the host name (or IP address)
against the certificate. A certificate that fails is a **hard error, never a reason to try plain http**:
otherwise anyone on the path could force the downgrade by presenting a bad certificate. The message says
what failed, e.g. `certificate verification failed for https://atmos.example.org: certificate has expired`.
The fallback happens only when TLS cannot be set up at all: nothing listening, no answer, or the port
answering in plain HTTP instead of TLS. (An attacker who can block port 443 can still cause the fallback;
that is what the warning is for. Use `https://host` to forbid it.)

- `--ca-file FILE` (Python: `--ca-file`; library: `TlsOptions::ca_file`) trusts **only** the CA
  certificates in that PEM file, for a server with a private CA. Without it `$ATMOS_CA_BUNDLE` is used if
  set (the atmos AppImage sets it to the system's bundle), else the system's trust store (OpenSSL's
  default paths plus the usual bundle files on Linux; the Windows certificate store on Windows).
- `--insecure` skips the check entirely and warns (`certificate checking is off`); anyone on the path can
  then pose as the server.
- TLS 1.2 or later. Linux builds use OpenSSL (`-lssl -lcrypto`); the Windows build of atmos-radio uses
  Schannel, part of Windows, so the zip ships no TLS library and no CA bundle. Build the library with
  `-DATMOS_NO_TLS` (`make NO_TLS=1` in `examples/`) to do without OpenSSL: https is then refused and a
  bare host is tried over plain http only.

**`host:port` on a plain-HTTP port** is quick: a plain-HTTP server says nothing to a TLS hello (it waits
for a request line), so after 0.4 s with no answer the client asks the same port in plain HTTP, and uses
it (with the warning) if it answers as atmos; if it does not, the TLS handshake gets its full time (a slow
TLS server). A closed or filtered port costs at most 5 s per endpoint while probing.

**Reconnecting** keeps to the endpoint that worked. After 3 attempts in a row with no answer at all from
it, the client runs the whole list again from the start (the server may have moved from http to https or
back) and says so (`the server is now at http://... (was https://...)`, with the warning if it is plain
http now). The Python client does the same after 3 failed requests in a row.

**Testing without root:** `$ATMOS_BARE_PORTS` replaces the list tried for a bare host, e.g.
`ATMOS_BARE_PORTS=https:8443,http:8081,http:8080` (the C++ clients and the Python examples).

### TLS in front: nginx

atmos-server stays on plain HTTP (bind it to 127.0.0.1 when nginx runs on the same machine); nginx
terminates TLS and proxies everything, the WebSocket upgrade included. One server block for 443 and one
for 80; **port 80 must proxy, not redirect to https**, or the clients' plain-http fallback finds no atmos
server there (the probe does not follow redirects). Example for
`atmos.example.org` (a wildcard certificate works the same):

```nginx
map $http_upgrade $connection_upgrade { default upgrade; '' close; }

server {
    listen 443 ssl;
    listen [::]:443 ssl;
    server_name atmos.example.org;
    ssl_certificate     /etc/letsencrypt/live/example.org/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/example.org/privkey.pem;
    location / {
        proxy_pass http://127.0.0.1:8080;
        proxy_http_version 1.1;
        proxy_set_header Upgrade $http_upgrade;          # the audio WebSocket
        proxy_set_header Connection $connection_upgrade;
        proxy_set_header Host $host;
        proxy_read_timeout 3600s;                        # the server pings every 10 s; be generous
        proxy_send_timeout 3600s;
        proxy_buffering off;                             # audio every 20 ms: do not batch it
    }
}
server {
    listen 80;
    listen [::]:80;
    server_name atmos.example.org;
    location / { proxy_pass http://127.0.0.1:8080; proxy_http_version 1.1;
                 proxy_set_header Upgrade $http_upgrade; proxy_set_header Connection $connection_upgrade;
                 proxy_set_header Host $host; proxy_read_timeout 3600s; proxy_buffering off; }
}
```

`ssl_certificate` must be the **full chain** (leaf and intermediates): the clients do not fetch missing
intermediates. Behind a proxy every station appears to the server with the proxy's address, so the
server's logs of refused credentials show 127.0.0.1.
