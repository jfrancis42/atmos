// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim propagation & fading — the ionospheric dynamics of a real HF path. Self-contained (std-only,
// bundles its own FFT for the analytic signal), part of the future standalone realistic-HF-sim project.
// Applies, to a REAL passband waveform in place:
//   * multipath: N independent Rayleigh paths, each its own delay + Doppler SPREAD (Watterson), incl.
//     flutter (just a high Doppler spread) and NVIS (short delays, modest spread) as parameter presets;
//   * bulk + time-varying Doppler SHIFT (dawn/dusk, TIDs) — a moving ionosphere shifts the whole signal;
//   * polarization / Faraday fading — slow rotation -> deep slow amplitude fades on one polarization;
//   * deep-fade EVENTS — SID/Dellinger blackouts and deep nulls scheduled over time;
//   * scatter echoes — a Doppler-shifted delayed tap (aircraft/meteor).
// Accuracy: Watterson is the standard mid-latitude narrowband model; the extras are practical
// approximations. Validate against recorded real paths before the standalone project claims realism.
#pragma once
#include <array>
#include <cmath>
#include <complex>
#include <random>
#include <vector>

namespace hfsim {
using cd = std::complex<double>;

// --- compact iterative radix-2 FFT (self-contained) ---
inline void fft(std::vector<cd> &a, bool inv) {
	const size_t n = a.size();
	for (size_t i = 1, j = 0; i < n; i++) { size_t bit = n >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit; if (i < j) std::swap(a[i], a[j]); }
	for (size_t len = 2; len <= n; len <<= 1) {
		double ang = 2 * M_PI / double(len) * (inv ? 1 : -1); cd wl(std::cos(ang), std::sin(ang));
		for (size_t i = 0; i < n; i += len) { cd w(1); for (size_t k = 0; k < len / 2; k++) { cd u = a[i + k], v = a[i + k + len / 2] * w; a[i + k] = u + v; a[i + k + len / 2] = u - v; w *= wl; } }
	}
	if (inv) for (auto &v : a) v /= double(n);
}
inline std::vector<cd> analytic(const std::vector<float> &x) {
	size_t n = 1; while (n < x.size()) n <<= 1;
	std::vector<cd> a(n, cd(0, 0)); for (size_t i = 0; i < x.size(); i++) a[i] = x[i];
	fft(a, false); for (size_t k = n / 2 + 1; k < n; k++) a[k] = 0; for (size_t k = 1; k < n / 2; k++) a[k] *= 2.0;
	fft(a, true); a.resize(x.size()); return a;
}

// --- a slowly-varying complex Gaussian gain (one Rayleigh path), sum-of-sinusoids, unit mean power ---
struct Fader {
	double f[16], ph[16], q[16]; int M;
	Fader(std::mt19937_64 &r, double fd, int sinusoids = 16) : M(sinusoids) {
		std::uniform_real_distribution<double> u(0, 1);
		for (int i = 0; i < M; i++) { f[i] = fd * std::cos(2 * M_PI * u(r)); ph[i] = 2 * M_PI * u(r); q[i] = 2 * M_PI * u(r); }
	}
	cd at(double t) const { cd s = 0; for (int i = 0; i < M; i++) s += cd(std::cos(2 * M_PI * f[i] * t + ph[i]), std::sin(2 * M_PI * f[i] * t + q[i])); return s / std::sqrt(double(M)); }
};

struct Path { long delay = 0; double doppler_hz = 0; };     // delay in samples at fs

struct Propagation {
	double fs = 9600;
	std::vector<Path> paths;                 // multipath (Watterson); flutter = high doppler_hz; NVIS = short delays
	double doppler_shift_hz = 0;             // bulk frequency shift
	double doppler_drift_hz_s = 0;           // linear drift of the shift (dawn/dusk)
	double tid_depth_hz = 0, tid_period_s = 0; // slow sinusoidal shift modulation (TIDs)
	double faraday_rate_hz = 0;              // polarization rotation rate -> |cos| amplitude fade
	double scatter_delay = 0, scatter_doppler_hz = 0, scatter_amp = 0; // one moving-reflector echo
	// deep-fade events: (start_s, duration_s, depth_dB)
	std::vector<std::array<double, 3>> fade_events;

	// presets
	static std::vector<Path> good(double fs)     { long d = std::lround(0.0005 * fs); return {{0, 0.1}, {d, 0.1}}; }
	static std::vector<Path> moderate(double fs) { long d = std::lround(0.001 * fs);  return {{0, 0.5}, {d, 0.5}}; }
	static std::vector<Path> poor(double fs)     { long d = std::lround(0.002 * fs);  return {{0, 1.0}, {d, 1.0}}; }
	static std::vector<Path> flutter(double fs)  { long d = std::lround(0.001 * fs);  return {{0, 5.0}, {d, 5.0}}; } // auroral/TEP
	static std::vector<Path> nvis(double fs)     { long d = std::lround(0.003 * fs);  return {{0, 0.3}, {d, 0.3}}; } // high-angle, longer delay

	void apply(std::vector<float> &x, std::mt19937_64 &r) const {
		const auto z = analytic(x);
		std::vector<Fader> fad; for (auto &p : paths) fad.emplace_back(r, p.doppler_hz);
		for (size_t i = 0; i < x.size(); i++) {
			const double t = double(i) / fs;
			cd v = 0;
			if (paths.empty()) v = z[i];
			else {
				for (size_t k = 0; k < paths.size(); k++) { long d = paths[k].delay; if (long(i) >= d) v += fad[k].at(t) * z[size_t(long(i) - d)]; }
				v *= 1.0 / std::sqrt(double(paths.size()));   // power-conserving multipath (see hfstream.hpp)
			}
			// scatter echo (moving reflector): delayed + its own Doppler
			if (scatter_amp > 0) { long d = std::lround(scatter_delay * fs); if (long(i) >= d) v += scatter_amp * std::polar(1.0, 2 * M_PI * scatter_doppler_hz * t) * z[size_t(long(i) - d)]; }
			// bulk + drifting + TID-modulated Doppler shift
			double fsh = doppler_shift_hz + doppler_drift_hz_s * t + (tid_period_s > 0 ? tid_depth_hz * std::sin(2 * M_PI * t / tid_period_s) : 0.0);
			if (fsh != 0) v *= std::polar(1.0, 2 * M_PI * fsh * t);
			// polarization / Faraday fade: |cos(rotation)| (never fully zero -> floor)
			if (faraday_rate_hz > 0) v *= (0.1 + 0.9 * std::fabs(std::cos(2 * M_PI * faraday_rate_hz * t)));
			// scheduled deep-fade events
			for (auto &e : fade_events) if (t >= e[0] && t < e[0] + e[1]) v *= std::pow(10.0, -e[2] / 20.0);
			x[i] = float(v.real());
		}
	}
};

}  // namespace hfsim
