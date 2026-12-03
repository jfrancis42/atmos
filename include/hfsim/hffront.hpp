// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim receiver front-end imperfections — the modem never sees a clean band-limited signal. Self-contained
// (std-only), part of the future standalone realistic-HF-sim project. Applies, in place, to a real waveform:
//   * SSB filter shape + group delay (cascaded RBJ biquads at the passband edges);
//   * AGC dynamics (envelope-following gain; pumps on strong signals/impulses -> transient desense);
//   * clipping / overload (hard limit, e.g. strong adjacent signal or loud QRN drives the ADC/AF stage);
//   * front-end intermod (cubic nonlinearity -> IMD products from strong in-band signals).
// These are approximations for design stress-testing, not a specific radio's measured response.
#pragma once
#include <cmath>
#include <vector>

namespace hfsim {

struct Biquad {
	double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
	double z1 = 0, z2 = 0;
	static Biquad lpf(double f0, double fs, double Q = 0.707) { return design(f0, fs, Q, true); }
	static Biquad hpf(double f0, double fs, double Q = 0.707) { return design(f0, fs, Q, false); }
	static Biquad design(double f0, double fs, double Q, bool low) {
		double w0 = 2 * M_PI * f0 / fs, c = std::cos(w0), s = std::sin(w0), al = s / (2 * Q);
		double a0 = 1 + al; Biquad q;
		if (low) { q.b0 = (1 - c) / 2 / a0; q.b1 = (1 - c) / a0; q.b2 = q.b0; }
		else     { q.b0 = (1 + c) / 2 / a0; q.b1 = -(1 + c) / a0; q.b2 = q.b0; }
		q.a1 = -2 * c / a0; q.a2 = (1 - al) / a0; return q;
	}
	double step(double x) { double y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
};

// SSB passband filter = highpass at f_lo cascaded with lowpass at f_hi (realistic edges + group delay).
struct SsbFilter {
	double f_lo = 300, f_hi = 2700, fs = 9600, Q = 0.8;
	void apply(std::vector<float> &x) const {
		Biquad hp = Biquad::hpf(f_lo, fs, Q), lp = Biquad::lpf(f_hi, fs, Q);
		Biquad hp2 = hp, lp2 = lp;    // 4th-order (steeper edges + more group delay)
		for (auto &v : x) { double y = lp2.step(lp.step(hp2.step(hp.step(double(v))))); v = float(y); }
	}
};

// AGC: gain follows 1/envelope toward a target; fast attack, slow decay (pumps on impulses -> desense).
struct Agc {
	double target = 1.0, attack = 0.2, decay = 0.002;
	void apply(std::vector<float> &x) const {
		double env = 1e-6, g = 1.0;
		for (auto &v : x) {
			double a = std::fabs(double(v));
			env += (a > env ? attack : decay) * (a - env);
			g = target / (env + 1e-9);
			v = float(double(v) * g);
		}
	}
};

// Hard clip / overload (ADC or AF-stage saturation from a strong signal or loud QRN).
inline void clip(std::vector<float> &x, double lim) { for (auto &v : x) v = float(v > lim ? lim : (v < -lim ? -lim : v)); }

// Front-end cubic nonlinearity -> intermod products. k in ~[0, 0.2]; 0 = linear.
inline void intermod(std::vector<float> &x, double k) { for (auto &v : x) { double u = double(v); v = float(u - k * u * u * u); } }

}  // namespace hfsim
