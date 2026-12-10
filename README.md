# atmos — a realistic HF channel simulator (C++17, header-only)

**Version 2.0.1** (2026-12-09; `ATMOS_VERSION` in `include/hfsim/version.hpp`). See [Changes](#changes).

**Two repositories.** This one, **atmos**, is the simulator: the library and `atmos-server` (the shared
simulated band), with packages on its [releases page](https://github.com/jfrancis42/atmos/releases).
**[atmos-radio](https://github.com/jfrancis42/atmos-radio)** is the simulated SSB/AM/CW transceiver you talk
through it with, with its own [releases](https://github.com/jfrancis42/atmos-radio/releases) (Linux `.deb`
and AppImage for x86_64 and arm64, and a Windows zip). To talk to someone you need an atmos server
(yours or someone else's) and atmos-radio on each end.

> This is a working, self-contained library, but it has **not yet
> passed its accuracy gate** (validation against recorded real off-air
> HF). Treat the numbers as *plausible stress conditions*, not
> calibrated truth, and **expect APIs and defaults to change.**
>
> **Two "flavors".** (1) The local, same-host channel this library provides, which a host program uses to
> join two radios/modems on one computer (the library itself does no audio I/O and no networking).
> (2) A networked server that simulates one 3 kHz HF segment shared by many stations, shaping each ordered
> station pair's audio from the stations' positions, the frequency, a simulated UTC and manual or live
> (NOAA SWPC, plus live ionosonde data from KC2G) space weather, with a web page and a REST API. Flavor 2
> runs on one machine, across a LAN and in a container, with people talking through it on atmos-radio
> (below). See *Per-station-pair propagation* and *The atmos server* below, and *Roadmap*.

`atmos` is a header-only, `std`-only C++17 library (namespace `hfsim`) that degrades a real
audio-passband waveform the way a **real HF radio path** does — not the way a textbook does. You feed it
a clean signal (a modem's transmit audio, a test tone, a recording); it returns the kind of mangled
audio a receiver actually hears on the bands.

```cpp
#include "hfsim/hfchan.hpp"
#include <random>

std::mt19937_64 rng(1234);
std::vector<float> audio = my_tx_waveform();           // real passband samples at fs

hfsim::Channel ch = hfsim::Channel::residential(9600); // a named scenario preset
ch.apply(audio, rng);                                  // audio is now degraded in place
// ... feed `audio` to your receiver / modem and see if it still decodes.
```

## atmos-radio and the net simulator: hearing the band

Two programs turn the simulated band into something you can listen to and talk on.

### atmos-radio: a simulated SSB, AM and CW transceiver

[atmos-radio](https://github.com/jfrancis42/atmos-radio) (a separate repository, GPL-3.0) is a
software-defined HF transceiver that joins an atmos server as one station. You pick a call sign, a
location, a power and an antenna, and talk to other people through a band that behaves like the real one
between your two places at that time: a station nearby by day on 40 m is loud and steady, one far away
is weak and fades, the band noise depends on each station's site, and only one station can talk at a time
on the frequency.

It's important to understand that atmos-radio (and the atmospheric
simulator in general) is not a tool that "makes it sound like you're
on the radio". It's a full simulation of atmospheric and ionospheric
physics. Meaning that if you connect up a few virtual radios and try
to talk from one to the other, it will only work if the same
configuration would work in real life. If you simulate two stations on
80m 1000 miles apart at local noon, you're both going to hear nothing
but static. This software does "make it sound like you're on the
radio", but it does it in a way that a real radio does. If two
stations are not hearing each other, it may not be a software
problem. It may be a propagation problem.

It's also important to note that I have not tried the Windows client
on a Windows machine, only under Wine with Linux. It should work, but
I don't have an easy way to test it. If it doesn't work, open an issue
and I'll see what I can do. Or better, send me a PR with a fix. I'm
not a Windows guy.

- **Modes:** USB, LSB, AM and CW. The microphone and speaker (or a headset) are used through SDL2, and the
  space bar is push-to-talk.
- **CW from the keyboard:** type the letters and it sends them in Morse, Farnsworth 25/18 wpm by default
  and adjustable.
- **Front panel:** a dial, an S-meter, a waterfall of the segment and the other stations on it. Tuning off
  frequency, or listening to USB on LSB, sounds the way it does on a real receiver.
- **Reconnects by itself** after any dropped connection, a server restart or a frequency change.
- **Packages:** `.deb` and AppImage for Linux on x86_64 and arm64, and a zip for Windows (x86_64), on its
  [releases page](https://github.com/jfrancis42/atmos-radio/releases).

To try it on one machine, start a server and two radios, each with its own call sign and location:

```
atmos-server --now --khz 7200                     # the band as it is right now, 40 m
atmos-radio --call W0AAA --lat 39.74 --lon -104.99 --mode lsb    # Denver
atmos-radio --call W0BBB --lat 38.83 --lon -104.82 --mode lsb    # Colorado Springs
```

Hold the space bar on one and talk; the other hears you through the simulated path. On another machine,
give each radio `--server HOST`: it tries https (443) first, then plain http on 80 and 8080, and warns when
the link is not encrypted. Uses: SSB and CW practice without a licence or an antenna, nets
and emergency-communications drills under conditions you choose, and hearing what distance, time of day
or solar conditions do to a signal. A digital modem on the same server shares the frequency with the
voice stations.

### The net simulator: a 40 m NVIS net you can listen to

`examples/nvis-net/nvis-net.sh` runs a whole amateur radio net on a private atmos server: nine made-up
stations around Douglas County, Colorado, check in to a Tuesday-morning 40 m NVIS net, give each other
signal reports and chat, with synthesized voices. Their setups run from 100 W into a dipole down
to 2 W, plus one station on a vertical, and every transmission starts and ends with the station's call
sign and town, so you can hear what each place, power and antenna sounds like. The band is modelled at the
time you choose, with live space weather; at 08:00 in December you hear mostly static, at 10:00 the net
comes through. The stations and their lines are a text file, so you can write your own net.

**Watch and listen:** the whole net, recorded from atmos-radio's window, is on YouTube:
[https://youtu.be/DsgOADysITE](https://youtu.be/DsgOADysITE) (12 minutes; signal levels at `--station-loss 15`).

[![The NVIS net in atmos-radio: W0PKR in Parker on the waterfall, S8 at the Franktown listener](docs/images/nvis-net-video.jpg)](https://youtu.be/DsgOADysITE)

```
cd examples/nvis-net && ./nvis-net.sh            # 13 minutes, to your speakers
./nvis-net.sh --record net.wav                   # or to a WAV file
```

With [atmos-radio](https://github.com/jfrancis42/atmos-radio) installed, every station is a simulated SSB
transceiver and yours opens with its waterfall; without it, a plain receiver plays the band.

With the atmos `.deb` or AppImage it is installed too (`atmos-*.AppImage nvis-net`). Details, options and
the packages it needs: *Demo: a simulated 40 m NVIS net* below.

## Why this exists

**Real HF conditions are, without exception, worse than any prediction or Gaussian/Watterson
simulation.** A modem tuned and tested only against AWGN plus a textbook Watterson channel will
underperform badly on the air, because the real channel is dominated by things those models leave out:

- **Noise is impulsive, not Gaussian.** Lightning QRN and man-made impulse noise are heavy-tailed. A
  receiver that assumes Gaussian noise (e.g. soft-decision LLR = `2y/σ²`) is wrecked by impulses — and
  blanking/clipping the outliers before the decoder recovers most of the loss. That design change only
  becomes visible when you simulate *realistic* noise. (This library's impulsive-noise module already
  surfaced exactly that finding in a real LDPC receiver — see *Provenance* below.)
- **Interference is structured, not random.** Solar inverters, switching supplies, PLC combs,
  tuner-uppers, idling data carriers, OTH radar and ionosonde sweeps are the *growing* real noise floor
  at most modern QTHs. They are fought with notches and tone excision (PACTOR-4 ships six auto-notches
  for precisely this), and you can only design that if you can generate the interference.
- **The ionosphere does more than spread Doppler.** Bulk and drifting Doppler *shift* (dawn/dusk, TIDs),
  polarization/Faraday fading, deep-fade events (SID/Dellinger blackouts, near-MUF nulls), flutter, NVIS
  geometry, and scatter echoes all stress carrier tracking / AFC / interleaving in ways the narrowband
  Watterson model does not capture.
- **The receiver is not ideal.** SSB filter shape and group delay, AGC pumping on impulses, overload
  clipping, and front-end intermod all happen before the modem sees a single sample.
- **The path is not reciprocal.** The ACK path can be worse than the data path — which matters enormously
  for honest ARQ testing.

This library does **not** replace a standard Watterson model — keep that for comparability and
regression. It is an **additional, higher-fidelity channel** for hardening a modem against reality
*before* it goes on the air, and for letting any HF-DSP project test honestly.

## What it models

| Module | Header | Effects |
|--------|--------|---------|
| Impulsive noise + noise floor | `hfnoise.hpp` | Middleton-Class-A-like impulsive/atmospheric QRN (2-component Gaussian mixture); ITU-R P.372 man-made noise-*floor* level model (`Fam` by frequency/environment) |
| Structured interference | `hfinterf.hpp` | CW carriers (tuner-uppers, hets, idling data); powerline/PLC combs; sweeping carriers (OTH radar, ionosondes, chirp sounders) |
| Propagation / fading | `hffade.hpp` | Multipath Rayleigh fading (Watterson) with good/moderate/poor/flutter/NVIS presets; bulk + drifting + TID-modulated Doppler shift; polarization/Faraday fade; scheduled deep-fade events; scatter echo. Bundles its own FFT for the analytic signal |
| RX front-end | `hffront.hpp` | SSB bandpass (biquad cascade with group delay); AGC dynamics; clip/overload; cubic intermod |
| Composite channel | `hfchan.hpp` | `hfsim::Channel` applies all of the above in physical order; path non-reciprocity (use two instances); record-and-replay hook for real off-air captures; named scenario presets |
| Streaming wrapper | `hfstream.hpp` | `hfsim::Stream` degrades a **continuous** audio stream block by block with one persistent channel realisation (no seams at block boundaries); optional Hilbert lookahead. See *Streaming a continuous link* below |
| Per-pair propagation (flavor 2, WIP) | `hfprop.hpp`, `hfgeo.hpp` | Parametric ionosphere, mode table (GW/NVIS/E/Es/F2/long path/chordal), link budget, P.372-style noise floor, Link → `Channel`. See [`docs/propagation.md`](docs/propagation.md) |

Per-effect documentation — every knob, its meaning, typical range, preset values, the standard it
approximates, and its accuracy limits — is in [`docs/`](docs/):

- [`docs/noise.md`](docs/noise.md) — impulsive noise + ITU-R P.372 floor (Middleton Class A)
- [`docs/interference.md`](docs/interference.md) — CW / comb / sweep
- [`docs/fading.md`](docs/fading.md) — multipath, Doppler, Faraday, fade events, scatter (Watterson/CCIR)
- [`docs/frontend.md`](docs/frontend.md) — SSB filter, AGC, clip, intermod
- [`docs/channel.md`](docs/channel.md) — the composite `Channel`, ordering, non-reciprocity, replay
- [`docs/presets.md`](docs/presets.md) — the named scenario presets and how they are built
- [`docs/propagation.md`](docs/propagation.md) — per-station-pair propagation (flavor 2, work in progress)
- [`docs/server.md`](docs/server.md) — the networked server, its protocol, levels and CPU budget (flavor 2, work in progress)

The `docs/` pages predate the level changes described in *Signal levels and scaling* below (preset
`snr_db`/`floor_ratio` values, the meaning of `clip_lim` and `intermod_k`). Where they disagree, the
headers and this README are current.

## Quick start

### Installing the server (packages)

Each release on GitHub (https://github.com/jfrancis42/atmos/releases) carries two Linux x86_64 packages
with the same contents: atmos-server, atmos-client, proptable, the NVIS-net demo and the Python examples.

- **`.deb`** (Debian 12+, Ubuntu 22.04+): `sudo apt install ./atmos_2.0.1_amd64.deb`. The programs land in
  `/usr/bin`, the examples in `/usr/share/atmos/examples`.
- **AppImage** (any distribution with glibc 2.35 or later; nothing to install):
  `chmod +x atmos-2.0.1-x86_64.AppImage && ./atmos-2.0.1-x86_64.AppImage --now` runs the server. The
  other programs are subcommands: `client`, `proptable`, `nvis-net`, `listen`, and `examples [DIR]` copies
  the examples out; `help` lists them. A symlink named `atmos-client` or `proptable` pointing at the
  AppImage runs that program. The server's live space weather needs the system's CA certificates
  (`ca-certificates`); the AppImage finds the usual bundle paths, and `ATMOS_CA_BUNDLE=FILE` names another.

Both are built in an Ubuntu 22.04 container: `packaging/build-deb.sh`, `packaging/build-appimage.sh`
(podman or docker). The voice and CW transceiver, atmos-radio, has its own packages
(https://github.com/jfrancis42/atmos-radio).

### The library

Header-only — nothing to build for the library itself. Add the include path and include the composite
header (which pulls in the four effect headers):

```
g++ -std=c++17 -I /path/to/atmos/include your_program.cpp -o your_program
```

```cpp
#include "hfsim/hfchan.hpp"
```

### Build and run the demo

```
cd examples && make run        # compiles demo.cpp and runs it
```

The demo pushes a test tone through the clean channel, every named preset, and a hand-built
"all-knobs" scenario, printing before/after RMS, peak and crest factor (crest factor rises sharply
under impulsive QRN — a quick honest readout of degradation).

### Run the smoke test

```
cd tests && make test          # smoke test of every DSP module, the hfgeo/hfprop unit tests and the
                               # end-to-end server test (~16 s, loopback only); exit 0 = pass
```

## Streaming a continuous link: `hfsim::Stream`

`Channel::apply()` is one-shot: every call rebuilds the fading taps and restarts time at `t = 0`. Calling
it on successive blocks of a continuous signal (a modem's live audio, say) therefore puts a seam in the
fading, Doppler, carriers and sweeps at every block boundary. `hfsim::Stream` (`hfstream.hpp`) holds one
persistent realisation instead — fader phases, a continuous sample clock, an overlap history for the
multipath delays and the analytic transform, sweep phase — and degrades blocks of any size with no seams.

```cpp
#include "hfsim/hfstream.hpp"

hfsim::Channel ch = hfsim::Channel::residential(48000);  // configure a Channel as usual
hfsim::Stream ab(ch, 1);       // A -> B   (copies ch; second argument is the RNG seed)
hfsim::Stream ba(ch, 2);       // B -> A   independent realisation: the path is not reciprocal
ab.lookahead = 256;            // optional; set BEFORE the first process() call
ba.lookahead = 256;

// for every block of audio A transmits (any size, any sample scale):
ab.process(in, out, n);        // float *in, float *out, size_t n; out may alias in
```

- **One `Stream` per direction.** A→B and B→A are separate objects with separate seeds, so the two
  directions fade independently, as on the air.
- **`lookahead` (default `0`).** The analytic (Hilbert) signal is non-causal; with `lookahead = 0` the
  newest block sits at the trailing edge of the transform and its quadrature part is wrong. That is
  invisible with no propagation, but any fading or Doppler mixes it in as distortion about 27 dB below
  the signal (at 64-sample blocks), whatever `snr_db` is. `lookahead = L` delays the output by `L` samples
  and uses a Blackman-windowed FIR Hilbert transformer of half-length `L`: about 58 dB down at `L = 128`,
  about 99 dB at `L = 256`. The default of `0` keeps the original behaviour; set it whenever fading is on
  and the added latency is acceptable.
- **Not applied in streaming:** the stateful RX front-end — `use_ssb` (SSB filter biquads) and `use_agc`
  (AGC envelope) — because per-block state would pump or ring at block seams. Clip and intermod (memoryless)
  are applied, as are multipath/fading, Doppler, Faraday, fade events, scatter, impulsive + Gaussian
  noise and all structured interference. `recorded_noise` is not used by `Stream`.

## Per-station-pair propagation (flavor 2, work in progress)

`hfprop.hpp` (with the geometry in `hfgeo.hpp`) is the first stage of flavor 2: given two stations
(lat/lon, P.372 noise category, optional antenna and TX power), one 3 kHz segment in 1–30 MHz (in kHz),
a UTC time and the space-weather drivers (SFI/SSN/Kp, optional foF2/foE/hmF2/foEs/MUF(3000) overrides),
it decides which modes exist — ground wave, NVIS, E, sporadic-E, n-hop F2 on the short and long path, a
chordal long-haul mode, grey-line and auroral effects — closes a link budget for each against the
receiver's noise floor, and produces an `hfsim::Channel` for the unchanged DSP.

```cpp
#include "hfsim/hfprop.hpp"
hfsim::prop::Station a, b;  a.lat = 39.74; a.lon = -104.99;  b.lat = 51.5; b.lon = -0.1;
hfsim::prop::Drivers d;  d.sfi = 120;  d.kp = 2;
hfsim::prop::Link L = hfsim::prop::Model(14300, d).link(a, b, hfsim::utc_seconds(2026, 12, 6, 16));
hfsim::Channel ch = hfsim::prop::to_channel(L);   // L.modes has the per-mode table
```

`cd examples && make table` prints a sanity table (Denver to a station 150 km away, Seattle and London,
3.6–28.4 MHz, day/night, low and high flux). **It is an approximation, not IRI or VOACAP**: a parametric
ionosphere (foF2 hand-fitted to typical mid-latitude medians), P.533-structured losses with simplified
inputs, closed-form antennas. It reproduces the familiar band behaviour (40 m NVIS by day, 80 m long at
night at solar minimum, 10 m closed at night, 20 m DX in the daytime window) and leans pessimistic on
long DX. Nothing in it touches the network. Full description, sources, decisions and the sanity check:
[`docs/propagation.md`](docs/propagation.md).

## The atmos server (work in progress)

`atmos-server` (`server/`) simulates **one 3 kHz segment** (centre anywhere in 1000–30000 kHz) shared by
up to 16 stations (configurable). Each station registers a call sign, a position, its P.372 man-made noise
category and optionally its antenna and power; the server streams back, in real time at 9600 Hz, what its
receiver hears: every other keyed station through that pair's propagation, plus its own fixed noise floor,
static and site interference. Half duplex: a keyed station's receiver is muted.

**One port, 8080, for everything** (all interfaces by default; `--port`, `--bind`): the web page, the REST
API, and each station's audio over a WebSocket. Stations register and change their settings over REST
(`POST /api/stations`, `PATCH /api/stations/{id}`); the WebSocket carries only the audio and a few
server-pushed events.

```
cd server && make && cd ../examples && make atmos-client
../server/atmos-server --now --khz 14300            # the band as it is right now (SWPC space weather)
../server/atmos-server --utc "2026-12-06 18:00" --sfi 120 --kp 2   # or by hand
./atmos-client --call W0AAA --lat 39.74 --lon -104.99 --tone 1000 --tx-at 2 --tx-len 3 --duration 8
./atmos-client --call K0BBB --lat 39.1 --lon -94.58 --record kc.wav --duration 8 --status
./atmos-client --server atmos.example.org ...        # another machine: https, else http (warns)
```

**Server addresses and https.** `--server host` tries `https://host` (443), then `http://host` (80), then
`http://host:8080`; `host:port` tries https then http on that port; `https://...` or `http://...` only that.
Certificates are checked (chain and host name), and a certificate that fails is an error, never a reason
to fall back to http; `--ca-file FILE` trusts a private CA, `--insecure` skips the check (with a warning).
Ending up on plain http to another machine prints a WARNING: the station token and passwords then cross
the network unencrypted. The server itself speaks plain HTTP: put nginx (or another TLS proxy) in front for
https. Details and an nginx configuration: `docs/api.md`, "Clients: server addresses, https and the
fallback to http". Building `atmos-client` (and anything using the client library) needs OpenSSL's headers
(`libssl-dev`) on Linux; `make NO_TLS=1` builds it without https.

A client is a few lines with `include/atmos/client.hpp` (Linux and Windows; lockstep: answer each 20 ms RX
block with one TX block), and it **reconnects by itself** after any disconnect: a frequency change, a band
restart, the server restarting, the network dropping (back-off 0.5 s doubling to 10 s, jittered; it
re-registers with the same settings when the server has forgotten the station, and tells the application
why and on what frequency). `atmos-client` and [atmos-radio](https://github.com/jfrancis42/atmos-radio) use it.

- **[`docs/api.md`](docs/api.md)** — the REST API: every endpoint, the authentication switches, status
  codes, rate limits, and the warnings for the two disruptive endpoints (frequency change, band restart).
- **[`docs/server.md`](docs/server.md)** — the server: options, levels, space weather, the audio WebSocket
  (frames, events, close codes, reconnect advice), threads, the measured CPU cost (~0.7 % of a core per pair
  direction here; the default cap of 16 needs ~1.7 cores even with every station keyed), what is untested.
- **[`examples/python/`](examples/python/README.md)** — Python examples (standard library only): state,
  space weather, clock, frequency change, live watch, and a whole station over the WebSocket.

**Web page.** `http://<host>:8080/` is a dark-themed instrument panel. It shows, live, the centre
frequency, the simulated UTC and clock rate, the space weather in use (SFI, Kp, R12) and where each value
came from (SWPC live, SWPC cache and its age, manual, default), the ionosphere (foF2, foE, hmF2, foEs,
MUF(3000), and which are overridden), sporadic E, every station (keyed ones highlighted, reconnecting ones
dimmed) and the predicted SNR of every path. From it you can switch the space weather between SWPC and
manual, set SFI/Kp/R12, set or clear each ionosphere override, turn random sporadic E on or off, jump the
simulated clock or send it back to now, change its rate, pull live values from SWPC, **change the
frequency** and **restart the band**. Those last two disconnect every station (atmos 2.x clients come
back by themselves within a second or two), so the page asks for a confirmation that names them first.
With `--state FILE` the changes survive a restart (the container does this by default).

**Security: all authentication is off by default** — anyone who can reach port 8080 can change the band
and register stations; the page and the startup log say so. Switches: `--web-user`/`--web-password` (or
`$ATMOS_WEB_USER`/`$ATMOS_WEB_PASSWORD`, `--web-password-file`), an HTTP Basic login for the page and the
admin API, which by default also covers reads (`--web-public-reads` to open them); `--web-token`
(`$ATMOS_WEB_TOKEN`), an admin token for scripts; `--station-password` (`$ATMOS_STATION_PASSWORD`) to
restrict who can register; `--tx-password` (`$ATMOS_TX_PASSWORD`) so that anyone may listen but only stations
with the password may transmit. Anyone without the admin login sees other stations' positions rounded to about
10 km. The server is plain HTTP: passwords and tokens cross the network readable, so put a TLS proxy in front
before exposing the port beyond a trusted LAN (`docs/server.md`, "Behind nginx with TLS", with
`--trusted-proxy`); the clients then use https.

A `Containerfile` in the repository root builds the server into an image (`podman build -t atmos-server
-f Containerfile .`; `podman run -d -p 8080:8080 -v atmos-state:/state atmos-server`). By default the
container models 14300 kHz as it is right now (`--now`) and saves page/API changes in
`/state/settings.json`; give other server options after the image name to change that.

### Demo: a simulated 40 m NVIS net, with voices (`examples/nvis-net/`)

A recording of the whole net: [https://youtu.be/DsgOADysITE](https://youtu.be/DsgOADysITE).

`examples/nvis-net/nvis-net.sh` runs a whole amateur radio net on a private atmos server and lets you
listen to it. Nine made-up stations around Douglas County, Colorado, check in to a Tuesday-morning 40 m
NVIS net on 7242 kHz and give each other signal reports, with synthesized voices. Their setups run from
100 W down to 2 W, and one of them is on a vertical. Every transmission starts and ends with the station's
call sign and town ("K zero C R K, Castle Rock"), so you can hear what each place, power and antenna sounds
like at the listener. It takes about 13 minutes.

```
cd examples/nvis-net
./nvis-net.sh                      # the net at 10:00 local (America/Denver) today, to your speakers
./nvis-net.sh --install-piper      # the same with natural voices (first run sets up Piper, ~80 MB)
./nvis-net.sh --at 08:00           # December: 40 m NVIS has not opened yet; expect static
./nvis-net.sh --record net.wav     # to a WAV instead of the speakers (no sound card or window)
./nvis-net.sh --no-radio           # without atmos-radio: atmos-client sends, listen.sh plays the raw band
```

- **The band** is modelled at the time you choose (`--at`, `--date`, `--tz`), with live space weather from
  NOAA SWPC (cached; offline falls back to the cache, then to defaults). In winter the model opens 40 m
  NVIS around 09:00 and closes it around 17:00 local, which is why the default is 10:00.
- **The radios:** with [atmos-radio](https://github.com/jfrancis42/atmos-radio) installed (or built in a
  checkout beside atmos), every station is an atmos-radio on 7242 kHz LSB, and yours (call `LISTENER`,
  Franktown by default) opens with its front panel and waterfall: a real SSB receiver with its filter and
  AGC, which is what makes the static sound right under a strong voice. `--audio-in` / `--audio-out` pick
  its sound devices. Close the window after the net to end the script.
- **Without atmos-radio** (or `--no-radio`) the listener is `listen.sh`, a receive-only station (call
  `N0CALL`) that plays the raw band through PipeWire, PulseAudio or ALSA, with a simple AGC (`atmos-client
  --agc`). It also works on its own against any atmos server:
  `./listen.sh --server atmos.example.org --lat 39.74 --lon -104.99 --noise business` (https first, then
  plain http with a warning; `--host H --port N` is plain http to exactly that port).
- **Your own net:** the stations and the script are a text file (`douglas-county.net`: one `STATION|...`
  line per station, then one line per transmission). Pass yours with `--net FILE`.
- **The voices** are band-limited to 300–2700 Hz and compressed, like SSB audio. With atmos-radio each one
  then goes through a transmitter's microphone leveller and LSB modulator; the listener hears it through the
  simulated band (fading, noise, static).
- **The signal reports** the stations give each other are written into the net file, chosen from the
  model's predicted signal-to-noise between each pair. They are not measured live.

Packages it needs (Debian/Ubuntu names; Arch and Fedora names are similar):

| Package | For |
|---|---|
| `g++`, `make` | building `atmos-server` and `atmos-client` on the first run (`libssl-dev` for https in atmos-client; without it the scripts build it without https, which this demo's local server does not need) |
| `libcurl4-openssl-dev` | live space weather (optional: without it the server builds with `NO_CURL=1` and uses defaults) |
| `sox` | preparing the voices; recording with `--record` |
| `espeak-ng` | the voices, or instead `python3` with `python3-venv` for Piper (`--install-piper`) |
| `pipewire-bin` (`pw-play`), `pulseaudio-utils` (`paplay`) or `alsa-utils` (`aplay`) | playing live; not needed with `--record` |

`atmos-client` gained `--stdout` (stream what the station hears as raw S16LE at 9600 Hz) and
`--duration 0` (stay on until stopped) for this.

## Signal levels and scaling

The channel is scale-invariant: a caller feeding ±8000-scale samples gets the same relative degradation
as one feeding ±1. (This is a provisional dial-in; absolute calibration against a real receiver's levels
is still to come.)

- **Multipath is power-conserving.** The sum of N unit-mean-power Rayleigh paths is scaled by `1/√N`, so
  the average signal level is preserved while the instantaneous fades still vary (batch and streaming).
- **`snr_db` is the effective channel S/N** in `ref_hz`. The named presets set `floor_ratio = 1.0` and an
  effective `snr_db` of 20 / 10 / 3 / 8 / 6 dB (`quiet_rural`, `residential`, `noisy_urban`,
  `polar_flutter`, `nvis_nearby_storm`); they no longer stack a P.372 `floor_ratio` on top.
  `NoiseFloor::power_ratio()` is still available if you want to scale `floor_ratio` yourself.
- **`clip_lim` is in multiples of the signal RMS.** `0` means "default": 8 × RMS when a noise model is
  active (`snr_db < 90`), no clipping otherwise — enough to stop extreme impulse spikes overflowing a
  16-bit consumer without touching the signal on a quiet channel.
- **`intermod_k` is normalised to the signal RMS** (the cubic term is divided by RMS²), so it is the
  distortion at roughly RMS level, independent of input scale.
- **Interference amplitudes** (`cw`, `comb`, `sweep`) are multiples of the signal RMS in `Stream`; in the
  batch `Channel::apply()` path they are still absolute amplitudes (anchoring there is a to-do).
- **What "the signal RMS" is in `Stream`.** By default, a tracked level that follows a rising signal at
  once and falls by at most ~3 dB per second, so a fade or the silence after a transmission does not pull
  the clip, the carriers and the combs down with it. Set `Channel::interf_ref_rms` (> 0) to anchor them to
  a fixed RMS instead: carriers and comb lines are then exactly steady tones, as on the air. (Before
  2026-12-06 the anchor was each block's own RMS: carriers and combs rose and fell with every fade, and the
  first silent block after a transmission collapsed the 8 × RMS clip, which silenced the noise floor and
  all interference until the next transmission.)

## KNOBS overview

Every effect exposes plain public fields — there are no hidden parameters. The headings below are the
high-level knobs; see [`docs/`](docs/) for every field, its units, typical range and presets.

- **Noise floor / SNR** — `Channel::snr_db` (AWGN S/N in `ref_hz`; ≥ 90 disables synthetic AWGN),
  `Channel::floor_ratio` (extra background-power factor, typically from `NoiseFloor::power_ratio(f, env)`),
  and the `NoiseFloor` environment presets (`Business … QuietRural … Galactic`). The streaming channel
  sets the floor against each block's own propagated power by default, so the noise follows a fade and
  drops away between transmissions; `Channel::noise_ref_power` (> 0) sets it against a fixed signal
  power instead, a constant floor as on a real band.
- **Impulsive QRN** — `ImpulsiveNoise::eps` (impulse probability per sample, ~0.005–0.1) and `gamma`
  (impulse/background power ratio, ~100–1000+). `eps = 0` ⇒ pure AWGN.
- **Static crashes** — `Channel::crashes`, a list of `CrashNoise` (Poisson flashes of clustered crashes,
  each a decaying burst; heavy-tailed peaks), and `Channel::mains` (`MainsModulation`: the floor swelling
  with the mains cycle, fitted to 80/160 m recordings). See [`docs/noise.md`](docs/noise.md).
- **Interference** — `CwCarrier{hz, amp}`, `PowerlineComb{base_hz, f_lo, f_hi, amp, rolloff}`,
  `SweepingCarrier{f0, f1, sweep_hz_per_s, amp}`; push as many as you like into `Channel::{cw,comb,sweep}`.
- **Propagation** — `Propagation::paths` (multipath taps, each with `delay` + `doppler_hz`; use the
  `good/moderate/poor/flutter/nvis` path presets), `doppler_shift_hz`, `doppler_drift_hz_s`,
  `tid_depth_hz`/`tid_period_s`, `faraday_rate_hz`, `scatter_*`, and `fade_events` (`{start_s, dur_s, depth_dB}`).
- **RX front-end** — `Channel::use_ssb` + `ssb{f_lo, f_hi, Q}`, `Channel::use_agc` + `agc{target, attack, decay}`
  (both batch-only), `Channel::clip_lim` (× signal RMS; 0 ⇒ 8 × RMS when `snr_db < 90`, else none),
  `Channel::intermod_k` (RMS-normalised; 0 ⇒ linear).
- **Streaming** — `Stream::lookahead` (samples of added latency for an accurate Hilbert transform; default 0).
- **Record-and-replay** — `Channel::recorded_noise` (inject a real off-air capture, scaled to the floor).
- **Scenario presets** — `Channel::quiet_rural / residential / noisy_urban / polar_flutter /
  nvis_nearby_storm`, and the crash versions `nvis_crashes / urban_crashes`, each a fully-configured
  `Channel` you can tune further; `Channel::by_name(name, fs, out)` looks one up by name.
  `examples/noisegen` writes a preset's noise to a file to measure it.

## Accuracy caveats and the accuracy gate

**This library is physically motivated but not yet validated.** The pieces are deliberately tractable
approximations:

- Impulsive noise is a **2-component** Gaussian mixture (the `m ∈ {0, ≥1}` truncation of Middleton
  Class A), adequate to drive impulse-robust receiver design but not yet matched to a measured APD.
  The clustered crash model's storm parameters are from the literature; only its mains modulation is
  fitted to recordings (none of which has storm static yet).
- The noise floor uses **approximate** ITU-R P.372 man-made `Fam` coefficients, not the full tables.
- The ionosphere is **validated for foF2** (seven ionosondes on three continents) and the path model compared
  with VOACAP and WSPR; absolute SNRs assume isotropic antennas (docs/propagation.md, "Validation").
- Fading is **Watterson** (the standard mid-latitude narrowband model); the Doppler-shift, Faraday,
  fade-event and scatter extras are practical approximations.
- The front-end effects are generic stress models, not any specific radio's measured response.

**The accuracy gate (do this before relying on it for anything quantitative, and before any public
release):** validate the output statistics against **recorded real off-air HF** — amplitude PDF / APD of
the noise, fade and Doppler distributions — plus known-signal captures (RTL-SDR / SunSDR), RF-bench
loopback, and a real reference modem (an SCS PACTOR device). The `recorded_noise` record-and-replay hook
exists so you can mix in ground-truth captures *today* while the model-based pieces are still being
validated. Accuracy is the entire point of the project; until the gate is passed, use it for relative
stress-testing and design exploration, not for absolute performance claims.

## Roadmap / scope

Done (library-complete, compiles and runs clean together): impulsive noise, P.372 floor level model,
structured interference (CW/comb/sweep), full propagation (multipath/Doppler-shift/Faraday/fade-events/
scatter + presets), RX front-end, the composite `Channel` with non-reciprocity and record-and-replay,
named scenario presets, the seamless streaming wrapper `Stream` (with optional Hilbert lookahead), and
scale-invariant levels.

Still to do before a standalone public release:

- **Pass the accuracy gate** (above) — the gating item.
- Fuller models: multi-term Middleton mixture; full P.372 tables → background power per band/hour/season;
  measured scattering functions; fit the crash model (`CrashNoise`, done 2026-12-07 from the literature)
  to a recording of storm static.
- Oscillator imperfections (phase noise, drift, dynamic frequency offset at both ends).
- Record-and-replay capture tooling (IQ capture → `recorded_noise`).
- `Stream`: the SSB filter and AGC in streaming form; interference-amplitude anchoring in the batch path;
  absolute level calibration against a real receiver.
- **Networked multi-station server ("flavor 2") — in progress.** Stage 1, the per-pair propagation
  core (`hfprop.hpp`, `hfgeo.hpp`, [`docs/propagation.md`](docs/propagation.md)), and stage 2, the
  server, client library, wire protocol v1 and the SWPC fetch ([`docs/server.md`](docs/server.md)),
  exist and pass their tests on one machine. Still to do: use across a LAN with real modems; receiver
  AGC/SSB filter and radio offsets per station (as signum's simplex-sim has); fetched foF2/MUF maps
  through the `IonoSource` hook; validation of the propagation against VOACAP/P.533 and on-air
  statistics; a LAN-only deployment.
- A frozen public API and versioned releases.

## Changes

- **2.0.2 (unreleased)** — Security, after an audit before going public. **Read-only without a password,
  read/write with one:** `--web-public-reads` with a login as before, plus **`--tx-password`**: anyone may
  register and listen, only stations with the password may transmit (others are receive-only,
  `tx_allowed: false`). Anyone without the admin login sees other stations' **positions rounded to 0.1°**
  and distances to 10 km. Fixed: a huge Yagi azimuth in a registration hung the mixer for good (every
  antenna number is now range-checked, and JSON numbers must be finite). New limits: 8 connections and
  `--max-per-address` (4) stations per client address, 10 failed credentials in 5 minutes hold an address
  off for 5 minutes, `--restart-min-interval` (10 s, was 3). **`--trusted-proxy`** for running behind nginx
  (its `X-Forwarded-For` names the client), **`--allowed-host`** against DNS rebinding on an open server;
  anonymous reads no longer show server paths; safer cache-file writes. `docs/server.md` has an nginx
  example with TLS. **More realistic signal levels:** every received signal is 15 dB weaker by default
  (`--station-loss`: the +8 to +11 dB offset measured against ~150 million WSPR spots, real feedlines, grounds
  and antennas against ideal ones, raised by ear; `--station-loss 20` matches a quiet rural station), so strong stations carry audible static under the voice. `atmos-client --agc`, a
  receiver AGC; the net demo's `listen.sh` uses it (without it the static between overs was inaudible).
  **Clients speak https/wss:** `--server host` tries `https://host` (443), then plain
  `http://host` (80) and `http://host:8080`, and warns when it ends up on plain http; certificates are
  checked and a bad one is a hard error (no fallback); `--ca-file`, `--insecure`, `$ATMOS_CA_BUNDLE`.
  Same rules in atmos-client, the client library (new `include/atmos/net.hpp`: OpenSSL on Linux, link
  `-lssl -lcrypto`; Schannel on Windows, `-lsecur32 -lcrypt32`; `-DATMOS_NO_TLS` without), atmos-radio
  and the Python examples. `http://host` now means port 80 (as in a browser), not 8080. nginx
  configuration in `docs/api.md`. New `tests/client_test.cpp` (address rules and probe order).
- **2.0.1 (2026-12-09)** — Packaging: an **AppImage** of the server and its tools beside the `.deb`
  (`packaging/build-appimage.sh`; subcommands `client`, `proptable`, `nvis-net`, `listen`, `examples`).
  atmos-server's live fetches (SWPC, KC2G) honour **`ATMOS_CA_BUNDLE`** or **`SSL_CERT_FILE`** as the CA
  certificate bundle: a libcurl built for one distribution looks for it at that distribution's path, and the
  AppImage carries Ubuntu's (its launcher sets the variable from the system's bundle, so Fedora and openSUSE
  fetch too). Nothing else changed.
- **2.0.0 (2026-12-09)** — **Breaking: a new station protocol, on one port.** atmos-server now listens on
  one port, **8080** (all interfaces by default; `--port`, `--bind`), for the web page, a REST API and the
  stations' audio. The framed TCP protocol on 7373 (protocol 1) is **retired**: stations register over REST
  (`POST /api/stations` → id, session token, `ws_url`), change their power, antenna, position, noise
  category or keying with `PATCH /api/stations/{id}` (applied at the next tick), and carry their audio over a
  WebSocket (RFC 6455, written from scratch in `include/atmos/ws.hpp`; binary S16LE frames both ways in
  lockstep, server-pushed `welcome` / `status` / `closing` events, close codes 4000–4005). A station whose
  audio connection stays closed for 30 s (`--station-grace`) is removed; within that a reconnecting client
  keeps its id. A slow reader is dropped, never waited for. Clients of 0.x/1.x cannot connect.
  - **The frequency is live**: `POST /api/frequency {"khz", "confirm": true}` moves the band (409 without
    `confirm`, naming who would be cut off); every audio connection closes with 4001, registrations are kept,
    clients reconnect and read the new centre. `POST /api/restart {"confirm": true}` restarts the band (every
    registration dropped, 4002). One band restart per 3 s (429). The page has both, behind a confirmation
    step that names the stations.
  - **A measured ionosphere.** foF2 and M(3000)F2 now come from the CCIR Report 340 maps (the climatology
    inside VOACAP and IRI), reimplemented in `hfsim/ccir.hpp` and checked digit for digit against VOACAP's
    routines; hmF2 from M(3000)F2 (P.533). With `--now` the server also reads prop.kc2g.com: the effective
    sunspot number becomes R12, and live ionosondes correct the maps within about 2,000 km of each one, so the
    model follows the ionosphere near wherever the stations are. `--iono-model ccir|ursi|parametric`,
    `--no-iono-live`; the page and `/api/state` (`iono.model`) say which model and which ionosonde. Checked
    against seven ionosondes (Boulder 2010–2024, Austin, Eglin, Wallops Island, Dourbes, Juliusruh,
    Grahamstown), VOACAP and WSPR (docs/propagation.md, "Validation"): foF2 error 10–15 % against 13–26 % for
    the old fit, which was 30–40 % low on winter mornings and opened 40 m NVIS about 1.5 h late.
  - **`--state FILE`** saves what the page/API changes (frequency, propagation, clock) atomically and
    restores it at startup over the command line, logging what came from the file. The container uses
    `--state /state/settings.json`.
  - **Authentication, all off by default:** an HTTP Basic login (`--web-user`/`--web-password`,
    `$ATMOS_WEB_USER`/`$ATMOS_WEB_PASSWORD`, `--web-password-file`) for the page and the admin API, covering
    reads too unless `--web-public-reads`; the bearer token (`--web-token`) kept as an alternative for
    scripts; `--station-password` for registering. Constant-time comparisons. The page has a sign-in box
    (session storage only) and warns about plain HTTP.
  - **The client library reconnects by itself** after any disconnect (0.5 s doubling to 10 s, jittered;
    re-registers when the station is gone; reports the reason and the new frequency through `on_event` and
    `state_text()`), speaks REST + WebSocket with a small built-in HTTP client, and still builds on Windows.
    `atmos-client --server ws://host:8080` (also `host:port`), reconnects by default, `--no-reconnect` to
    exit instead. `nvis-net.sh` gives each over `--no-reconnect` and a watchdog so a dropped over cannot
    hang the net.
  - **Docs and examples:** `docs/api.md` (new: every endpoint, auth, status codes, rate limits, warnings);
    `docs/server.md` describes the audio WebSocket; `examples/python/` (new, stdlib only): state summary,
    space weather, clock, frequency change, live watch, a station over the WebSocket (`atmos_station.py`),
    and the reusable `atmos_api.py` with a one-file WebSocket client.
  - Tests: `server_test` over the WebSocket; `web_test` rewritten (stations, WebSocket handshake and hostile
    frames, a stalled client, frequency change and band restart with automatic reconnect, a server killed and
    restarted, `--state`, every auth switch); `python_examples_test.py` added to `make test`.
  - Every source file carries an SPDX header and a copyright line. (0.4.0 was never released; its work is
    part of this release.)
- **0.3.0 (2026-12-09)** — atmos-server serves a web page and JSON API on port 8080 (all interfaces; `--web-port`,
  `--web-bind`, `--no-web`): live state, and runtime changes to the space-weather source and values, the
  ionosphere overrides, sporadic E and the simulated clock (jump, back to now, rate), plus "pull live values
  from SWPC". Optional write protection with `--web-token` / `$ATMOS_WEB_TOKEN`. A small built-in HTTP/1.1
  server on its own thread (`server/http.hpp`; no new dependencies); the page (`server/web_ui.html`) is
  embedded at build time. The SWPC thread now always runs, refreshing only while the source is SWPC; in
  manual mode the cache is read at startup so the page can show the last SWPC values. Values the CLI and
  the API both take are now range-checked (SFI 50–400, Kp 0–9, SSN 0–400, foF2 0.5–30 MHz, foE 0.3–10 MHz,
  hmF2 100–800 km, foEs 0.5–30 MHz, MUF(3000) 1–60 MHz, compress ≤ 100000; 0 still means "model" for the
  overrides). `--version` and WELCOME's `server` now carry the real version (they said 0.1). New test
  `tests/web_test`. The audio path and the protocol are unchanged.
- **0.2.2 (2026-12-09)** — Demo `examples/nvis-net/`: a simulated 40 m NVIS net with synthesized voices on a
  private server (`nvis-net.sh`), and a receive-only listening station that plays any atmos server live
  (`listen.sh`). `atmos-client --stdout` streams what a station hears as raw S16LE; `--duration 0` stays on
  until stopped. The library and server are unchanged.

- **0.2.1 (2026-12-08)** — The client library (`include/atmos/client.hpp`) also builds on Windows (Winsock 2,
  MinGW-w64 or MSVC; link `ws2_32`), for atmos-radio's Windows build. The POSIX code path behaves as before;
  the server is unchanged (Linux only).
- **0.2.0 (2026-12-07)** — Clustered static crashes (`CrashNoise`: Poisson flashes of crash clusters, each a
  decaying burst with heavy-tailed peaks) and a mains-synchronous noise floor (`MainsModulation`, fitted to
  80/160 m recordings); presets `nvis_crashes` and `urban_crashes`; `Channel::by_name` (with
  `HFSIM_HAS_PRESET_BY_NAME`) so hosts pick up new presets by name. The older presets are bit-identical.
  Note: the older `nvis` / `noisy_urban` static, through a 3 kHz filter, is a continuous rough floor 12–18 dB
  above the stated S/N rather than distinct crashes; use the crash presets to test impulse handling.
  Version header added. The networked multi-station server (flavor 2, stages 1–2) and its docs are included.
- **0.1.0** — Everything before version numbers: the local channel (Watterson fading, Doppler, QRN/QRM/PLC,
  SSB filter and AGC, recorded-noise replay, presets), renamed from `hf-channel-sim` on 2026-12-04.

## Provenance

The impulsive-noise model already earned its keep: testing an LDPC HF receiver against it showed naive
Gaussian-LLR decoding **collapses** under realistic QRN (block-error rate 1.0 at every SNR under heavy
impulses — the modem simply would not function), while **impulse-robust LLR** (blank outliers before the
decoder) recovers it to near the no-impulse threshold — a large, qualitative real-world gain. That design
change exists because a realistic-noise model surfaced it; AWGN never would. This library is the
generalization of that tool.

## License

GPL-3.0-or-later. See [`LICENSE`](LICENSE). Every source file carries an SPDX
`GPL-3.0-or-later` header and a copyright line.

Third-party pieces: no third-party code is bundled. atmos-server links **libcurl** dynamically (curl licence,
MIT-style, GPL-compatible) for the SWPC and KC2G fetches; the SWPC data is a U.S. Government work fetched at
run time, and KC2G's data (prop.kc2g.com, Andrew Rodland, from the GIRO ionosonde network) is fetched at run
time, not bundled. `include/hfsim/ccir_maps.hpp` holds the **CCIR Report 340** and **URSI-88** map
coefficients (public domain), generated by `tools/gen_ccir.py` from the files distributed with NTIA/ITS
**VOACAP** (public domain) in J.A. Watson's **voacapl**; `ccir.hpp` is a new implementation of the published
method, not VOACAP code. Full credits: docs/propagation.md, "Sources and credits". The NVIS-net
demo uses **espeak-ng** (GPL-3) or downloads **Piper** and a voice model at the user's request
(`--install-piper`); nothing of either is in this repository.

Copyright (C) 2026 Jeff Francis, N0GQ.
