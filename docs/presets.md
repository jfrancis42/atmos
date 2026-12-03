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

## Rolling your own

Any preset is just a convenience; build a channel field by field for full control — see
[`channel.md`](channel.md) for the top-level knobs and [`fading.md`](fading.md) /
[`noise.md`](noise.md) / [`interference.md`](interference.md) / [`frontend.md`](frontend.md) for each
module's fields.
