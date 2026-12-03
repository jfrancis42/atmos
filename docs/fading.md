# Propagation & fading — the ionosphere (`hffade.hpp`)

The ionospheric dynamics of a real HF path, applied in place to a **real passband waveform**. The module
is self-contained: it bundles its own radix-2 FFT to form the analytic (complex) signal, applies the
complex channel, and takes the real part back out.

```cpp
hfsim::Propagation p;
p.fs = 9600;
p.paths = hfsim::Propagation::moderate(p.fs);   // Watterson moderate
p.doppler_shift_hz = 2.0;                        // bulk shift
p.apply(x, rng);                                 // std::mt19937_64 &
```

---

## Multipath (Watterson)

`std::vector<Path> paths;` — a set of independent Rayleigh-fading taps. Each `Path`:

| Field | Meaning | Units |
|-------|---------|-------|
| `delay` | Tap delay | **samples** at `fs` (e.g. `lround(0.001 * fs)` = 1 ms) |
| `doppler_hz` | Doppler **spread** of this tap's fading | Hz (frequency-domain; higher = faster fade) |

Each tap's gain is a unit-mean-power complex Gaussian process built as a 16-sinusoid sum (`Fader`),
giving classic Rayleigh fading at the specified Doppler spread. This is the **Watterson** mid-latitude
narrowband model: two (or more) independent Rayleigh paths with a delay spread and a Doppler spread.

**Path presets** (static factories, each takes `fs`):

| Preset | Delay spread | Doppler spread | Models |
|--------|--------------|----------------|--------|
| `good(fs)` | 0.5 ms | 0.1 Hz | CCIR "good" |
| `moderate(fs)` | 1 ms | 0.5 Hz | CCIR "moderate" |
| `poor(fs)` | 2 ms | 1.0 Hz | CCIR "poor" |
| `flutter(fs)` | 1 ms | 5.0 Hz | Auroral / polar / TEP flutter (just a high Doppler spread) |
| `nvis(fs)` | 3 ms | 0.3 Hz | NVIS high-angle (longer delay, modest spread) |

**Standard approximated:** Watterson (ITU-R F.1487 / CCIR good-moderate-poor). The three CCIR grades use the
canonical delay/Doppler pairs; flutter and NVIS are parameter presets on the same machinery.

---

## Doppler **shift** (bulk + time-varying)

Watterson spreads but does not *shift*. Real paths move the whole signal (dawn/dusk, TIDs), which stresses
AFC and carrier tracking.

| Field | Meaning | Typical range |
|-------|---------|---------------|
| `doppler_shift_hz` | Constant bulk frequency shift | `−5 … 5` Hz |
| `doppler_drift_hz_s` | Linear drift of the shift (dawn/dusk) | `0 … 1` Hz/s |
| `tid_depth_hz` | Amplitude of a slow sinusoidal shift modulation (TIDs) | `0 … 2` Hz |
| `tid_period_s` | Period of that TID modulation | `30 … 1800` s (`0` disables) |

The instantaneous shift is `doppler_shift_hz + doppler_drift_hz_s·t + tid_depth_hz·sin(2π t / tid_period_s)`.

---

## Polarization / Faraday fading

| Field | Meaning | Typical range |
|-------|---------|---------------|
| `faraday_rate_hz` | O/X-mode rotation rate on a single-pol antenna | `0 … 0.5` Hz (`0` disables) |

Applies a `0.1 + 0.9·|cos(2π·rate·t)|` amplitude envelope — slow, deep fades that never go fully to zero
(a 10% floor). Models Faraday rotation beating against a fixed-polarization antenna.

---

## Deep-fade events

`std::vector<std::array<double,3>> fade_events;` — each entry is `{start_s, duration_s, depth_dB}`. During
the window the signal is attenuated by `depth_dB`. Models SID/Dellinger flare blackouts and near-MUF deep
selective nulls.

Example: `p.fade_events.push_back({120.0, 30.0, 40.0});` — a 40 dB fade from t=120 s for 30 s.

---

## Scatter echo

A single moving-reflector echo (aircraft / meteor): a delayed, Doppler-shifted copy of the signal.

| Field | Meaning | Typical range |
|-------|---------|---------------|
| `scatter_delay` | Echo delay | seconds (`0` + `scatter_amp=0` disables) |
| `scatter_doppler_hz` | Echo Doppler shift (reflector velocity) | `±50` Hz |
| `scatter_amp` | Echo amplitude relative to the direct signal | `0 … 0.5` (`0` disables) |

---

**Accuracy limits:** Watterson is the accepted mid-latitude narrowband standard, but it is narrowband and
mid-latitude — wideband, high-latitude, and equatorial paths need different models. The Doppler-shift,
Faraday, fade-event and scatter additions are physically motivated practical approximations, not fitted to
measured scattering functions. The `Fader` uses a fixed 16-sinusoid sum (good Rayleigh statistics, finite
correlation detail). Validate fade-depth and Doppler-spread distributions against recorded real paths
before relying on absolute numbers.
