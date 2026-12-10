# atmos-server — a shared, simulated HF frequency (atmos 2.x)

> **Status: work in progress.** It runs, it is tested end to end on one machine (loopback), its levels
> match the propagation model it is built on, and it runs in a container on a LAN. It has **not** been run
> with real modems or for long periods under load. The propagation underneath is the stage-1 parametric model (`docs/propagation.md`), which
> is itself an approximation that has not been validated against VOACAP or on-air statistics.

`atmos-server` simulates **one 3 kHz segment** of the HF spectrum (centre anywhere in 1000–30000 kHz)
shared by up to N stations. **One port** (default 8080) carries everything: the web page, the REST API
(**[`docs/api.md`](api.md)**: control, stations, settings) and each station's audio WebSocket (below).
Each station registers (`POST /api/stations`) its call sign, position, its
ITU-R P.372 man-made noise category and, optionally, its antenna and power. The server then streams back,
in real time, what that station's receiver hears:

- every other **keyed** station's audio, passed through the propagation of that **ordered pair**
  (`hfprop.hpp` → `hfsim::Channel` → `hfsim::Stream`: path loss, MUF, absorption, multipath, fading,
  Doppler), at the link SNR the model gives for the current simulated time;
- the listener's own **fixed noise floor** (always there, between overs too), impulsive static when the
  model says the floor is atmospheric or loud man-made, and **site interference** for its noise category;
- **half duplex**: while a station is keyed its receiver is muted (exact silence), as on one frequency.
  Two stations keyed at once both go out; everyone else hears both (a collision), and neither hears the
  other.

This is signum's `tools/simplex-sim` (two stations, one preset channel) generalised to N stations and a
per-pair propagation model. The mixing follows simplex-sim's rules: VOX keying with a short hang, exact
silence while keyed, and a noise floor fixed against a reference rather than following the signal.

## Quick start (one machine)

```
cd server && make                    # needs libcurl headers (libcurl4-openssl-dev); `make NO_CURL=1` without
cd ../examples && make atmos-client

../server/atmos-server --utc "2026-12-06 18:00" --sfi 120 --kp 2 &      # listens on 0.0.0.0:8080
./atmos-client --call W0AAA --lat 39.74 --lon -104.99 --tone 1000 --tx-at 2 --tx-len 3 --duration 8 &
./atmos-client --call K0BBB --lat 39.1 --lon -94.58 --record kc.wav --duration 8 --status
```

The clients default to `http://127.0.0.1:8080`; `--server HOST` points them elsewhere (https on 443 first,
then plain http on 80 and 8080, with a warning; `host:port`, `https://...`, `http://...` also work: see
`docs/api.md`, "Clients: server addresses, https and the fallback to http").
The web page is at `http://localhost:8080/`.

`kc.wav` (9600 Hz, mono, 16-bit) then holds Kansas City's receiver: the band noise, and from 2 s to 5 s
W0AAA's tone ~27 dB above it, fading. W0AAA's own recording is silent while it transmits.

### "Model the band as it is right now on 14300 kHz"

```
atmos-server --now --khz 14300
```

`--now` sets the simulated clock to the current UTC (locked to real time) and takes SFI, Kp and the
sunspot number from NOAA SWPC (see *Space weather* below). Anything given explicitly (`--sfi 150`) wins
over the fetched value.

## In a container

`Containerfile` (repository root) builds atmos-server on Debian 13 and runs it as an unprivileged user,
with the SWPC cache and the saved settings in `/state`:

```
podman build -t atmos-server -f Containerfile .
podman run -d --name atmos -p 8080:8080 -v atmos-state:/state atmos-server
podman run -d --name atmos -p 8080:8080 -v atmos-state:/state atmos-server --utc "2026-12-06 18:00" --sfi 120 --kp 2 \
    --khz 7100 --cache /state --state /state/settings.json      # options after the image replace the default command
```

The default command is `--now --khz 14300 --bind 0.0.0.0 --port 8080 --cache /state --state
/state/settings.json --threads 3` (`EXPOSE 8080`: one port for the page, the API and the audio). With
`--state` a frequency or settings change made from the page survives a container restart, and is restored
**over** the command line. Authentication is off unless you set it: `-e ATMOS_WEB_USER=... -e
ATMOS_WEB_PASSWORD=...` and/or `-e ATMOS_WEB_TOKEN=...`, and `-e ATMOS_STATION_PASSWORD=...` to restrict who
can register (see `docs/api.md`, "Authentication"; put TLS in front before exposing the port).

## Options

| option | default | meaning |
|---|---|---|
| `--now` | off | clock = now, space weather from SWPC |
| `--khz F` | 14300 | centre of the 3 kHz segment, 1000–30000 kHz |
| `--utc "Y-M-D H:M"` | now | simulated UTC at start |
| `--compress X` | 1 | the propagation clock runs X× real time; **audio is always real time** |
| `--wx manual\|swpc` | manual | space-weather source (`--now` implies swpc) |
| `--sfi --kp --ssn` | 120, 2, from SFI | manual space weather; with swpc, an explicit value overrides the fetch |
| `--foF2 --foE --hmF2 --foEs --muf3000` | model | global ionosphere overrides (as in `proptable`) |
| `--no-es`, `--es-seed N` | Es on | random sporadic-E patches off / their seed |
| `--iono-model M` | `ccir` | ionosphere climatology: `ccir` (CCIR Report 340 maps), `ursi` (URSI-88 foF2), `parametric` (the 0.x hand fit). docs/propagation.md |
| `--no-iono-live` | live on | with the SWPC source: do not fetch prop.kc2g.com (the effective sunspot number and the live ionosonde corrections). Fetched every 15 min with SWPC, cached in `--cache` |
| `--cache DIR` | `$XDG_CACHE_HOME/atmos` or `~/.cache/atmos` | SWPC cache |
| `--bind ADDR` | 0.0.0.0 | listen address — **all interfaces** by default; `127.0.0.1` for this host only |
| `--port N` | 8080 | the one TCP port (page, REST API, audio WebSockets); 0 = any free port (printed on stdout as `listening ADDR PORT`) |
| `--max-stations N` | 16 | station cap (see *CPU and the station cap*) |
| `--threads N` | cores − 1 | DSP worker threads in addition to the mixer thread |
| `--block N` | 192 | samples per tick (20 ms at 9600 Hz) |
| `--noise-dbfs dB` | −60 | every receiver's noise floor in 3 kHz, dB re int16 full scale |
| `--tx-ref-rms N` | 5657 | TX audio RMS that means "full rated power" (a sine peaking at 8000) |
| `--min-snr dB` | −40 | links below this SNR are not computed at all (silence) |
| `--recompute S` | 60 | per-pair propagation recompute interval, simulated seconds |
| `--lookahead N` | 128 | `Stream` Hilbert lookahead (13 ms of latency; see `hfstream.hpp`) |
| `--vox-threshold N`, `--vox-hang S` | 500, 0.02 | VOX keying (simplex-sim's values) |
| `--no-fading` | fading on | levels only: no multipath, no Doppler (calibration) |
| `--no-interference` | on | no site interference for anyone |
| `--status-every S` | 5 | seconds between `status` events on each audio WebSocket |
| `--idle-timeout S` | 30 | close an audio WebSocket that sends nothing (not even a pong) for this long |
| `--station-grace S` | 30 | remove a station whose audio WebSocket stays closed this long (a reconnecting client keeps its id meanwhile) |
| `--state FILE` | none | save API changes (frequency, propagation, clock) and restore them at startup over the command line (`docs/api.md`, "Persistence") |
| `--bench N` | — | CPU benchmark with N stations, everyone keyed; prints and exits |
| `--web-user NAME`, `--web-password PASS`, `--web-password-file FILE` | none (`$ATMOS_WEB_USER`, `$ATMOS_WEB_PASSWORD`) | HTTP Basic login for the page and the admin API; with it the page and reads need it too |
| `--web-public-reads` | off | with a login: the page and the reads stay open, changes need the login |
| `--web-token SECRET` | none (`$ATMOS_WEB_TOKEN`) | admin bearer token (scripts); alone it protects changes only |
| `--station-password P` | none (`$ATMOS_STATION_PASSWORD`) | registering a station needs `X-Atmos-Station-Password` |
| `--tx-password P` | none (`$ATMOS_TX_PASSWORD`) | anyone may register and listen; only a station registered with `X-Atmos-TX-Password` (or the admin login/token) may transmit |
| `--trusted-proxy ADDR` | none | a reverse proxy at ADDR (repeatable): its `X-Forwarded-For` names the client; exempt from the per-address connection cap |
| `--allowed-host NAME` | none | with no login or token set, changes are accepted only for an IP address, `localhost` or these names (DNS rebinding; repeatable) |
| `--max-per-address N` | 4 | live stations one client address may register (0 = no limit; the admin is exempt) |
| `--restart-min-interval S` | 10 | least seconds between two band restarts or frequency changes |
| `--station-loss DB` | 15 | taken off every received signal: real stations against the model's ideal ones; the WSPR offset (+8 to +11 dB) raised by ear (`docs/propagation.md`, Validation); 0 = the bare model |
| `--no-web` | web on | no page and no admin API; the station endpoints stay |
| (environment) `ATMOS_CA_BUNDLE`, `SSL_CERT_FILE` | the bundle libcurl was built for | CA certificate bundle for the live SWPC/KC2G fetches (the AppImage sets `ATMOS_CA_BUNDLE` itself) |
| `--web-port`, `--web-bind` | — | 0.x/1.x names, now the same as `--port` / `--bind` (with a warning) |

Ranges (CLI and web API alike): SFI 50–400, Kp 0–9, SSN 0–400, foF2 0.5–30 MHz, foE 0.3–10 MHz, hmF2
100–800 km, foEs 0.5–30 MHz, MUF(3000) 1–60 MHz (0 = model for these five), compress up to 100000.

## Levels: what the numbers mean

- **The receiver's noise floor is the reference.** Every receiver's output has its noise at
  `--noise-dbfs` (−60 dBFS) in 3 kHz, whatever its noise category — as a receiver with its gain set so
  the band noise sits at a fixed level. The category, the local time and the natural noise change the
  *SNR* of what is heard, not the loudness of the hiss.
- **A signal arrives at the link SNR above that floor**, for TX audio at `--tx-ref-rms`. The power is
  linear in the audio: TX audio 6 dB below the reference is a transmitter at a quarter of its power.
  (No ALC model: real rigs compress; this one does not.)
- **SNR is in 3 kHz, against the mean noise power.** When the floor is impulsive (atmospheric static, or
  a loud man-made floor), the Gaussian background is lowered so background + impulses together have the
  model's mean power (P.372's Fa is a mean power). A modem that blanks impulses therefore sees a better
  SNR than the number.
- **Ceiling:** link SNRs are capped at +60 dB. With the −60 dBFS floor, anything above about +50 dB SNR
  clips at int16 full scale (counted in STATUS as `clipped_samples`). There is no AGC.
- **Below `--min-snr` (−40 dB) a link carries nothing**, not even weak audio. Nothing decodes there (WSPR,
  the most sensitive common mode, stops near −28 dB in 2.5 kHz).
- **Site interference** (per receiver, from its noise category; a client can opt out with
  `"interference": false`, the server with `--no-interference`): residential — a 120 Hz power-line comb
  (lines from 360 Hz, the strongest ~12 dB below the 3 kHz noise power, each line far above the noise in
  a narrow bin); business — a stronger comb plus a steady carrier at a per-station frequency. Quiet and
  rural — none. These levels are a judgement, not a measurement.

## Space weather (`--wx swpc` / `--now`)

| value | source | refreshed |
|---|---|---|
| SFI | `services.swpc.noaa.gov/products/summary/10cm-flux.json` (latest 10.7 cm flux) | hourly |
| Kp | `services.swpc.noaa.gov/products/noaa-planetary-k-index.json` (latest 3-hour Kp) | every 15 min |
| R12 | `services.swpc.noaa.gov/json/solar-cycle/observed-solar-cycle-indices.json` | daily (the file is ~500 kB) |

- **R12 is a stand-in.** The model wants the 13-month smoothed sunspot number, which only exists about six
  months in arrears. The server uses the **mean of the last six monthly observed sunspot numbers**.
- **Fallback, per value:** a fresh fetch; else the cached copy (any age — the log and STATUS say how old);
  else the manual value / default (SFI 120, Kp 2, R12 from SFI). Every step is logged and reported in
  STATUS (`wx.sfi_source` etc.).
- The first fetch happens at startup, before the port opens (up to ~15 s per file if the network hangs);
  refreshes run in a background thread and never block audio. A new value triggers a recompute of every
  pair, spread over the following ticks. In manual mode only the cache is read at startup (so the web page
  can show the last SWPC values); nothing is fetched until the source is switched to SWPC.
- Not fetched (yet): foF2 / MUF maps (ionosondes, prop.kc2g.com-style). The `IonoSource` hook in
  `hfprop.hpp` is where they would go.
- User-Agent `atmos-server/0.1`. No credentials.

## The web page

`http://<host>:8080/` serves a single self-contained page (no external fonts, scripts or images; works
offline) that polls `GET /api/state` once a second. It shows the frequency, the simulated clock, the space
weather and its source, the ionosphere at the stations' midpoint, every station (keyed, connected or
reconnecting) and every path's SNR, and changes everything `POST /api/settings` can change. **Change
frequency…** and **Restart band…** open a confirmation step that names the stations that will be cut off
and needs a tick-box before the button works. When the server has a login or token the page asks for it
once and keeps it in that browser tab (session storage); on plain HTTP it warns that the password crosses
the network readable. It is served with a restrictive Content-Security-Policy.

Everything the page does is the REST API, documented in **[`docs/api.md`](api.md)** with every endpoint,
status code, the authentication switches and the warnings for the two disruptive endpoints.

**What can and cannot change at runtime.** Live: space weather and its source, the ionosphere overrides,
sporadic E, the simulated clock and its rate, the **centre frequency** (a band restart: every audio
connection is closed with code 4001, registrations are kept, clients reconnect and read the new centre),
a full band restart, and each station's position, noise category, antenna, power and keying (`PATCH`).
Fixed for the life of the process: the station cap, block size, noise reference, fading/interference
switches, VOX and recompute settings (they shape the per-station DSP state; none is a band condition).

**The HTTP server** (`server/http.hpp`) is deliberately small: HTTP/1.1, GET/HEAD/POST/PATCH/DELETE, bodies
by `Content-Length` only, keep-alive and pipelining, and the WebSocket upgrade (after the 101 the socket is
handed to the audio I/O thread). It is bounded so that a bad or hostile client cannot hurt the audio:
request head ≤ 16 KiB and 100 header lines, body ≤ 64 KiB, 64 connections (8 per client address, a
`--trusted-proxy` exempt), 10 s for a request to arrive, 30 s idle keep-alive (5 s once 48 connections are
open). It is one thread doing non-blocking `poll()`; it never blocks on a client, and it
touches the mixer only through a snapshot copy and short locks. The SWPC fetch runs on the space-weather
thread, never on the web or mixer thread.

**Security.** All authentication is **off by default**: anyone who can reach the port can change the band
and register stations. The switches (`--web-user`/`--web-password`, `--web-token`, `--station-password`,
`--tx-password`) and the limits are described in `docs/api.md` ("Authentication", "Running a server in
public"). Plain HTTP sends them readable: expose the port beyond a trusted LAN only behind a TLS proxy (next
section). Changes and refused credentials are logged with the client address.

### Behind nginx with TLS

A public server: read-only for everyone, changes with the login, transmitting with the TX password, behind
nginx on 443 (TLS) and 80 (plain, for clients that cannot do TLS; they warn). The server itself stays on
8080, which needs no root; the clients try 443, then 80, then 8080.

```
ATMOS_WEB_USER=admin ATMOS_WEB_PASSWORD='long random secret' ATMOS_TX_PASSWORD='another one' \
  atmos-server --now --bind 127.0.0.1 --port 8080 --web-public-reads --trusted-proxy 127.0.0.1 --state /var/lib/atmos/settings.json
```

```nginx
map $http_upgrade $connection_upgrade { default upgrade; '' close; }
# no query strings in the log: a WebSocket URL can carry a station token (?token=)
log_format atmos '$remote_addr [$time_local] "$request_method $uri" $status $body_bytes_sent';

server {
    listen 80;
    listen 443 ssl;
    server_name atmos.example.org;
    ssl_certificate     /etc/ssl/atmos/fullchain.pem;
    ssl_certificate_key /etc/ssl/atmos/privkey.pem;
    access_log /var/log/nginx/atmos.log atmos;

    location / {
        proxy_pass http://127.0.0.1:8080;
        proxy_http_version 1.1;                       # WebSockets need 1.1 and the two upgrade headers
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection $connection_upgrade;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $remote_addr; # replaced, not appended: a client cannot forge it
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_read_timeout 1h;                        # an audio socket lives for hours
        proxy_send_timeout 1h;
        proxy_buffering off;                          # audio must not wait in a buffer
    }
}
```

Port 80 serves the API rather than redirecting to https, because the clients fall back to it. Browsers that
type the plain name get the plain page; the page warns when it is on plain HTTP and you are signed in.

## The audio WebSocket (protocol 2)

A station registers over REST (`POST /api/stations`, `docs/api.md`), then opens the `ws_url` it was given:

```
GET /ws/stations/1?token=3b4653be58b370923a9cbee90cdabd34 HTTP/1.1
Host: atmos:8080
Upgrade: websocket
Connection: Upgrade
Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==
Sec-WebSocket-Version: 13
```

RFC 6455, version 13, no extensions (no compression), no subprotocol. The token may also be sent as
`X-Atmos-Station-Token`. **101** opens it; 401 / 404 / 400 / 426 otherwise (`docs/api.md`). One audio
connection per station: a second one for the same station replaces the first (which is closed with 4003).

**Messages.**

| frame | direction | content |
|---|---|---|
| text | server → client | JSON event (below) |
| binary | both | audio: `u64 seq`, `u32 flags`, then S16LE mono samples at 9600 Hz (all little-endian) |
| ping / pong | both | the server pings every 10 s; answer pings (RFC 6455 says so anyway). Clients may ping too |
| close | both | see the close codes |

The client sends **nothing but binary audio** (and ping/pong/close): every control goes through REST. Text
frames from a client are ignored. Client frames must be masked (RFC 6455); a message may be at most 1 MiB,
an audio message at most 48000 samples.

**Events** (`{"type": ...}`):

- `welcome` — first, as soon as the socket opens: `proto` (2), `server`, `id`, `call`, `rate` (9600),
  `block`, `centre_khz`, `noise_dbfs`, `tx_ref_rms`, `keying`, `vox_threshold`, `interference`, `fading`,
  `max_stations`.
- `status` — right after `welcome` and then every `--status-every` s:

  ```json
  {"type": "status", "sim_utc": "2026-12-06T18:00:00Z", "sim_t": 1796580001, "centre_khz": 7200, "compression": 1,
   "wx": {"sfi": 120, "r12": 71.1, "kp": 2, "sporadic_e": true,
          "sfi_source": "manual", "kp_source": "manual", "ssn_source": "derived from SFI (ITU-R P.371)"},
   "you": {"id": 2, "call": "K0BBB", "keyed": false, "noise_dbm_3k": -90.5, "noise": "residential",
           "underruns": 0, "overruns": 0, "clipped_samples": 0},
   "stations": [{"id": 1, "call": "W0AAA", "lat": 39.74, "lon": -104.99, "keyed": false, "dist_km": 896.5,
                 "from": {"snr_db": 19.0, "verdict": "open", "mode": "1F2", "audible": true, "taps": 3},
                 "to":   {"snr_db": 19.0, "verdict": "open", "mode": "1F2", "audible": true, "taps": 3}}],
   "server": {"stations": 2, "max_stations": 16, "load": 0.005, "late_ticks": 0}}
  ```

  `from` is the link from that station to you (what you hear), `to` the reverse. `verdict`: open ≥ +3 dB,
  marginal −20…+3, closed < −20. `load` is the DSP time as a fraction of real time. The same JSON is in
  `GET /api/stations/{id}` → `status`.
- `closing` — just before the server closes the socket on purpose: `code`, `reason` (`frequency_change`,
  `restart`, `station_removed`), `message` (a sentence), and for a band restart `centre_khz`,
  `previous_khz`, `reconnect: true`.

**Audio.**

- **Server → client:** one block every block period (`block` samples, 20 ms by default), `seq` = the
  server's tick number. Flags: bit 0 **MUTED** (you were keyed, this block is silence), bit 1 **UNDERRUN**
  (the server had less than a block of your TX audio and padded with silence), bit 2 **OVERRUN** (your TX
  audio arrived more than 10 blocks ahead; the oldest was dropped).
- **Client → server:** TX audio, any number of samples per message. Flag bit 0 **PTT**. `seq` is
  informational.
- **Clocking — lockstep.** The server owns the clock. A client that answers every RX block with exactly one
  TX block of the same size is locked to the server and never drifts (the client library and
  `atmos-client` do this). A client driven by its own sound card should send two or three blocks ahead and
  match its rate; the server pads underruns, drops overruns, and flags both.
- **A slow reader is dropped, never waited for:** the mixer only appends to a per-station buffer; more than
  5 s of unsent audio closes that connection (4004). Nobody else is affected.
- **Latency:** one tick (20 ms) + the channel lookahead (13 ms) + network.

**Close codes.**

| code | meaning | what a client should do |
|---|---|---|
| 1000 | normal (the client closed) | — |
| 1001 | server shutting down | reconnect with back-off; the station will be gone: register again |
| 1002 / 1007 / 1008 / 1009 | protocol error / invalid UTF-8 / malformed audio / message too big | fix the client |
| 4000 | station removed (DELETE, or no audio connection for the grace period) | register again if wanted |
| 4001 | **frequency changed** — registration kept | `GET /api/stations/{id}` for the new `centre_khz`, reopen `ws_url` |
| 4002 | **band restart** — every registration dropped | `POST /api/stations` again, open the new `ws_url` |
| 4003 | replaced by a newer connection for the same station | do not fight it |
| 4004 | too slow: more than 5 s of audio unread | reconnect; read faster |
| 4005 | idle: nothing received for `--idle-timeout` | send audio every block (lockstep), answer pings |

**Reconnect advice** (what `include/atmos/client.hpp` does; `examples/python/atmos_station.py` does the same
in Python). On any disconnect — a close code, a reset, a read timeout (the server sends audio every 20 ms,
so 15 s of silence means the link is dead) — wait 0.5 s doubling to 10 s, ±25 % jitter, then:
`GET /api/stations/{id}` with your token. **200**: still registered, take `centre_khz` (the band may have
moved), reopen `ws_url`. **404** (or 401): register again with the same settings and open the new `ws_url`.
No answer: wait and try again. Stop only when the server refuses the registration for good (400, or 401 on
the station password).

## How it works

- **Threads:** the HTTP thread (`poll()` over the one listening socket and every HTTP connection; serves the
  page and the REST API, and hands each upgraded WebSocket to the audio thread), the audio I/O thread
  (`poll()` over every station's WebSocket; parses frames, queues TX audio, answers pings, runs the closing
  handshake, drops connections that misbehave or fall behind), a mixer thread that ticks every block
  period on the monotonic clock, a pool of DSP workers it hands each tick's channel work to, and a
  space-weather thread (refreshes SWPC while the source is SWPC, or when the page asks). Sends are
  non-blocking everywhere; only the audio thread closes a station's socket.
- **Each tick:** take one block of TX audio from every station, decide who is keyed, run every audible
  pair whose transmitter is on the air through its `Stream` (in parallel), run every un-muted receiver's
  noise generator, then mix per receiver and send.
- **Per pair (tx → rx):** a `Link` from `Model::link()`, recomputed every `--recompute` simulated seconds
  (at most 32 pairs per tick, so a refresh of all 240 pairs at 16 stations is spread over 160 ms), turned
  into a propagation-only `Channel` by `to_channel()` (the noise is stripped out: it belongs to the
  listener), streamed by one persistent `hfsim::Stream` with its own seed. A recompute that changes only
  the SNR ramps the gain over one block; one that changes the tap structure (taps, delays, Doppler) builds
  a new `Stream`, pre-rolls it with the transmitter's last 2048 on-air samples and crossfades over 50 ms.
  After a transmitter unkeys its pairs run 2048 more samples to flush the delay line and lookahead, then
  stop (and cost nothing).
- **Per receiver:** a noise `Stream` fed with silence, its floor fixed by `noise_ref_power`, static from
  the noise budget, interference anchored by `interf_ref_rms`. Rebuilt when the static class changes.

## CPU and the station cap

Measured with `atmos-server --bench 16 --bench-seconds 10` (nice 19, one thread) on the development
machine (Intel i7-9700 @ 3.0 GHz, 8 cores), 14300 kHz at 18:00Z in December, stations scattered over
North America and Europe:

| item | cost (one core, real time) |
|---|---|
| one pair direction, mean over the 240 pairs | **0.69 %** |
| … with 2 taps (188 of 240 pairs) | 0.64 % |
| … with 3 taps / 4 taps | 0.93 % / 1.25 % |
| … with 0 taps (ground wave: unfaded) | ~0 % |
| one receiver's noise generator (residential: comb, no static) | 0.28 % |
| `Model::link()` + `to_channel()` | ~90 µs per pair per recompute (negligible: 240 pairs once a simulated minute) |

**Worst case = everybody keyed at once** (every pair carries audio — the server computes it even though
every keyed receiver is muted): N(N−1) × pair + N × noise. With the measured mix that is 0.41 cores at
N = 8, **1.71 cores at N = 16**, 3.9 at 24, 7.0 at 32. If every pair had four taps, N = 16 would need
about 3.2 cores. A real-time check with 16 loopback clients all transmitting (mixer + 2 workers, nice 10)
ran at 48 % of real time with no late ticks.

**Typical** (one station keyed at a time): (N−1) pairs + (N−1) receivers ≈ 0.15 cores at N = 16, 0.6 at 64.

**Decision: keep the default cap at 16.** It holds the pathological all-keyed case to ~2 cores (~3 with
every link multipath-heavy), which leaves headroom on any 4-core allocation. Raising it is a matter of
the container's real cores: N = 24 needs ~4 cores worst case. The earlier estimate in `two-flavors.md`
(4–6 % of a core per direction) measured a whole `Channel` including per-pair noise and interference
and the FFT analytic transform; here noise is per listener and the analytic signal is a 128-tap FIR, so
a pair is about 8× cheaper. Measured on this machine only; the container's cores will differ.

## Limits and what is not done

- **Not tested:** across a real LAN, with real modems (signum, JS8, …) as clients, with a sound-card
  driven (non-lockstep) client, for long runs (hours), in a container. The SWPC fetch was exercised once
  by hand (it worked); the tests never touch the network.
- **9600 Hz only.** It is the engine's native rate (the 3 kHz passband fits with margin), signum's FIFO
  link and simplex-sim already use it, and it costs a fifth of 48 kHz in CPU and bandwidth (19.2 kB/s per
  direction). A 48 kHz client resamples on its side.
- **No AGC, no SSB filter, no radio offsets** (frequency offset, clock ppm) — simplex-sim has these as
  per-receiver options; they are not ported yet. There is no ALC either.
- **No TLS in the server.** All authentication is off by default; the optional login, token and station
  password cross plain HTTP readable (`docs/api.md`). Put a TLS proxy in front before exposing the port
  beyond a trusted LAN (`docs/api.md`, "TLS in front: nginx"). The clients speak https/wss to such a proxy
  (certificates checked) and fall back to plain http, with a warning, only when https cannot be reached.
- **One segment per process.** Several segments = several processes on different ports.
- **Stations are not persisted** across a server restart (clients register again by themselves).
- **The propagation model** is the stage-1 parametric approximation; see `docs/propagation.md` for what
  is known to be off (long DX leans pessimistic; foF2 probably 1–2 MHz low in a December noon).
- **A collision** is modelled as each listener hearing the sum; there is no capture effect (FM-like
  capture does not happen on SSB anyway).

## Files

- `server/atmos-server.cpp` — the server; `server/swpc.hpp` — SWPC fetch + cache; `server/http.hpp` — the
  small HTTP server; `server/web_ui.html` — the web page (turned into `web_ui.inc` by `server/Makefile`).
- `include/atmos/proto.hpp` — the audio message format; `include/atmos/ws.hpp` — WebSocket framing, SHA-1,
  base64; `include/atmos/client.hpp` — the client library (REST + WebSocket + reconnect, Linux and Windows);
  `include/atmos/net.hpp` — its transport (sockets, TLS with OpenSSL or Schannel, server addresses);
  `include/atmos/json.hpp` — the small JSON reader/writer they use.
- `examples/atmos-client.cpp` — a test station (send a tone or a WAV, record a WAV, print status).
- `examples/python/` — Python examples of the REST API and a station over the WebSocket (stdlib only).
- `tests/server_test.cpp` — the end-to-end levels test; `tests/web_test.cpp` — the page / REST / WebSocket /
  reconnect / auth test; `tests/python_examples_test.py` — the Python examples (`cd tests && make test`).
