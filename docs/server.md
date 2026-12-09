# atmos-server — a shared, simulated HF frequency (flavor 2, stage 2)

> **Status: stage 2 of flavor 2, work in progress.** It runs, it is tested
> end to end on one machine (loopback), and its levels match the propagation model it is built on. It has
> **not** been run across a LAN, with real modems, for more than a few minutes at a time, or in a
> container. The propagation underneath is the stage-1 parametric model (`docs/propagation.md`), which
> is itself an approximation that has not been validated against VOACAP or on-air statistics.

`atmos-server` simulates **one 3 kHz segment** of the HF spectrum (centre anywhere in 1000–30000 kHz)
shared by up to N stations that connect over TCP. Each station registers its call sign, position, its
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

../server/atmos-server --utc "2026-12-06 18:00" --sfi 120 --kp 2 &
./atmos-client --call W0AAA --lat 39.74 --lon -104.99 --tone 1000 --tx-at 2 --tx-len 3 --duration 8 &
./atmos-client --call K0BBB --lat 39.1 --lon -94.58 --record kc.wav --duration 8 --status
```

`kc.wav` (9600 Hz, mono, 16-bit) then holds Kansas City's receiver: the band noise, and from 2 s to 5 s
W0AAA's tone ~27 dB above it, fading. W0AAA's own recording is silent while it transmits.

### "Model the band as it is right now on 14300 kHz"

```
atmos-server --now --khz 14300 --bind 0.0.0.0
```

`--now` sets the simulated clock to the current UTC (locked to real time) and takes SFI, Kp and the
sunspot number from NOAA SWPC (see *Space weather* below). Anything given explicitly (`--sfi 150`) wins
over the fetched value.

## In a container

`Containerfile` (repository root) builds atmos-server on Debian 13 and runs it as an unprivileged user,
with the SWPC cache in `/state`:

```
podman build -t atmos-server -f Containerfile .
podman run -d --name atmos -p 7373:7373 -p 8080:8080 -v atmos-cache:/state atmos-server
podman run -d --name atmos -p 7373:7373 -p 8080:8080 atmos-server --utc "2026-12-06 18:00" --sfi 120 --kp 2 \
    --khz 7100 --bind 0.0.0.0 --cache /state      # options after the image replace the default command
```

The default command is `--now --khz 14300 --bind 0.0.0.0 --port 7373 --cache /state --threads 3`; the
web page is on 8080 (`EXPOSE 7373 8080`). The stations' protocol has no authentication: publish 7373 only
where every client may use it. For the web page set a token with `-e ATMOS_WEB_TOKEN=...` (see *Web page
and JSON API*).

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
| `--cache DIR` | `$XDG_CACHE_HOME/atmos` or `~/.cache/atmos` | SWPC cache |
| `--bind ADDR` | 127.0.0.1 | listen address; `0.0.0.0` for the LAN |
| `--port N` | 7373 | TCP port; 0 = any free port (printed on stdout as `listening ADDR PORT`) |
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
| `--status-every S` | 5 | seconds between unsolicited STATUS messages |
| `--idle-timeout S` | 30 | drop a client that sends nothing for this long |
| `--bench N` | — | CPU benchmark with N stations, everyone keyed; prints and exits |
| `--web-port N` | 8080 | web page / JSON API port; 0 = any free port (printed on stdout as `web ADDR PORT`, after the `listening` line) |
| `--web-bind ADDR` | 0.0.0.0 | web listen address — **all interfaces** by default |
| `--web-token SECRET` | none (`$ATMOS_WEB_TOKEN`) | every change (POST) needs `Authorization: Bearer SECRET`; reads stay open |
| `--no-web` | web on | no web page |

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

## Web page and JSON API

`http://<host>:8080/` serves a single self-contained page (no external fonts, scripts or images; works
offline) that polls `GET /api/state` once a second and sends changes to the two POST endpoints. The same
API serves scripts:

```
curl -s http://atmos:8080/api/state | jq .wx
curl -s -X POST -H 'Content-Type: application/json' -d '{"kp":5,"foF2":null}' http://atmos:8080/api/settings
curl -s -X POST -H 'Content-Type: application/json' -H 'Authorization: Bearer SECRET' -d '{}' http://atmos:8080/api/swpc/refresh
```

| method, path | what |
|---|---|
| `GET /` | the page (`text/html`, with a restrictive Content-Security-Policy) |
| `GET /api/state` | everything the page shows (below) |
| `POST /api/settings` | partial update: a JSON object with any of the keys below. 200 + the new state |
| `POST /api/swpc/refresh` | source := SWPC, SFI/Kp/SSN overrides cleared, fetch now. 202 + the state (`wx.swpc.fetching` true until the fetch is done) |
| `GET /healthz` | `ok` (`text/plain`) |

**POST rules.** The body must be sent with `Content-Type: application/json` (else **415**; a cross-site HTML
form cannot send that type without a CORS preflight, which this server never answers, so another web page
in a LAN user's browser cannot change the band). With `--web-token`, a missing or wrong
`Authorization: Bearer <token>` gets **401** with `WWW-Authenticate: Bearer`. A request is validated as a whole
before anything changes: one bad key and nothing is applied (**400** `{"error": "..."}`, naming the key and
its range).

**`POST /api/settings` keys** (all optional):

| key | value | effect |
|---|---|---|
| `wx_source` | `"swpc"` \| `"manual"` | to manual: SFI/Kp/R12 start from the values in use (the band does not jump); to SWPC: the overrides are cleared and a fetch runs if one is due |
| `sfi`, `kp`, `ssn` (or `r12`) | number, or `null` | manual value; under SWPC a number **overrides** the fetched value and `null` clears the override. `ssn: null` = derived from SFI |
| `foF2`, `foE`, `hmF2`, `foEs`, `muf3000` | number, or `null`/`0` | global ionosphere override, as `--foF2` etc.; `null` or 0 = back to the model |
| `sporadic_e` | bool | random sporadic-E patches on/off (`--no-es`) |
| `es_seed` | integer ≥ 0 | their seed |
| `utc` | `"now"` or `"YYYY-MM-DD HH:MM"` (UTC, 1950–2099) | jump the simulated clock |
| `compress` | number, (0, 100000] | the clock rate (× real time; audio is always real time) |
| `centre_khz` / `khz` | — | **409**: cannot change while running (below) |

Any other key is a **400**. Changes take effect at the mixer's next tick (20 ms): new drivers or a clock
change mark every pair for recompute (32 pairs a tick, so 16 stations' 240 pairs take ~160 ms), not after
the `--recompute` interval. A clock change is waited for (up to 300 ms) so the reply already shows it.
Forced SWPC fetches are limited to one a minute (the page may be public; NOAA's servers are not ours to
hammer): inside the minute a refresh still runs, but each file is fetched only when its normal interval
(SFI 1 h, Kp 15 min, SSN 1 day) is due (`"forced": false` in the reply).

**`GET /api/state`** (abridged):

```json
{"version": "0.3.0", "server": "atmos-server 0.3.0 (flavor 2 stage 2)", "auth_required": false,
 "centre_khz": 14300, "centre_khz_live": false, "segment_lo_khz": 14298.5, "segment_hi_khz": 14301.5,
 "clock": {"sim_utc": "2026-12-06T18:00:05Z", "sim_t": 1796580005, "compress": 1, "wall_utc": "...", "wall_t": 1796833053,
           "offset_s": -253048, "live": false},
 "wx": {"source": "swpc",
        "sfi": {"value": 142, "source": "manual", "text": "manual", "manual": 142},
        "kp":  {"value": 2, "source": "swpc", "text": "swpc, 2026-12-09T12:00:00", "manual": null},
        "r12": {"value": 70.1, "source": "swpc", "text": "swpc, mean of 6 months to 2026-11", "manual": null},
        "swpc": {"network": true, "available": true, "fetching": false, "loaded_utc": "2026-12-09T16:23:06Z",
                 "sfi": {"value": 121, "source": "swpc", "age_s": 5, "time_tag": "..."}, "kp": {...}, "ssn": {...},
                 "notes": []}},
 "iono": {"ref": {"lat": 44.5, "lon": -80.5, "what": "midpoint of 4 stations"},
          "foF2": {"value": 9.5, "override": 9.5}, "foE": {"value": 2.89, "override": null},
          "hmF2": {...}, "foEs": {...}, "muf3000": {...}, "m3000": 3},
 "sporadic_e": {"random": true, "seed": 1, "fixed_foEs": null},
 "stations": [{"id": 4, "call": "W0AAA", "lat": 39.74, "lon": -104.99, "noise": "residential",
               "antenna": {"type": "dipole", "height_m": 10}, "tx_w": 100, "keying": "vox", "keyed": true,
               "last_tx_s": 0, "noise_dbm_3k": -98.6, "foF2": 9.5, "muf3000": 28.5}],
 "paths": [{"from": 4, "to": 1, "snr_db": 27.1, "verdict": "open", "mode": "1F2", "audible": true, "dist_km": 897, "taps": 2}],
 "stats": {"stations": 4, "max_stations": 16, "load": 0.021, "late_ticks": 0, "uptime_s": 5.2, "tick": 260}}
```

- `wx.*.source`: `swpc` (fetched), `cache` (the SWPC cache; `text` gives its age), `manual`, `default`, or
  for R12 `derived` (from SFI). `wx.swpc` is the last SWPC load itself, whether or not it is in use.
  `notes` lists what that load logged (fetch failures, cache fallbacks).
- `iono` is the model at one reference point: the midpoint of the connected stations (40N 95W with none).
  Each station also carries its own control-point `foF2` and `muf3000`. `foEs` 0 = no Es patch there.
- `stations` and `paths` come from a snapshot the mixer publishes every 200 ms; `keyed` is "transmitting in
  that tick", `last_tx_s` the seconds since it last transmitted (`null` = not yet). `paths` are ordered
  pairs (`from` transmits, `to` listens), as in STATUS.
- Times are UTC.

**What cannot be changed at runtime, and why.** The **centre frequency**: the server itself could rebuild
everything (it already does for new drivers), but stations learn it once, in WELCOME, and do not re-read
it — atmos-radio, for one, maps its dial from that value — so a live change would leave every connected
station showing the wrong frequency. Restart with `--khz`. Also fixed: the station cap, block size, noise
reference, fading/interference switches, VOX and recompute settings (they shape the per-station DSP
state built at join time; none is a band condition).

**The HTTP server** (`server/http.hpp`) is deliberately small: HTTP/1.1, GET/HEAD/POST, bodies by
`Content-Length` only (`Transfer-Encoding` → 501, POST without a length → 411), keep-alive and pipelining.
It is bounded so that a bad or hostile client cannot hurt the audio: request head ≤ 16 KiB and 100 header
lines (431), body ≤ 64 KiB (413), 64 connections (more get 503), 10 s for a request to arrive (408),
30 s idle keep-alive. It is one thread doing non-blocking `poll()`; it never blocks on a client, and it
touches the mixer only through a snapshot copy and two short locks (settings, clock request). The SWPC
fetch runs on the space-weather thread, never on the web or mixer thread.

**Security.** No token = **anyone who can reach the port can change the band** (reads are always open).
`--web-token` / `$ATMOS_WEB_TOKEN` protects changes; the environment variable keeps the token out of `ps`
and container command lines. Plain HTTP: the token is sent in the clear, so expose the page beyond a
trusted LAN only behind a TLS proxy. The page itself loads nothing from elsewhere and is served with a
Content-Security-Policy that forbids it. Changes are logged with the client address
(`web: settings from 10.1.0.10: {...}`), refused tokens too.

## Protocol, version 1

TCP, one connection per station. Every message is a **frame**: an 8-byte header and a payload. All
integers are **little-endian**.

```
offset 0  u8[2]  magic "AT"
offset 2  u8     protocol version = 1
offset 3  u8     message type
offset 4  u32    payload length in bytes (max 1 MiB)
offset 8  ...    payload
```

| type | name | direction | payload |
|---|---|---|---|
| 1 | HELLO | client → server | JSON registration (below). Must be the first message. |
| 2 | WELCOME | server → client | JSON: `id`, `call`, `rate` (9600), `block`, `centre_khz`, `noise_dbfs`, `tx_ref_rms`, `keying`, `vox_threshold`, `interference`, `fading`, `max_stations`, `server` |
| 3 | AUDIO | both | `u64 seq`, `u32 flags`, then S16LE mono samples at 9600 Hz |
| 4 | PING | both | anything ≤ 1 MiB; answered with PONG carrying the same bytes |
| 5 | PONG | both | the PING's payload |
| 6 | STATUS_REQ | client → server | empty; a STATUS follows with the next audio block |
| 7 | STATUS | server → client | JSON (below); also sent unsolicited every `--status-every` s |
| 8 | ERROR | server → client | JSON `{"error": "..."}`; the server closes the connection after it |
| 9 | BYE | both | empty; orderly close |

Unknown message types are ignored (forward compatibility). A bad magic, version or oversize frame gets an
ERROR and a close.

### HELLO

```json
{"proto": 1, "call": "W0AAA", "lat": 39.74, "lon": -104.99, "noise": "residential", "rate": 9600,
 "keying": "vox", "tx_w": 100, "interference": true,
 "antenna": {"type": "dipole", "height_m": 10}}
```

- required: `call` (1–16 of A–Z 0–9 / -, upper-cased; must be unique on the frequency), `lat`, `lon`.
- `noise`: `business` (also `urban`, `industrial`, `city`) \| `residential` (default) \| `rural` \| `quiet`.
- `keying`: `vox` (default; keyed when the PTT flag is set **or** the audio peak exceeds the VOX
  threshold, with a 20 ms hang — signum's FIFO mode writes silence between overs, so this just works) or
  `ptt` (the flag only).
- `tx_w`: watts, default 100. `antenna`: `type` = `isotropic` \| `dipole` (default, 10 m) \| `vertical` \|
  `yagi` \| `loop`, with `height_m`, and `gain_dbi`, `fb_db`, `azimuth_deg`, `efficiency_db` as in
  `hfprop.hpp`'s `Antenna`.
- `rate`, if present, must be 9600.

### AUDIO

- **Server → client:** one block every block period (`block` samples, 20 ms by default), `seq` = the
  server's tick number (consecutive). Flags: bit 0 **MUTED** (you were keyed, this block is silence),
  bit 1 **UNDERRUN** (the server had less than a block of your TX audio this tick and padded with
  silence), bit 2 **OVERRUN** (your TX audio arrived more than 10 blocks ahead; the oldest was dropped).
- **Client → server:** TX audio, any number of samples per frame. Flag bit 0 **PTT**. `seq` is
  informational (the client library echoes the last RX seq it received).
- **Clocking — lockstep.** The server owns the clock. A client that answers every RX block with exactly
  one TX block of the same size is locked to the server and never drifts; this is what the client
  library and `atmos-client` do, and it is the same contract as signum's FIFO lockstep. A client driven
  by its own sound card should send two or three blocks ahead and match its rate (resampling if needed);
  the server pads underruns with silence, drops overruns, and flags both.
- **Latency:** one tick of buffering (20 ms) + the channel lookahead (13 ms) + network.

### STATUS

```json
{"sim_utc": "2026-12-06T18:00:05Z", "sim_t": 1796580005, "centre_khz": 14300, "compression": 1,
 "wx": {"sfi": 120, "r12": 71.1, "kp": 2, "sporadic_e": false,
        "sfi_source": "manual", "kp_source": "manual", "ssn_source": "derived from SFI (ITU-R P.371)"},
 "you": {"id": 1, "call": "K0BBB", "keyed": false, "noise_dbm_3k": -98.6, "noise": "residential",
         "underruns": 0, "overruns": 0, "clipped_samples": 0},
 "stations": [{"id": 2, "call": "W0AAA", "lat": 39.74, "lon": -104.99, "keyed": true, "dist_km": 880.1,
               "from": {"snr_db": 26.9, "verdict": "open", "mode": "1F2", "audible": true, "taps": 2},
               "to":   {"snr_db": 26.9, "verdict": "open", "mode": "1F2", "audible": true, "taps": 2}}],
 "server": {"stations": 2, "max_stations": 16, "load": 0.02, "late_ticks": 0}}
```

`from` is the link from that station to you (what you hear), `to` the reverse. `verdict`: open ≥ +3 dB,
marginal −20…+3, closed < −20. `load` is the DSP time as a fraction of real time (wall clock, all threads).

## How it works

- **Threads:** an I/O thread (`poll()` over the listening socket and every client; parses frames, queues
  TX audio, answers PING/HELLO), a mixer thread that ticks every block period on the monotonic clock, a
  pool of DSP workers it hands each tick's channel work to, a space-weather thread (refreshes SWPC while
  the source is SWPC, or when the web page asks) and the web thread.
  Sends are non-blocking; a client more than 5 s behind on reading is dropped.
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
- **No authentication and no encryption** on the stations' protocol. Bind it to a LAN address only (or
  loopback). Anyone who can reach the port can register a station. The web page has optional token
  protection for changes (above), but no TLS.
- **One segment per process.** Several segments = several processes on different ports.
- **Station positions are fixed** for the life of a connection (re-register to move).
- **The propagation model** is the stage-1 parametric approximation; see `docs/propagation.md` for what
  is known to be off (long DX leans pessimistic; foF2 probably 1–2 MHz low in a December noon).
- **A collision** is modelled as each listener hearing the sum; there is no capture effect (FM-like
  capture does not happen on SSB anyway).

## Files

- `server/atmos-server.cpp` — the server; `server/swpc.hpp` — SWPC fetch + cache; `server/http.hpp` — the
  small HTTP server; `server/web_ui.html` — the web page (turned into `web_ui.inc` by `server/Makefile`).
- `include/atmos/proto.hpp` — the wire format; `include/atmos/client.hpp` — the client library;
  `include/atmos/json.hpp` — the small JSON reader/writer both use.
- `examples/atmos-client.cpp` — a test station (send a tone or a WAV, record a WAV, print STATUS).
- `tests/server_test.cpp` — the end-to-end test; `tests/web_test.cpp` — the web page / API test (`cd tests &&
  make test`).
