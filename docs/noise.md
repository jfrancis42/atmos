# Noise — impulsive QRN + ITU-R P.372 floor (`hfnoise.hpp`)

Real HF noise is dominated by **impulsive** atmospheric (lightning QRN) and man-made impulse noise, which
is heavy-tailed and emphatically **not** Gaussian. An AWGN model is far too kind: a receiver that assumes
Gaussian noise is severely hurt by impulses, and impulse blanking/clipping before soft-decision decoding
recovers most of that loss. This module gives you both the impulsive generator and a *level* model for how
high the background sits.

Two things live here, with different jobs:

- `ImpulsiveNoise` — a **waveform generator**: adds heavy-tailed noise samples to a buffer.
- `NoiseFloor` — a **level model**: tells you how high the background should be (vs frequency / environment),
  so you can scale the background σ (or `Channel::floor_ratio`) realistically per scenario.

---

## `ImpulsiveNoise` — Middleton-Class-A-like impulsive noise

Each sample is background `N(0, σ_bg²)` with probability `(1 − eps)`, or impulsive
`N(0, σ_bg² · (1 + gamma))` with probability `eps`. This is the `m ∈ {0, ≥1}` truncation of the Middleton
Class A amplitude PDF (a Poisson sum of impulses whose envelope PDF is a weighted sum of Gaussians) —
tractable, and adequate to drive impulse-robust receiver design.

| Field | Meaning | Typical range | Notes |
|-------|---------|---------------|-------|
| `eps` | Impulse probability per sample (fraction of samples hit) | `0.005 … 0.1` | `0` ⇒ pure AWGN. Default `0.02`. |
| `gamma` | Impulse power / background power | `100 … 1000+` (≈ +20 … +30 dB) | Default `100`. Higher = more violent impulses. |

Preset values by condition:

| Condition | `eps` | `gamma` |
|-----------|-------|---------|
| Quiet (no QRN) | `0.0` | `0.0` |
| Light / distant storms | `0.005–0.01` | `100` |
| Moderate urban impulse | `0.05` | `300` |
| Nearby thunderstorm | `0.08` | `800` |

**Methods**

- `double sample(double sigma_bg, RNG &rng) const` — one real noise sample at background σ.
- `void add(std::vector<float> &x, double sigma_bg, RNG &rng) const` — add noise in place.
- `double mean_power(double sigma_bg) const` — average mixture power `σ_bg² · (1 + eps·gamma)` (bookkeeping).

**Standard approximated:** Middleton Class A impulsive-noise model. The exact Class A envelope PDF is a
weighted sum of Gaussians with variances `σ_m² = σ² · (m/A + Γ')/(1 + Γ')` and weights `e^{−A} A^m / m!`
(`A` = impulsive index, `Γ'` = Gaussian-to-impulsive power ratio). This module uses the 2-term truncation.

**Accuracy limits:** the 2-component mixture matches the heavy tail qualitatively but not a measured
Amplitude Probability Distribution (APD) curve. Real QRN is also **bursty** (impulses cluster in time);
this generator draws impulses independently per sample: for that, use `CrashNoise` (below). A full
multi-term mixture is still on the roadmap.

**What the i.i.d. form looks like through a receiver (measured 2026-12-07).** Through a 300-3000 Hz
filter the presets' i.i.d. impulses stop looking like crashes: `nvis_nearby_storm` (8 % of samples at
800x) becomes a continuous crackle with ~65 events a second more than 10 dB over the median envelope, each
~2 ms, spaced *more evenly* than random (inter-arrival CV 0.5, Fano factor 0.3; a Poisson process gives 1),
kurtosis 12, and it adds **+18 dB** to the average noise power. That is a raised, rough floor, not static
crashes with quiet between them. Validate the amplitude PDF / APD against recorded off-air noise before trusting absolute
numbers.

---

## `CrashNoise` — clustered static crashes (2026-12-07)

Atmospheric static as discrete events: flashes arrive as a Poisson process, each flash is a cluster of
crashes (a Neyman-Scott cluster process), and each crash is Gaussian noise under a fast-rise,
exponential-decay envelope, which the receiver's filter turns into the band-limited damped transient you
hear. Every component has its own random generator, so adding crashes leaves the floor's random draws, and
every existing preset's output, unchanged (checked bit for bit). Add any number to `Channel::crashes`.

| Field | Meaning | Default | Source of the presets' values |
|-------|---------|---------|-------------------------------|
| `flash_rate` | flashes per second (Poisson); 0 = off | 0 | a nearby active cell: a few flashes a minute to ~20 a minute (literature); distant storms: tens of weak sferics a second |
| `strokes_mean` | mean crashes per flash (geometric, >= 1) | 1 | negative cloud-to-ground flashes: 3-5 strokes, ~20 % single (Rakov & Uman 2003, ch. 4) |
| `stroke_gap_ms` | median gap between crashes in a flash (log-normal, ln-sd 0.6) | 60 | interstroke interval, geometric mean ~60 ms (same) |
| `peak_db`, `peak_sd_db`, `peak_max_db` | crash peak power over the floor, dB: log-normal, capped | 20, 6, 50 | chosen so the APD and voltage deviation `Vd` land in the ITU-R P.372 range for HF atmospheric noise (see below) |
| `subsequent_db` | later crashes in a flash relative to the first | −6 | subsequent return strokes carry 1/2-1/3 of the first's peak current |
| `decay_ms`, `decay_sd` | median envelope decay time constant, its ln-sd | 3, 0.6 | crashes of 1-20 ms as heard through a 3 kHz receiver |
| `rise_ms` | envelope rise | 0.2 | |

`mean_power_ratio()` gives the crashes' average power over the floor (bookkeeping; ignores the cap).
`CrashGen` is the running state (continuous across `Stream` blocks).

**Accuracy limits.** Nothing in this model is fitted to a recording of storm static yet: the eleven
off-air recordings so far (IC-7300, 160-15 m, 2026-12-06 afternoon and 2026-12-07 dawn, December) contain
no atmospheric crashes at all (see *What the recordings show* below). The storm parameters are
literature values and engineering choices, marked as such; fit them to a summer-night recording when
there is one. A recording made with the receiver's AGC on will not give crash amplitudes directly: the
AGC's fast attack compresses a crash and its decay quiets what follows (inferred from how an AGC works,
not measured here); record storm static with the AGC off or slow, or fit through simplex-sim's `--agc`.

## `MainsModulation` — the floor swelling with the mains cycle (2026-12-07, fitted)

The floor's power times a von Mises bump in the mains phase, normalised to a mean of 1 (average power
unchanged): `g(φ) = exp(k cos 2πφ) / I0(k)`, `k = depth_db · ln10 / 20`.

| Field | Meaning | Default |
|-------|---------|---------|
| `hz` | repetition rate: 60/120 Hz (North America), 50/100 Hz; 0 = off | 0 |
| `depth_db` | peak-to-trough power, dB | 0 |

Fitted to the recordings: 80 m (3591 kHz, two days) 60 Hz, 7 dB; 160 m (1843 kHz) 120 Hz, 5-6 dB.
At 60 Hz / 7 dB the model gives, against the 3591 kHz recording of 2026-12-06: folded peak over median
3.6 dB (3.6), synchronous share of the power 0.30 (0.25), kurtosis 3.84 (3.73), `Vd` 1.37 dB (1.35), APD
level exceeded 1 % of the time 7.8 dB over rms (7.7), 0.1 % 10.0 (9.6). The real swell is narrower (half
width ~3 ms of the 16.7 ms cycle against 4.7) and its extreme tail ~1 dB lower (APD at 0.001 %: 11.3 dB against 12.9).

## What the recordings show (2026-12-07)

Eleven recordings: 2026-12-06 21:16-21:35 UTC on 3591, 7055, 10142, 14115, 18113, 21115 kHz (180 s each)
and 2026-12-07 14:04-14:30 UTC (dawn) on 1843, 3591, 3623, 7055, 10142 kHz (300 s each); IC-7300, USB,
3 kHz filter, AGC MID, 48 kHz mono. Measured after resampling to 9600 Hz and a 300-3000 Hz filter, each
against a phase-randomised copy of itself (same spectrum, Gaussian) as the reference:

- **No atmospheric static** on any of them: no crash more than 15 dB over the median envelope on any file,
  and none more than 10 dB except a few per minute at most (the Gaussian reference gives none at 10 dB).
- **The non-Gaussian part is the power line.** 160 and 80 m (kurtosis 3.4-3.9) have their envelope
  modulated at 60 Hz (80 m) or 120 Hz (160 m) and their harmonics, 20-33 dB over the modulation
  spectrum's median; 15-25 % of the noise power is mains-synchronous. 40 m and up are within a few tenths
  of Gaussian (kurtosis 3.0-3.15).
- **No tall peaks.** The highest envelope in each file is 11-13 dB over rms, about what Gaussian noise of
  the same length reaches (11.5-12.7 dB on the phase-randomised copies). The AGC holds every file at
  nearly the same level (rms 1,600-1,930 of 32,767, peaks 8,700-9,600).
- Other envelope lines, not at a mains harmonic, on 160 m (36, 84, 168 Hz) and 30 m this morning (85.5 Hz):
  some local device; not modelled.

---

## `NoiseFloor` — ITU-R P.372 man-made noise *level*

A level model, not a waveform. Man-made noise median figure `Fam` (dB above thermal `kTB`) falls with
frequency as `Fam = c − d·log10(f_MHz)`; atmospheric and galactic noise add on top, strongest at low HF
and (atmospheric) at night/summer. Use it to pick a realistic background σ per band/environment instead of
assuming a flat floor.

**Environment presets** (the `Env` enum; `(c, d)` coefficients):

| `Env` | `c` | `d` | Typical use |
|-------|-----|-----|-------------|
| `Business` | 76.8 | 27.7 | Dense commercial / industrial — the noisiest |
| `Residential` | 72.5 | 27.7 | Typical suburban QTH |
| `Rural` | 67.2 | 27.7 | Rural |
| `QuietRural` | 53.6 | 28.6 | Carefully sited quiet rural — the modern best case |
| `Galactic` | 52.0 | 23.0 | Galactic-noise-limited (reference floor at higher HF) |

**Methods**

- `static double fam_db(double f_mhz, Env e = Residential)` — median external noise figure `Fam` at `f_MHz`.
- `static double power_ratio(double f_mhz, Env e, Env ref = QuietRural)` — background power of `e` relative
  to a reference environment, as a linear ratio. Feed this straight into `Channel::floor_ratio` to scale a
  chosen SNR between scenarios.

**Standard approximated:** ITU-R P.372 (radio noise). **Accuracy limits:** uses the man-made median `Fam`
coefficients only; it does not yet include the full atmospheric/galactic tables, nor time-of-day/season
variation. Refine with the full P.372 tables before claiming per-band/per-hour realism.
