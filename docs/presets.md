# Scenario presets

`hfsim::Channel` exposes named static factories that return a fully-configured channel for a common
condition. Each takes the working sample rate, sets both `Channel::fs` and `Propagation::fs`, picks a
P.372-scaled noise floor for a representative band, and wires up plausible fading / interference / QRN.

```cpp
hfsim::Channel ch = hfsim::Channel::residential(9600);
ch.snr_db = 7;                 // then tune any knob you like
ch.cw.push_back(hfsim::CwCarrier{1800.0, 0.2});
```

> **These are reasonable starting points for stress-testing, not calibrated conditions.** They have not
> been validated against measured paths (see the accuracy gate in the top-level README). Use them for
> relative comparison and design exploration; tune the returned `Channel` for anything specific.

## What each preset sets

The floor column is `NoiseFloor::power_ratio(f_MHz, env)` referenced to `QuietRural` at the same frequency.

| Preset | Models | `snr_db` | Floor (`power_ratio`) | Fading | Impulsive QRN | Interference / front-end |
|--------|--------|----------|-----------------------|--------|---------------|--------------------------|
| `quiet_rural` | Quiet rural QTH, good propagation | 20 | `QuietRural` @ 7 MHz | `good` | none (`eps=0`) | none |
| `residential` | Typical suburban QTH | 10 | `Residential` @ 7 MHz | `moderate` | light (`0.01`, γ=100) | one `PowerlineComb` |
| `noisy_urban` | Noisy urban QTH, poor path | 3 | `Business` @ 7 MHz | `poor` | heavy (`0.05`, γ=300) | strong comb (`amp 0.5`) + tuner-upper CW @1500 Hz; `intermod_k=0.05`, `clip_lim=8` |
| `polar_flutter` | Auroral / polar / TEP flutter | 8 | `Rural` @ 14 MHz | `flutter` (5 Hz spread) | light (`0.005`, γ=100) | none |
| `nvis_nearby_storm` | NVIS short-skip, nearby thunderstorm | 6 | `Rural` @ 3.5 MHz | `nvis` | very heavy (`0.08`, γ=800) | none |
| `nvis_crashes` | `nvis_nearby_storm` with the storm as clustered crashes | 6 | as `nvis_nearby_storm` | `nvis` | none i.i.d.; `CrashNoise` near cell (0.25 flashes/s, 4 crashes each, median 30 dB, 4 ms) + distant sferics (20/s, 6 dB, 1.5 ms) | none |
| `urban_crashes` | `noisy_urban` with crashes and a mains-synchronous floor | 3 | as `noisy_urban` | `poor` | none i.i.d.; `CrashNoise` distant storms (3 flashes/s, 2 crashes each, median 12 dB, 2 ms); `MainsModulation` 60 Hz, 7 dB | as `noisy_urban` |

## Notes on individual presets

- **`quiet_rural`** — the gentle reference: enough fade and AWGN to be non-trivial, no man-made QRM, no
  impulses. A modem that struggles here has a real problem.
- **`residential`** — the "typical ham" case: moderate Watterson fade, a modest noise floor, light QRN,
  and the powerline comb that dominates most suburban stations.
- **`noisy_urban`** — a deliberately hostile case. The high floor + heavy QRN drive large sample
  amplitudes, so the cubic `intermod_k` is paired with `clip_lim=8` to model a front end that overloads
  and clips rather than running away numerically (which is also physically what happens).
- **`polar_flutter`** — the fading knob turned to auroral/TEP flutter (5 Hz Doppler spread); stresses
  carrier tracking and short interleavers more than it stresses SNR.
- **`nvis_nearby_storm`** — high-angle NVIS geometry (longer delay, modest spread) with a close lightning
  source: frequent, very strong impulses. The canonical case for impulse-robust decoding.

- **`nvis_crashes`, `urban_crashes`** (2026-12-07) — the same channels with the static as events
  (`CrashNoise`, see [`noise.md`](noise.md)): seconds of quiet floor broken by clusters of crashes 20-45 dB
  over it, instead of a floor roughened everywhere. The i.i.d. presets are unchanged (bit for bit).
  The crash parameters are from the lightning literature, not fitted (no storm recording yet); the
  mains modulation of `urban_crashes` is fitted to 80 m recordings. **The S/N means less noise here:** the
  i.i.d. presets add +18 dB (`nvis_nearby_storm`) and +12 dB (`noisy_urban`) of average power on top of
  the floor that `snr_db` sets; the crash presets add about +6 dB and +1 dB, concentrated in the crashes.
  Measured through a 300-3000 Hz filter at `snr_db` 25 (300 s, `examples/noisegen`):

  | Preset | kurtosis | `Vd` dB | APD dB over rms at 1 % / 0.1 % / 0.01 % | events > 15 dB over median | inter-arrival CV, Fano (Poisson 1, 1) |
  |---|---|---|---|---|---|
  | `nvis_nearby_storm` | 12 | 4.0 | 11.3 / 14.5 / 16.4 | 18/s, 0.5 ms | 0.9, 1.1 (at > 10 dB: 65/s, 0.5, 0.3) |
  | `noisy_urban` (no tones) | 29 | 4.9 | 12.5 / 17.6 / 20.9 | 47/s, 0.9 ms | 0.7, 0.4 |
  | `nvis_crashes` | 991 | 5.9 | 4.8 / 21.7 / 30.8 | 1.3/s, 3 ms | 1.5, 3.8 (clustered) |
  | `urban_crashes` (no tones) | 180 | 2.0 | 7.7 / 15.4 / 23.4 | 1.1/s, 1.2 ms | 1.0, 1.1 |
  | recordings, 2026-12-06/07 (11) | 3.0-3.9 | 1.05-1.35 | 6.6-8.1 / 8.2-10.1 / 9.2-11.2 | none | — |

  The `Vd` values sit inside the range ITU-R P.372 gives for HF atmospheric noise (from memory of its
  figures, ~2 to ~10 dB depending on bandwidth and storm activity: check the Recommendation before relying
  on it); the recordings, with no storms, are 1.05-1.35 (Gaussian is 1.05).

## Rolling your own

Any preset is just a convenience; build a channel field by field for full control — see
[`channel.md`](channel.md) for the top-level knobs and [`fading.md`](fading.md) /
[`noise.md`](noise.md) / [`interference.md`](interference.md) / [`frontend.md`](frontend.md) for each
module's fields.
