# Propagation — per-station-pair HF paths (`hfprop.hpp`, `hfgeo.hpp`)

> **Flavor 2, work in progress (stage 1 of the networked server).** This is the propagation core only.
> Nothing in `hfprop.hpp` fetches anything; every input is given by the caller. The server that uses it
> (stage 2: per-listener mixing, the protocol, the NOAA SWPC fetch of SFI/Kp/SSN) is described in
> [`server.md`](server.md).
>
> **It is an approximation, not IRI and not VOACAP.** The ionosphere is a cheap parametric model, the loss
> terms follow the structure of ITU-R P.533 with simplified inputs, and several numbers are hand-set. Read
> *Accuracy and known weaknesses* before trusting any number. It aims to get the qualitative band
> behaviour right (what is open, roughly when, roughly how strong); absolute levels are good to perhaps
> ±10 dB on a good day.

The DSP (`hfchan.hpp`, `hfstream.hpp`, …) is **unchanged**. `hfprop.hpp` only computes, for each ordered
station pair, the parameters of an `hfsim::Channel` — which propagation modes exist, how strong, how
delayed, how Doppler-spread — and the receive SNR. The engine then fades, delays, sums and adds noise per
sample exactly as before.

## Quick start

```cpp
#include "hfsim/hfprop.hpp"
#include "hfsim/hfstream.hpp"
using namespace hfsim;

prop::Station a; a.name = "W0AAA"; a.lat = 39.74; a.lon = -104.99;   // dipole at 10 m, 100 W, residential
prop::Station b; b.name = "G0BBB"; b.lat = 51.5; b.lon = -0.1;
b.noise = NoiseFloor::Rural; b.ant = prop::Antenna::yagi(15, 7.0);

prop::Drivers d; d.sfi = 120; d.kp = 2;                           // or set d.foF2_mhz, d.muf3000_mhz, ...
prop::Model m(14300 /* kHz */, d);
prop::Link L = m.link(a, b, utc_seconds(2026, 12, 6, 16, 0));      // a -> b at that UTC instant
// L.modes: every candidate mode with its MUF, losses, gains, SNR, delay, Doppler; L.snr_db; L.verdict()

Channel ch = prop::to_channel(L);   // fs 9600 by default; prop::ChannelOpts to change
Stream ab(ch, /*seed*/ 1);          // then ab.process(in, out, n) as usual
```

`examples/proptable` prints the table (`make table` in `examples/` runs the sanity table below;
`./proptable --from 39.74,-104.99 --to 51.5,-0.1 --khz 14300 --utc "2026-12-06 16:00" --sfi 120` shows one
pair in detail, both directions, with the Channel it produces; run it with a bad option to see the rest).

## Inputs and defaults

| Input | Field | Default | Notes |
|---|---|---|---|
| Centre frequency | `Model(khz, …)` | — | One 3 kHz segment, 1000–30000 kHz; outside throws `std::invalid_argument` |
| Time | `link(a, b, t)` | — | UTC seconds since the epoch; `utc_seconds(y,m,d,h,mi)` helps |
| Solar flux | `Drivers::sfi` | 120 | 10.7 cm flux |
| Sunspot number | `Drivers::ssn` | derived | R12 = √(93918.4 + 1117.3·SFI) − 406.37 (inverse of the ITU-R P.371 relation) |
| Kp | `Drivers::kp` | 2 | |
| Overrides | `foF2_mhz`, `foE_mhz`, `hmF2_km`, `foEs_mhz`, `muf3000_mhz` | off | Each is a single global value replacing the model everywhere |
| M(3000)F2 | `Drivers::m3000` | 3.0 | |
| Sporadic-E field | `es_random`, `es_seed` | on, 1 | Deterministic for a seed |
| Station position | `Station::lat/lon` | — | |
| Man-made noise | `Station::noise` | Residential | ITU-R P.372 category (`Business` = city/industrial, `Residential`, `Rural`, `QuietRural`) |
| Antenna | `Station::ant` | dipole at 10 m | `Antenna::dipole(h)`, `vertical(base)`, `yagi(h, dBi)`, `loop(h)`, `isotropic()` |
| TX power | `Station::tx_w` | 100 W | |
| RX noise figure | `Station::rx_nf_db` | 10 dB | Rarely matters on HF |

A fetched or assimilated ionosphere (ionosonde, MUF maps) plugs in through `prop::IonoSource` — pass one
to `Model`. The interface exists; no fetching implementation does yet (the stage-2 server fetches SFI/Kp/SSN from
NOAA SWPC into `Drivers`, not ionosphere maps).

## The model

### Geometry (`hfgeo.hpp`)
Great-circle distance, bearing, midpoint and destination-along-a-bearing (which walks the short path and
the long path with the same code); the solar position (Cooper's declination, equation of time ignored —
fine for propagation gating, not navigation); centred-dipole geomagnetic latitude (pole 80.65 N 72.68 W,
IGRF-13 2020); civil date ↔ UTC seconds.

### Ionosphere (`ParametricIono`)

| Quantity | Model | Source |
|---|---|---|
| foE | 0.9 [(180 + 1.44 R12) cos χ]^0.25 MHz, floor 0.4 MHz at night | Chapman law as given by Davies, *Ionospheric Radio* (1990) — **published** |
| foF2 | Day/night blend of a noon value and a pre-dawn value, each linear in R12 (capped at 160), with a winter anomaly growing with R12, the day weight following the sun **1 h late**, a crude equatorial-anomaly bump and a poleward fall-off, and a Kp storm reduction (−4 %/Kp step above 3, at ≥ 35° geomagnetic) | **Hand-fitted** to typical mid-latitude ionosonde medians (noon ≈ 5.5 MHz at R12 10, ≈ 10 at R12 150; winter noon > summer noon at high activity; pre-dawn 2.6–5 MHz). No simple published closed form for foF2 is any good, so this is the honest alternative, not IRI |
| hmF2 | 1490 / M(3000)F2 − 176 km (321 km at M = 3) | Shimazaki (1955), as used by ITU-R P.533 — **published** |
| M(3000)F2 | constant 3.0 | the textbook mid-latitude value — **decision** |
| foEs | random patch field: 2°×2° cells × 20-minute slots, probability 0.25 × season × time-of-day × latitude, foEs 4–11 MHz | shape follows the known Es climatology (summer, late morning and evening, mid-latitudes); **the numbers are guesses** |

F1 is not modelled separately (it does not set the MUF on HF paths). Sporadic-E patches also blanket F
rays below their screening frequency.

### Modes

For each ordered pair the model builds every candidate mode:

- **Ground wave** (paths ≤ 1000 km): Norton/Sommerfeld flat-earth attenuation over average land (εr 13,
  σ 0.005 S/m), `A = (2 + 0.3p)/(2 + p + 0.6p²)` (Terman). Vertically polarised: verticals couple at
  +4.8 dBi, horizontal antennas at −20 dBi.
- **n-hop F2** on the short path (minimum hop count and two more) and on the **long path**
  (circumference − d). Hops are equal, reflecting at hmF2 on a spherical Earth; the minimum takeoff angle is
  3° (as in P.533). One hop under 600 km with elevation over 45° is labelled **NVIS**.
- **1E / 2E** (110 km, daytime) and **1Es** (105 km, 500–2300 km) on the short path. E and Es hops may use
  takeoff angles down to 1°, because single-hop Es is routinely seen out to ~2200 km.
- **Chordal** (the design's interpretation of "ducting"; classic tropospheric ducting is a VHF/UHF effect):
  for paths over 7000 km — where ITU-R P.533 itself stops summing hops and switches to an empirical
  method, because hop-by-hop sums are pessimistic there — a mode with **no intermediate ground bounces and
  D-layer absorption only at the two ends**, plus a guessed 3 dB defocusing loss, minus 3 dB when a
  reflection point lies within 10° of the terminator (layer tilt). **Heuristic.**

Per mode:

- **MUF** = the lowest control point (hop midpoint). F2: foF2 × M(d), where M is 1 at vertical incidence,
  exactly M(3000)F2 at 3000 km and linear in the secant of the incidence angle in between and beyond — so
  the M(3000) = 3 decision is honoured and the distance dependence comes from the secant law. E/Es:
  foE (foEs) × sec i at 110 (105) km.
- **E screening:** an F ray below the E-layer MUF for its incidence is turned back by the E layer and the
  mode is marked screened (unusable). Same for an Es patch.
- **Loss** = free-space loss over the ray path + D-layer absorption + above-MUF loss + other:
  - **D-layer absorption** per hop, the George / Laitinen–Haydon form used by CCIR Report 252 and the
    classic predictors: `677.2 I sec φ / ((f + 1.2)^1.98 + 10.2)` dB, `I = (1 + 0.0037 R12)(cos 0.881χ)^1.3`,
    φ the incidence at 100 km, χ averaged over the two points where the ray crosses 100 km. Zero at night.
    The coefficients are quoted from memory of that literature; the magnitudes agree with P.533's own
    absorption term to within a few dB on the cases checked.
  - **Above-MUF:** `500 (f/MUF − 1)²` dB, capped at 55 dB ("weak scatter") up to 2 × MUF; nothing beyond.
    P.533 uses a softer 130 (…)² because a monthly median must absorb the day-to-day MUF spread; this is
    one day, and the design decision is "above the MUF, at most weak scatter". **Decision.**
  - **Other:** 8.72 dB excess loss (P.533's Lz) + 2 dB per intermediate ground reflection + a high-latitude
    term (0 → 5 dB as the most poleward reflection point goes 45° → 65° geomagnetic, in the spirit of
    P.533's Lh but **not its table**) + auroral absorption 1.5 (Kp − 2) dB per reflection point inside the
    oval (equatorward edge 67 − 2Kp° geomagnetic, rule of thumb) − 3 dB grey-line focusing (below).
- **Grey line:** D absorption collapsing at the terminator falls out of the χ dependence. In addition,
  when **both** ends are within 6° of the terminator and f < 10 MHz, the mode is flagged `greyline` and
  gets 3 dB of tilt focusing. **Heuristic.**
- **Antennas** at the mode's takeoff/arrival angle and the bearing each end uses (long path: the reverse
  bearing) — see below.
- **Delay:** ray path / c (group retardation ignored). **Doppler spread:** 0.1 Hz NVIS/E, 0.1 + 0.1·hops
  Hz for F2, 0.3 Es, 0.5 chordal; ×2 when the middle reflection point is dark, ×1.5 within 10 % of the MUF,
  0.3 + 0.5(Kp − 1) Hz inside the auroral oval, ≥ 2 Hz for post-sunset equatorial spread-F — values from the
  CCIR 520 quiet/moderate/disturbed range, **assigned by hand**. **Doppler shift:** ~3 Hz per unit change
  of cos χ per hour at the reflection points in twilight, per hop, scaled with f (≈ +0.8 Hz on a dawn
  10 MHz hop; positive at sunrise). **Heuristic.**

### Antennas (closed forms over average ground, not NEC)

All use the Fresnel reflection coefficients of average ground (εr 13, σ 0.005 S/m), direct + reflected
ray, and ignore mutual-impedance changes with height (~1 dB).

| Type | Form |
|---|---|
| Dipole | 2.15 dBi × (1 − cos²e sin²φ) × \|1 + Rh e^(−j2kh sin e)\|²; azimuth-averaged (1 − cos²e/2) unless `azimuth_deg` (wire axis) is set |
| Vertical | ground-mounted (base < λ/10): 5.15 dBi × cos²e × \|1 + Rv\|²/4, −2 dB efficiency; elevated: 2.15 dBi × cos²e × \|1 + Rv e^(…)\|² at base + λ/4 |
| Yagi | free-space gain G with a cos^n power pattern in azimuth and elevation (n from the beamwidth implied by G), floored at −F/B, × the horizontal ground factor; pointed at the far station unless `azimuth_deg` is set |
| Loop | small vertical loop, 1.76 dBi, half vertical (cos²e, Rv) and half horizontal (omni, Rh), −3 dB efficiency — crude |
| Isotropic | 0 dBi |

A low horizontal dipole is a high-angle (NVIS) antenna with a null at the horizon; a ground-mounted
vertical nulls the horizon over real ground and peaks around 25–30°. Those pattern differences gate
modes (a low dipole favours more, higher-angle hops on DX) as the design asked.

### Noise at the receiver (ITU-R P.372, approximated)

Powers added: man-made Fam = c − d log f for the station's category (the P.372 lines already in
`hfnoise.hpp`); atmospheric `Fa = 55 + 20·night + 5·summer + lat − 35 log f` (lat: +10 dB toward the
tropics, −10 toward the poles) — **a crude stand-in for P.372's world maps**, right in shape only;
galactic 52 − 23 log f, only when f exceeds the local foF2; the receiver noise figure. Referred to kT₀B in
3 kHz (−139.2 dBm). Antenna efficiency is applied to the signal only (with an external-noise-limited
receiver it would scale the noise too; this slightly penalises lossy antennas).

### Link → `hfsim::Channel`

`prop::to_channel(link, opts)`:

- `snr_db` = the summed power of all usable modes over the receiver's noise, clamped to [−40, +60] dB.
  A closed link still passes audio — it is just buried in noise ("let SNR tell the story").
- `prop.paths`: one engine tap per mode for the strongest sky mode and any within 15 dB of it, up to 4,
  delays relative to the earliest, `doppler_hz` = the mode's Doppler spread. A lone mode gets a second tap
  0.1 ms × hops later (the O/X magneto-ionic split), so it fades frequency-selectively.
- **The engine's `Path` has no amplitude** (every tap is unit-mean-power Rayleigh, taps power-normalised
  together), so weaker kept modes are **over-weighted** (equal power). Mode powers can only show up as
  the link SNR and as which modes get taps. A per-path gain field would be a small, default-preserving DSP
  change; it was not made because stage 1 must leave the DSP unchanged.
- A link whose ground wave is ≥ 6 dB stronger than every sky mode gets **no taps**: the engine then
  passes the signal unfaded, which is what a steady ground wave is. A mixed ground + sky path (Rician)
  cannot be expressed without a DSP change; the ground wave is then only in the SNR.
- `prop.doppler_shift_hz` from the strongest sky mode. Impulsive QRN: `eps 0.02, gamma 300` when
  atmospheric noise dominates, `0.01, 100` for a man-made floor over 45 dB, none otherwise.
- **Not set:** `noise_ref_power` and interference. The streaming engine sets the noise against each
  block's own signal power unless `noise_ref_power` is given. The stage-2 server strips the noise from
  the pair channel and generates it once per listener instead, anchored by `noise_ref_power`, with the
  listener's site interference (see [`server.md`](server.md)).

### Clock and cache

`SimClock` maps real elapsed time to simulated UTC: locked to real time by default, `compression` > 1 runs
the ionosphere faster (audio is always real time). `PairCache` recomputes an ordered pair's `Link` when
simulated time has moved 60 s (the terminator moves ~0.25° per minute); `invalidate()` after a re-tune or
new drivers. A link costs about 50 µs (measured on the dev desktop, mixed long/short pairs, -O2), so even
100 stations (9900 ordered pairs) recompute in ~0.5 s of one core per simulated minute — not a constraint
next to the per-sample DSP. With heavy time compression (e.g. 60×) that becomes ~0.5 s per real second at
100 stations; spread the recomputation over the interval rather than doing it in one burst.

## Sanity check against common experience (2026-12-06)

`examples/proptable` with no arguments: Denver (39.74 N, 104.99 W) to a station 150 km north, Seattle
(1670 km) and London (7550 km); 100 W, dipoles at 10 m, residential noise at both ends; Kp 2. Cell = link
SNR in 3 kHz and the strongest mode (−99 = no mode at all). "Open" ≥ +3 dB, "marginal" −20…+3 (FT8/CW
territory), "closed" below.

```

=== SFI 70 (R12 9), Kp 2, 2026-12-06 19:00Z (Denver noon, London dark)
path                3600           7100          14300          21300          28400
150km-N         +23 NVIS        +6 NVIS         -60 GW         -62 GW         -64 GW
Seattle           -69 2E         +7 2F2        +14 1F2        -28 1F2          -99 -
London             -99 -          -99 -          -99 -          -99 -          -99 -

=== SFI 70 (R12 9), Kp 2, 2026-12-06 15:30Z (Denver morning, London afternoon)
path                3600           7100          14300          21300          28400
150km-N         +26 NVIS       -20 NVIS         -60 GW         -62 GW         -64 GW
Seattle           -3 2F2         -7 1F2          -99 -          -99 -          -99 -
London             -99 -        -38 5F2    -52 chordal    -52 chordal          -99 -

=== SFI 70 (R12 9), Kp 2, 2026-12-06 07:00Z (Denver midnight)
path                3600           7100          14300          21300          28400
150km-N         -24 NVIS         -55 GW         -60 GW         -63 GW         -64 GW
Seattle           +8 2F2        -35 2F2          -99 -          -99 -          -99 -
London           -21 5F2    -23 chordal          -99 -          -99 -          -99 -

=== SFI 70 (R12 9), Kp 2, 2026-06-21 19:00Z (Denver summer noon)
path                3600           7100          14300          21300          28400
150km-N           +13 1E       -20 NVIS         -60 GW         -62 GW         -64 GW
Seattle           -99 1E         -9 2F2         -0 1F2        -29 1F2          -99 -
London             -99 -          -99 -    -15 chordal    -56 chordal    -51 chordal

=== SFI 150 (R12 105), Kp 2, 2026-12-06 19:00Z (Denver noon, London dark)
path                3600           7100          14300          21300          28400
150km-N           +21 1E       +32 NVIS       -38 NVIS         -62 GW         -64 GW
Seattle           -88 1E         +3 2F2        +22 2F2        +26 1F2         -5 1F2
London             -99 -          -99 -    -49 chordal    -52 chordal          -99 -

=== SFI 150 (R12 105), Kp 2, 2026-12-06 15:30Z (Denver morning, London afternoon)
path                3600           7100          14300          21300          28400
150km-N         +24 NVIS       +25 NVIS         -60 GW         -62 GW         -64 GW
Seattle           -9 3F2         +7 1F2        -33 1F2 -80 chordal LP          -99 -
London             -99 -        -47 5F2     -5 chordal     -6 chordal    -45 chordal

=== SFI 150 (R12 105), Kp 2, 2026-12-06 07:00Z (Denver midnight)
path                3600           7100          14300          21300          28400
150km-N         +31 NVIS       -17 NVIS         -60 GW         -63 GW         -64 GW
Seattle          +11 3F2        +12 1F2        -32 1F2 -75 chordal LP          -99 -
London           -21 5F2         -9 5F2 -50 chordal LP    -52 chordal          -99 -

=== SFI 150 (R12 105), Kp 2, 2026-06-21 19:00Z (Denver summer noon)
path                3600           7100          14300          21300          28400
150km-N            +2 1E       +26 NVIS       -40 NVIS         -62 GW         -64 GW
Seattle           -99 1E        -19 2F2        +13 1F2         +1 1F2        -29 1F2
London             -99 -          -99 -        -33 5F2     -5 chordal    -51 chordal

cell = link SNR in 3 kHz (dB; -99 = nothing) and the strongest mode. 100 W, dipoles at 10 m, residential noise both ends.
ionosphere at Denver (19:00Z / 07:00Z Dec): SFI 70 foF2 5.6/2.3 foE 2.8/0.4 MHz  SFI 150 foF2 9.8/3.9 foE 3.2/0.4 MHz
```

What agrees with experience:

- **40 m NVIS at 150 km works by day** at moderate/high flux (+25…+32 dB) and fades at solar minimum or in
  summer, when foF2 drops below ~7 MHz (+6, −20, −20) — the reason NVIS operators move to 60/80 m then.
- **80 m NVIS works by day** (+13…+26, partly via the E layer at noon) and **at night at high flux**
  (+31), but **goes long on a solar-minimum winter night** (−24: foF2 2.3 MHz). 40 m at 150 km goes long
  every night (skip zone).
- **20 m and up at 150 km is in the skip zone** (−38…−64; what is left is ground wave between dipoles).
- **10 m is closed at night** on every path, and closed nearly everywhere at SFI 70.
- **20 m Denver–Seattle is open at midday** (+14/+22) and closes at night; 80 m to Seattle is absorbed by
  day (−69/−88) and open at night (+8/+11).
- **20 m Denver–London** opens in the Denver morning / London afternoon window at moderate–high flux and
  is closed when London is dark. With the defaults (low dipoles, residential noise) it is **marginal**:
  at SFI 120 in December −9/−5/−7 dB at 15/16/17Z; with 7 dBi Yagis at 15 m and a rural receiver,
  about +18/+21/+20 dB (measured before the example location moved 27 km, 2026-12-06). Experience says 20 m Europe from Colorado on a good winter morning is easy with a
  beam and hard-to-FT8-only with a low dipole in suburban noise, so this is plausible, if on the
  pessimistic side.
- **15 m Denver–London at SFI 150** in the window: −6 (marginal); 15 m to Seattle in summer and winter at
  SFI 150: open.
- **40 m Denver–London is a night band** (−9 at SFI 150, −23 at SFI 70, −99 at Denver noon).

What looks off or is uncertain:

- **Long DX is probably pessimistic** by perhaps 5–10 dB with the defaults; the hop-by-hop D-layer
  absorption at low takeoff angles (≈ 5–9 dB per hop on 20 m by day) dominates, and the chordal mode is
  only a heuristic stand-in for P.533's empirical > 7000 km method.
- **10 m F2 at SFI 150 in winter** (Seattle −5 dB at noon) is likely pessimistic: the hand-fitted foF2 at
  Denver (9.8 MHz noon) is probably 1–2 MHz low for SFI 150 in December, and the steep above-MUF curve
  turns a slightly low MUF into a closed band.
- **Seattle 80 m at 15:30Z SFI 70 (−3) vs 07Z (+8)**: plausible, but the dawn transition depends on the
  1-hour F2 lag guess.
- The **summer-noon 80 m 150 km "1E" mode** is real physics (foE ≈ 3.5 MHz at noon in June) but how
  strong it is depends on the guessed E-layer behaviour near its critical frequency.

## Accuracy and known weaknesses

- **foF2 is hand-fitted**, not IRI or CCIR maps. Low-latitude and high-latitude behaviour is crude; the
  equatorial anomaly is a bump, not a structure; there is no longitude/magnetic-declination dependence and
  no day-to-day variability.
- **M(3000)F2 and hmF2 are constant** (3.0, 321 km): the real layer is lower by day and higher at night.
- **Atmospheric noise** is a shape, not P.372's maps.
- **Sporadic-E** probabilities and intensities are guesses with the right climatological shape.
- **Chordal, grey-line focusing, Doppler spread and shift values** are heuristics.
- **Ground wave** is flat-earth (optimistic past ~100 km at upper HF; no diffraction term), average land
  only (no sea paths).
- **Antennas** are closed forms over one average ground; no NEC, no feedline, no mutual impedance.
- **Mode powers are not individually expressible** in the unchanged DSP (see *Link → Channel*).
- **One frequency, one instant:** no fade-statistics ensemble, no day-to-day MUF variability (the
  above-MUF curve is deliberately steep for that reason).
- The README's **accuracy gate** applies here too: none of this has been validated against measurements.
  The obvious checks are VOACAP/P.533 runs on the same paths, RBN/PSKReporter statistics (in another
  project here), and WSPR spot SNRs.
