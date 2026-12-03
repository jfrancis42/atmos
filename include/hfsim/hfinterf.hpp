// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim interference models — the structured (non-random) part of real HF degradation: man-made periodic
// noise and in-band carriers/QRM. Part of the future standalone realistic-HF-sim project (self-contained,
// std-only, `hfsim` namespace). Real HF, especially at modern QTHs, is dominated as much by man-made
// INTERFERENCE (solar inverters, switching supplies, PLC combs, tuner-uppers, data QRM, OTH radar) as by
// atmospheric noise — and unlike Gaussian noise it is structured, so receivers fight it with NOTCHES /
// tone excision (PACTOR-4 ships 6 auto-notches for exactly this). This module generates it so a modem can
// be designed and verified against it.  All generators ADD to a real-valued waveform at sample rate fs.
#pragma once
#include <cmath>
#include <vector>

namespace hfsim {

// A steady CW carrier (tuner-upper, idling data carrier, het): a pure tone in the passband. Narrowband
// interference — in a multicarrier modem it corrupts the tone(s) it overlaps; a per-carrier SNR estimate
// should detect it and the decoder excise/down-weight those tones (hypothesis to test).
struct CwCarrier {
	double hz = 1000.0;   // tone frequency (audio passband, e.g. 500..2500)
	double amp = 0.2;     // amplitude (same units as the signal samples)
	double phase = 0;
	void add(std::vector<float> &x, double fs) const {
		for (size_t i = 0; i < x.size(); i++) x[i] += float(amp * std::cos(2 * M_PI * hz * double(i) / fs + phase));
	}
};

// Powerline / PLC comb: discrete lines at multiples of a base spacing (e.g. mains-harmonic buzz, PLC
// tones), amplitude rolling off with harmonic number. The structured analogue of broadband man-made noise.
struct PowerlineComb {
	double base_hz = 120.0;   // line spacing in the passband (e.g. 2x mains, or a PLC tone grid)
	double f_lo = 300.0, f_hi = 2700.0;
	double amp = 0.3;         // amplitude of the strongest line
	double rolloff = 0.85;    // per-line amplitude decay
	void add(std::vector<float> &x, double fs) const {
		double a = amp;
		for (double f = base_hz; f <= f_hi; f += base_hz, a *= rolloff) {
			if (f < f_lo) continue;
			for (size_t i = 0; i < x.size(); i++) x[i] += float(a * std::cos(2 * M_PI * f * double(i) / fs));
		}
	}
};

// Sweeping carrier (OTH radar / ionosonde / chirp sounder): a tone whose frequency ramps across the band,
// repeatedly. Sweeps through each data tone briefly — tests transient excision / interleave robustness.
struct SweepingCarrier {
	double f0 = 300.0, f1 = 2700.0;   // sweep range
	double sweep_hz_per_s = 5000.0;   // sweep rate
	double amp = 0.5;
	void add(std::vector<float> &x, double fs) const {
		double f = f0, ph = 0.0;
		for (size_t i = 0; i < x.size(); i++) {
			ph += 2 * M_PI * f / fs;
			x[i] += float(amp * std::cos(ph));
			f += sweep_hz_per_s / fs;
			if (f > f1) f = f0;
		}
	}
};

// ITU-R P.372-style noise FLOOR scaling is a LEVEL model (sets background sigma vs frequency/time/location)
// rather than a waveform generator — apply it by choosing the AWGN/impulse background sigma per scenario.
// (Future: a small P.372 table -> background power, so scenarios pick a realistic floor per band/hour.)

}  // namespace hfsim
