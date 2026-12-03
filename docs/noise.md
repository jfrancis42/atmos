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
this generator draws impulses independently per sample. Both are on the roadmap (full multi-term mixture,
burst state). Validate the amplitude PDF / APD against recorded off-air noise before trusting absolute
numbers.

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
