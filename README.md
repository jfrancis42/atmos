# atmos — a realistic HF channel simulator (C++17, header-only)

> **STATUS: private / pre-release.** This is a working, self-contained library, but it has **not yet
> passed its accuracy gate** (validation against recorded real off-air HF). Treat the numbers as
> *plausible stress conditions*, not calibrated truth, and **expect APIs and defaults to change.**
>
> **Renamed from `hf-channel-sim` (2026-12-04).** The C++ API (namespace `hfsim`, the `hfsim/` include
> path) is unchanged. `atmos` is planned to grow two "flavors": (1) the local, same-host channel this
> library already provides, used to join two radios/modems on one computer; (2) a networked server that
> computes per-station-pair atmospheric effects from each client's lat/lon, a chosen HF frequency and GMT
> time, and live or manual propagation inputs (SFI/MUF/…). Flavor 2 is future work — see the design notes
> in `design/` (git-excluded).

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

Per-effect documentation — every knob, its meaning, typical range, preset values, the standard it
approximates, and its accuracy limits — is in [`docs/`](docs/):

- [`docs/noise.md`](docs/noise.md) — impulsive noise + ITU-R P.372 floor (Middleton Class A)
- [`docs/interference.md`](docs/interference.md) — CW / comb / sweep
- [`docs/fading.md`](docs/fading.md) — multipath, Doppler, Faraday, fade events, scatter (Watterson/CCIR)
- [`docs/frontend.md`](docs/frontend.md) — SSB filter, AGC, clip, intermod
- [`docs/channel.md`](docs/channel.md) — the composite `Channel`, ordering, non-reciprocity, replay
- [`docs/presets.md`](docs/presets.md) — the named scenario presets and how they are built

## Quick start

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
cd tests && make test          # compiles smoke.cpp, exercises every module, exits 0 on pass
```

## KNOBS overview

Every effect exposes plain public fields — there are no hidden parameters. The headings below are the
high-level knobs; see [`docs/`](docs/) for every field, its units, typical range and presets.

- **Noise floor / SNR** — `Channel::snr_db` (AWGN S/N in `ref_hz`; ≥ 90 disables synthetic AWGN),
  `Channel::floor_ratio` (extra background-power factor, typically from `NoiseFloor::power_ratio(f, env)`),
  and the `NoiseFloor` environment presets (`Business … QuietRural … Galactic`).
- **Impulsive QRN** — `ImpulsiveNoise::eps` (impulse probability per sample, ~0.005–0.1) and `gamma`
  (impulse/background power ratio, ~100–1000+). `eps = 0` ⇒ pure AWGN.
- **Interference** — `CwCarrier{hz, amp}`, `PowerlineComb{base_hz, f_lo, f_hi, amp, rolloff}`,
  `SweepingCarrier{f0, f1, sweep_hz_per_s, amp}`; push as many as you like into `Channel::{cw,comb,sweep}`.
- **Propagation** — `Propagation::paths` (multipath taps, each with `delay` + `doppler_hz`; use the
  `good/moderate/poor/flutter/nvis` path presets), `doppler_shift_hz`, `doppler_drift_hz_s`,
  `tid_depth_hz`/`tid_period_s`, `faraday_rate_hz`, `scatter_*`, and `fade_events` (`{start_s, dur_s, depth_dB}`).
- **RX front-end** — `Channel::use_ssb` + `ssb{f_lo, f_hi, Q}`, `Channel::use_agc` + `agc{target, attack, decay}`,
  `Channel::clip_lim` (0 ⇒ none), `Channel::intermod_k` (0 ⇒ linear).
- **Record-and-replay** — `Channel::recorded_noise` (inject a real off-air capture, scaled to the floor).
- **Scenario presets** — `Channel::quiet_rural / residential / noisy_urban / polar_flutter /
  nvis_nearby_storm`, each a fully-configured `Channel` you can tune further.

## Accuracy caveats and the accuracy gate

**This library is physically motivated but not yet validated.** The pieces are deliberately tractable
approximations:

- Impulsive noise is a **2-component** Gaussian mixture (the `m ∈ {0, ≥1}` truncation of Middleton
  Class A), adequate to drive impulse-robust receiver design but not yet matched to a measured APD.
- The noise floor uses **approximate** ITU-R P.372 man-made `Fam` coefficients, not the full tables.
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
and named scenario presets.

Still to do before a standalone public release:

- **Pass the accuracy gate** (above) — the gating item.
- Fuller models: multi-term Middleton mixture; full P.372 tables → background power per band/hour/season;
  measured scattering functions; burst/clustered QRN state.
- Oscillator imperfections (phase noise, drift, dynamic frequency offset at both ends).
- Record-and-replay capture tooling (IQ capture → `recorded_noise`).
- A frozen public API and versioned releases.

## Provenance

The impulsive-noise model already earned its keep: testing an LDPC HF receiver against it showed naive
Gaussian-LLR decoding **collapses** under realistic QRN (block-error rate 1.0 at every SNR under heavy
impulses — the modem simply would not function), while **impulse-robust LLR** (blank outliers before the
decoder) recovers it to near the no-impulse threshold — a large, qualitative real-world gain. That design
change exists because a realistic-noise model surfaced it; AWGN never would. This library is the
generalization of that tool.

## License

GPL-3.0-or-later. See [`LICENSE`](LICENSE). Every source file carries an SPDX
`GPL-3.0-or-later` header.

Copyright (C) 2026 Jeff Francis, N0GQ.
