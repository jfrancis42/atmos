# RX front-end imperfections (`hffront.hpp`)

The modem never sees a clean band-limited signal: it sees what the receiver's analog/ADC chain did to it
first. This module applies, in place to a real waveform, the four dominant front-end effects. They are
generic stress models for design hardening, **not** any specific radio's measured response.

In `Channel`, these run **last** (after propagation, interference and noise), in the order intermod →
clip → SSB filter → AGC.

---

## `SsbFilter` — SSB passband filter + group delay

A highpass at `f_lo` cascaded with a lowpass at `f_hi`, each a 2nd-order RBJ biquad run twice (4th-order
total) for steeper edges and realistic group delay.

| Field | Meaning | Typical range | Default |
|-------|---------|---------------|---------|
| `f_lo` | Low passband edge (highpass corner) | `200 … 400` Hz | `300` |
| `f_hi` | High passband edge (lowpass corner) | `2400 … 3000` Hz | `2700` |
| `fs` | Sample rate | — | `9600` |
| `Q` | Biquad Q (edge sharpness / ripple) | `0.6 … 1.0` | `0.8` |

Enable with `Channel::use_ssb = true`. Models a typical 300–2700 Hz SSB filter: it rolls off out-of-band
energy and, importantly, imposes **group delay** near the edges that a modem's equalizer must handle.

---

## `Agc` — automatic gain control

Gain follows `1/envelope` toward a target, with fast attack and slow decay — so it **pumps** on strong
signals and impulses, momentarily desensitizing the receiver.

| Field | Meaning | Typical range | Default |
|-------|---------|---------------|---------|
| `target` | Target output envelope | `0.5 … 1.0` | `1.0` |
| `attack` | Envelope attack coefficient (rise) | `0.1 … 0.5` | `0.2` |
| `decay` | Envelope decay coefficient (fall) | `0.0005 … 0.01` | `0.002` |

Enable with `Channel::use_agc = true`. A larger `attack`/`decay` gap = more pumping. This is where
impulsive QRN hurts twice: the impulse itself *and* the AGC dip it causes afterward.

---

## `clip` — hard clipping / overload

`void clip(std::vector<float> &x, double lim)` — hard-limits to `±lim`. Models ADC or AF-stage saturation
from a strong adjacent signal or loud QRN.

In `Channel`: `clip_lim` (`0` ⇒ no clipping). Typical `3 … 10` depending on your signal amplitude; set it
a few × your signal RMS to model a front end that overloads only on peaks.

---

## `intermod` — front-end cubic nonlinearity

`void intermod(std::vector<float> &x, double k)` — applies `y = u − k·u³`, generating IMD products from
strong in-band signals.

In `Channel`: `intermod_k` (`0` ⇒ linear). Typical `0 … 0.2`. **Caution:** a cubic grows fast — on a
signal whose amplitude is already large (heavy noise + high `floor_ratio`), `u³` can explode. Pair a
non-zero `intermod_k` with a `clip_lim` (as the `noisy_urban` preset does) so the overload clips rather
than running away, which is also what a real front end does.

---

**Accuracy limits:** the filter is a generic biquad cascade (not a measured crystal/mechanical filter
shape), the AGC is a single-loop envelope follower (real AGCs have multiple time constants and hang), and
intermod is a memoryless cubic (real IMD has order-dependent, frequency-dependent behavior). These
reproduce the *mechanisms* (group delay, pumping, clipping, IMD) for design stress-testing, not a specific
receiver's transfer function.
