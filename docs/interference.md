# Interference — the structured QRM (`hfinterf.hpp`)

The non-random part of real HF degradation: man-made periodic noise and in-band carriers. At modern QTHs
this is as big a problem as atmospheric noise — solar inverters, switching supplies, PLC combs,
tuner-uppers, idling data carriers, OTH radar — and, unlike Gaussian noise, it is **structured**, so
receivers fight it with notches and tone excision (PACTOR-4 ships six auto-notches for exactly this). This
module generates it so a modem can be designed and verified against it.

All three generators **add** to a real-valued passband waveform at sample rate `fs`:
`void add(std::vector<float> &x, double fs) const`. Push as many instances as you like into
`Channel::cw`, `Channel::comb`, `Channel::sweep`.

Amplitudes are in the **same units as the signal samples** — scale relative to your signal's amplitude (a
unit-amplitude tone has RMS 0.707, power 0.5).

---

## `CwCarrier` — a steady CW carrier

A pure tone in the passband: tuner-upper, idling data carrier, or heterodyne. Narrowband — in a
multicarrier modem it corrupts the tone(s) it overlaps, which a per-carrier SNR estimate should detect and
the decoder should excise/down-weight.

| Field | Meaning | Typical range | Default |
|-------|---------|---------------|---------|
| `hz` | Tone frequency (audio passband) | `500 … 2500` | `1000.0` |
| `amp` | Amplitude (signal units) | `0.1 … 1.0` | `0.2` |
| `phase` | Initial phase (radians) | `0 … 2π` | `0` |

---

## `PowerlineComb` — powerline / PLC comb

Discrete lines at multiples of a base spacing (mains-harmonic buzz, PLC tone grids), amplitude rolling off
with harmonic number. The structured analogue of broadband man-made noise.

| Field | Meaning | Typical range | Default |
|-------|---------|---------------|---------|
| `base_hz` | Line spacing in the passband (e.g. 2× mains, or a PLC grid) | `60 … 240` | `120.0` |
| `f_lo` | Low edge — lines below this are skipped | `300 … 500` | `300.0` |
| `f_hi` | High edge — lines above this are skipped | `2400 … 2900` | `2700.0` |
| `amp` | Amplitude of the strongest (first in-band) line | `0.1 … 0.6` | `0.3` |
| `rolloff` | Per-line amplitude decay (multiplied each harmonic) | `0.7 … 0.95` | `0.85` |

Preset feel: light residential buzz `amp 0.2–0.3`, aggressive urban PLC `amp 0.5, rolloff 0.9`.

---

## `SweepingCarrier` — OTH radar / ionosonde / chirp sounder

A tone whose frequency ramps across the band and wraps, repeatedly — it sweeps through each data tone
briefly, so it tests transient excision and interleave robustness.

| Field | Meaning | Typical range | Default |
|-------|---------|---------------|---------|
| `f0` | Sweep start frequency | `300 … 500` | `300.0` |
| `f1` | Sweep end frequency (wraps back to `f0`) | `2400 … 2900` | `2700.0` |
| `sweep_hz_per_s` | Sweep rate | `1000 … 50000` | `5000.0` |
| `amp` | Amplitude (signal units) | `0.2 … 1.0` | `0.5` |

A fast sweep (tens of kHz/s) mimics an ionosonde/chirp sounder passing through; a slower one mimics OTH
radar dwell.

---

**Standards / realism:** these are phenomenological generators of the dominant structured QRM classes, not
measurements of any particular interferer. They produce the *shapes* (narrow line, harmonic comb, linear
chirp) that excision algorithms must handle. **Accuracy limits:** real interferers have richer spectra
(gap-discharge noise, data modulation on "carriers", non-linear comb spacing drift) and time structure not
modeled here. Use the `Channel::recorded_noise` replay hook to inject a real off-air QRM capture when you
need ground truth.

**Note on the P.372 floor:** the noise-*floor* scaling is a level model (set the background σ /
`Channel::floor_ratio`), not a waveform generator — see [`noise.md`](noise.md).
