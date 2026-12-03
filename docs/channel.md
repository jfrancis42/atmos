# The composite channel — `hfsim::Channel` (`hfchan.hpp`)

`Channel` ties the four effect modules together and applies them to a real passband waveform in the
**physical order** a signal actually encounters them, from transmitter through the ionosphere to the
receiver's front end.

```cpp
#include "hfsim/hfchan.hpp"

std::mt19937_64 rng(1234);
hfsim::Channel ch;
ch.fs = 9600; ch.prop.fs = 9600;       // keep Channel::fs and Propagation::fs in sync
ch.snr_db = 10;
ch.prop.paths = hfsim::Propagation::moderate(ch.fs);
ch.impulse = hfsim::ImpulsiveNoise(0.02, 200.0);
ch.apply(audio, rng);                  // degrades `audio` in place
```

## Processing order (`apply`)

1. **Propagation** — `prop.apply()`: multipath fade, Doppler shift/drift/TID, Faraday fade, fade events,
   scatter echo.
2. **Interference** — all `cw`, then `comb`, then `sweep` are added (other transmitters at the antenna,
   before the noise floor).
3. **Noise** — if `snr_db < 90`, AWGN at the `ref_hz`-referenced floor (scaled by `floor_ratio`), with the
   impulsive QRN folded into the same per-sample draw (`impulse.eps`/`gamma`).
4. **Record-and-replay** — if `recorded_noise` is non-empty, a real captured segment is scaled to the
   floor and added (looped to length).
5. **RX front-end** — `intermod` (if `intermod_k > 0`), then `clip` (if `clip_lim > 0`), then `ssb` (if
   `use_ssb`), then `agc` (if `use_agc`).

## Top-level knobs

| Field | Meaning | Typical range / default |
|-------|---------|-------------------------|
| `fs` | Sample rate (Hz) | default `9600` — set `prop.fs` to match |
| `ref_hz` | Reference bandwidth for `snr_db` | default `3000` (SSB voice bandwidth) |
| `snr_db` | AWGN signal-to-noise in `ref_hz` | `−5 … 30`; **`≥ 90` disables synthetic AWGN** (default `99`) |
| `floor_ratio` | Extra background-power factor | `1.0` default; set from `NoiseFloor::power_ratio(f, env)` |
| `prop` | `Propagation` (fading/Doppler/…) | see [`fading.md`](fading.md) |
| `impulse` | `ImpulsiveNoise` QRN | `eps = 0` ⇒ none; see [`noise.md`](noise.md) |
| `cw` / `comb` / `sweep` | vectors of interferers | see [`interference.md`](interference.md) |
| `ssb` + `use_ssb` | SSB filter | off by default; see [`frontend.md`](frontend.md) |
| `agc` + `use_agc` | AGC | off by default |
| `clip_lim` | Hard-clip limit | `0` ⇒ none |
| `intermod_k` | Cubic intermod strength | `0` ⇒ linear |
| `recorded_noise` | Real off-air capture to inject | empty ⇒ synthetic only |

`static double sig_power(const std::vector<float> &y)` computes mean power over signal-present (nonzero)
samples; it is used internally to reference the noise floor to the signal.

## Path non-reciprocity (important for ARQ)

An HF path is **not reciprocal** — the return/ACK path can be worse than the forward/data path. Model the
two directions as **two independent `Channel` instances** with different seeds and parameters:

```cpp
hfsim::Channel fwd = hfsim::Channel::residential(9600);
hfsim::Channel rev = hfsim::Channel::noisy_urban(9600);   // ACK path worse
std::mt19937_64 rng_fwd(1), rng_rev(2);
fwd.apply(data_audio, rng_fwd);
rev.apply(ack_audio, rng_rev);
```

Testing ARQ with a single symmetric channel is dishonest — the whole point of this knob is that the
acknowledgement can fail when the data got through, and vice versa.

## Record-and-replay (ground truth)

Set `recorded_noise` to a real off-air capture (noise/QRM samples) and it is scaled to the configured
floor and mixed in. This is the realism gold standard and the accuracy check for the model-based pieces:
while the synthetic models are still being validated (see the accuracy gate in the top-level README), you
can inject genuine off-air degradation today.

## Scenario presets

`Channel` provides named static factories that return a fully-configured channel you can tune further:
`quiet_rural`, `residential`, `noisy_urban`, `polar_flutter`, `nvis_nearby_storm`. Each takes the working
sample rate. See [`presets.md`](presets.md) for exactly what each one sets.
