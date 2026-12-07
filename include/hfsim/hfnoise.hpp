// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim::ImpulsiveNoise — realistic HF noise generator (impulsive / atmospheric), seed of a future
// standalone open-source "realistic HF channel simulator" project. Self-contained: std-only, no external
// or Signum dependencies, its own `hfsim` namespace, so it lifts cleanly into its own repo.
//
// Model: real HF noise is dominated by impulsive atmospheric (lightning QRN) and man-made impulse noise,
// which is heavy-tailed, NOT Gaussian. A Gaussian AWGN model is far too kind. This provides:
//   * a tractable 2-component Gaussian-mixture model (a practical Middleton-Class-A approximation), and
//   * the exact Middleton Class A envelope form as reference (future: full multi-term mixture).
// A receiver that assumes Gaussian noise (e.g. LLR = 2y/sigma^2) is severely hurt by impulses; impulse
// blanking/clipping of outliers before soft-decision decoding recovers most of the loss (demonstrated in
// Signum's impulse_test.cpp). This generator is the tool for designing and verifying that robustness.
//
// Accuracy note: the Gaussian-mixture form is an approximation. Before the standalone project claims
// usefulness, validate the statistics (amplitude PDF, APD) against recorded real off-air HF noise.
#pragma once
#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

namespace hfsim {

// Two-component Gaussian mixture: each sample is background N(0, sigma_bg^2) with prob (1-eps), or
// impulsive N(0, sigma_bg^2 * (1 + gamma)) with prob eps.  gamma = impulse/background power ratio.
//   eps   ~ 0.005..0.1   (fraction of samples hit by an impulse)
//   gamma ~ 100..1000+    (+20..+30 dB impulse power over background)
// eps=0 reduces to pure AWGN. Real QRN is bursty (impulses cluster): CrashNoise below models that.
struct ImpulsiveNoise {
	double eps = 0.02;      // impulse probability per sample
	double gamma = 100.0;   // impulse power / background power

	ImpulsiveNoise() = default;
	ImpulsiveNoise(double eps_, double gamma_) : eps(eps_), gamma(gamma_) {}

	// One real noise sample at the given background standard deviation.
	template <class RNG>
	double sample(double sigma_bg, RNG &rng) const
	{
		std::uniform_real_distribution<double> u(0.0, 1.0);
		std::normal_distribution<double> g(0.0, 1.0);
		const double var = sigma_bg * sigma_bg * (u(rng) < eps ? (1.0 + gamma) : 1.0);
		return std::sqrt(var) * g(rng);
	}

	// Add noise in place to a real-valued buffer at background sigma.
	template <class RNG>
	void add(std::vector<float> &x, double sigma_bg, RNG &rng) const
	{
		for (auto &v : x) v += float(sample(sigma_bg, rng));
	}

	// Average noise power of the mixture (for bookkeeping): sigma_bg^2 * (1 + eps*gamma).
	double mean_power(double sigma_bg) const { return sigma_bg * sigma_bg * (1.0 + eps * gamma); }
};

// CrashNoise: atmospheric static as discrete EVENTS (2026-12-07), alongside the i.i.d. ImpulsiveNoise above.
// Real QRN is not independent per sample: it arrives as crashes, a few milliseconds of crackle each, and
// the crashes cluster: a lightning flash is several return strokes ~60 ms apart (plus the leader and
// in-cloud pulses around them), so a receiver hears bursts of 1-10 crashes within a few hundred ms, then
// quiet. ImpulsiveNoise at eps=0.08 puts 770 independent impulses a second at 9.6 kHz, which a 3 kHz
// receiver filter smears back towards Gaussian noise; this model keeps the time structure that blankers,
// interleavers and per-symbol noise estimators actually face.
//
// Model (a Neyman-Scott cluster process; the textbook form of lightning statistics):
//   * flashes arrive as a Poisson process at `flash_rate` per second;
//   * each flash has K >= 1 crashes, K geometric with mean `strokes_mean` (negative cloud-to-ground
//     flashes: mean 3-5 strokes, ~20 % single-stroke);
//   * crashes within a flash are separated by log-normal gaps, median `stroke_gap_ms` (geometric mean of
//     interstroke intervals ~60 ms, Rakov & Uman, "Lightning: Physics and Effects", 2003, ch. 4);
//   * each crash is band-unlimited Gaussian noise under an envelope: a linear rise over `rise_ms`, then an
//     exponential decay with a log-normal time constant (median `decay_ms`, ln-sd `decay_sd`). The
//     receiver's own filter makes it the band-limited damped transient you hear;
//   * crash peak power over the background floor power is log-normal in dB (median `peak_db`, sd
//     `peak_sd_db`, capped at `peak_max_db`), the first crash of a flash the strongest, the later ones
//     `subsequent_db` lower (subsequent return strokes carry 1/2-1/3 of the first's current).
// Several CrashNoise components can run at once (e.g. a nearby storm plus the weak, frequent sferics of
// distant ones). Parameters for storms come from the literature, not from recordings (none of the
// recordings so far contain storm static: see docs/noise.md, "Crash model").
struct CrashNoise {
	double flash_rate = 0.0;     // flashes per second; 0 => off
	double strokes_mean = 1.0;   // mean crashes per flash (geometric, >= 1)
	double stroke_gap_ms = 60.0; // median gap between crashes in a flash (log-normal, ln-sd 0.6)
	double peak_db = 20.0;       // median crash peak power / floor power, dB
	double peak_sd_db = 6.0;     // its spread, dB
	double peak_max_db = 50.0;   // cap
	double subsequent_db = -6.0; // later crashes in a flash, relative to the first
	double decay_ms = 3.0;       // median envelope (amplitude) decay time constant
	double decay_sd = 0.6;       // ln-sd of the decay time constant
	double rise_ms = 0.2;        // envelope rise time

	CrashNoise() = default;
	CrashNoise(double rate, double strokes, double peak, double peak_sd, double decay)
	    : flash_rate(rate), strokes_mean(strokes), peak_db(peak), peak_sd_db(peak_sd), decay_ms(decay) {}
	bool on() const { return flash_rate > 0; }
	// mean crash power over the floor power (bookkeeping; ignores the cap)
	double mean_power_ratio() const {
		if (!on()) return 0;
		const double s = peak_sd_db * std::log(10.0) / 10.0;                      // ln-sd of peak power
		const double ep = std::pow(10.0, peak_db / 10.0) * std::exp(0.5 * s * s);   // E[peak power]
		const double sub = std::pow(10.0, subsequent_db / 10.0);
		const double per_flash = 1.0 + (strokes_mean - 1.0) * sub;
		const double tau = decay_ms * 1e-3 * std::exp(0.5 * decay_sd * decay_sd);    // E[tau], log-normal
		const double energy = rise_ms * 1e-3 / 3.0 + tau / 2.0;                     // integral of env^2 (seconds)
		return flash_rate * per_flash * ep * energy;
	}
};

// The running state of one CrashNoise component, sample by sample (continuous across calls). It owns its
// own RNG, so turning crashes on or off never changes the floor's random draws: a run with crashes is the
// same floor noise as the run without, plus the crashes.
struct CrashGen {
	CrashNoise p;
	double fs = 9600;
	std::mt19937_64 rng;
	long n = 0;                  // samples generated so far
	double next_flash = -1;      // sample index of the next flash
	struct Ev { long start; double amp; double rise; double tau; };
	std::vector<Ev> pending, active;

	CrashGen() = default;
	CrashGen(const CrashNoise &p_, double fs_, uint64_t seed) : p(p_), fs(fs_), rng(seed) {}

	void schedule_flash() {
		std::exponential_distribution<double> ex(p.flash_rate / fs);
		next_flash = (next_flash < 0 ? double(n) : next_flash) + ex(rng);
	}
	void spawn(long t0) {
		std::uniform_real_distribution<double> u(0.0, 1.0);
		std::normal_distribution<double> g(0.0, 1.0);
		const double q = 1.0 / std::max(1.0, p.strokes_mean);
		int k = 1; while (u(rng) > q && k < 50) k++;          // geometric, mean strokes_mean
		double t = double(t0);
		for (int j = 0; j < k; j++) {
			if (j > 0) t += p.stroke_gap_ms * 1e-3 * fs * std::exp(0.6 * g(rng));
			double pk = std::min(p.peak_max_db, p.peak_db + p.peak_sd_db * g(rng)) + (j > 0 ? p.subsequent_db : 0.0);
			const double tau = std::max(1.0, p.decay_ms * 1e-3 * fs * std::exp(p.decay_sd * g(rng)));
			pending.push_back(Ev{long(t), std::pow(10.0, pk / 20.0), std::max(1.0, p.rise_ms * 1e-3 * fs), tau});
		}
	}
	// next crash sample, at a floor standard deviation sigma
	double next(double sigma) {
		if (!p.on()) { n++; return 0.0; }
		if (next_flash < 0) schedule_flash();
		while (double(n) >= next_flash) { spawn(long(next_flash)); schedule_flash(); }
		for (size_t i = 0; i < pending.size();) {
			if (pending[i].start <= n) { active.push_back(pending[i]); pending[i] = pending.back(); pending.pop_back(); }
			else i++;
		}
		double var = 0;
		for (size_t i = 0; i < active.size();) {
			const Ev &e = active[i];
			const double t = double(n - e.start);
			const double env = t < e.rise ? t / e.rise : std::exp(-(t - e.rise) / e.tau);
			if (t >= e.rise && env < 1e-3) { active[i] = active.back(); active.pop_back(); continue; }
			var += e.amp * e.amp * env * env;
			i++;
		}
		n++;
		if (var <= 0) return 0.0;
		std::normal_distribution<double> g(0.0, 1.0);
		return sigma * std::sqrt(var) * g(rng);
	}
};

// Mains-synchronous noise (2026-12-07, fitted to recordings): at a residential QTH the noise floor's power
// swells and falls with the power line's cycle (arcing and switching on the line, rectifiers in the
// house). The 80 and 160 m recordings (IC-7300, 2026-12-06/07) show it as a smooth modulation of the
// floor, 5-7 dB peak to trough, at 60 Hz (80 m) or 120 Hz (160 m), carrying 15-25 % of the noise power;
// that, not lightning, is what made those recordings non-Gaussian (kurtosis 3.5-3.9). Modelled as the
// floor power times a von Mises bump in the mains phase, normalised to a mean of 1 (the floor's average
// power is unchanged): g(phi) = exp(k cos 2 pi phi) / I0(k), k = depth_db ln(10) / 20.
struct MainsModulation {
	double hz = 0;           // repetition rate (60 or 120 in North America, 50/100 elsewhere); 0 => off
	double depth_db = 0;     // peak-to-trough power ratio, dB
	bool on() const { return hz > 0 && depth_db > 0; }
	double k() const { return depth_db * std::log(10.0) / 20.0; }
	// mean-normalised power gain at time t (seconds)
	double gain(double t) const {
		if (!on()) return 1.0;
		const double kk = k();
		return std::exp(kk * std::cos(2 * M_PI * hz * t)) / i0(kk);
	}
	static double i0(double x) {   // modified Bessel I0 (series; std::cyl_bessel_i is not in every library)
		double s = 1, term = 1;
		for (int m = 1; m < 40; m++) { term *= (x / 2) * (x / 2) / (double(m) * m); s += term; if (term < 1e-15 * s) break; }
		return s;
	}
};

// ITU-R P.372-style NOISE FLOOR (a LEVEL model: how high is the background, vs frequency / environment /
// time). Man-made noise median figure Fam (dB above thermal kTB) ~ c - d*log10(f_MHz); atmospheric and
// galactic add, strongest at low HF and (atmospheric) at night/summer. Use it to pick a realistic
// background sigma per scenario instead of assuming a flat floor. (Approximate P.372; refine with the
// full tables for the standalone project.)
struct NoiseFloor {
	// environment presets (c, d) for the man-made median (ITU-R P.372): the modern limiter at most QTHs.
	enum Env { Business, Residential, Rural, QuietRural, Galactic };
	static void cd_of(Env e, double &c, double &d) {
		switch (e) {
			case Business:   c = 76.8; d = 27.7; break;
			case Residential:c = 72.5; d = 27.7; break;
			case Rural:      c = 67.2; d = 27.7; break;
			case QuietRural: c = 53.6; d = 28.6; break;
			case Galactic:   c = 52.0; d = 23.0; break;
			default:         c = 72.5; d = 27.7; break;   // unreachable; silences -Wmaybe-uninitialized
		}
	}
	// Median external noise figure Fam (dB above kTB) at f_MHz for an environment (man-made dominant on HF).
	static double fam_db(double f_mhz, Env e = Residential) { double c, d; cd_of(e, c, d); return c - d * std::log10(f_mhz); }
	// Relative background power vs a 0 dB reference environment (to scale a chosen sigma between scenarios).
	static double power_ratio(double f_mhz, Env e, Env ref = QuietRural) { return std::pow(10.0, (fam_db(f_mhz, e) - fam_db(f_mhz, ref)) / 10.0); }
};

// Reference: Middleton Class A amplitude-envelope model (for future validation / a fuller generator).
// The Class A noise is a Poisson sum of impulses; its amplitude PDF is a weighted sum of Gaussians with
// variances sigma_m^2 = sigma^2 * (m/A + Gamma')/(1+Gamma'), weights e^{-A} A^m / m!, m=0,1,2,...
// (A = impulsive index, Gamma' = Gaussian-to-impulsive power ratio). The 2-component mixture above is the
// m in {0, >=1} truncation — adequate to drive impulse-robust receiver design; replace with the full
// series when matching measured APD curves for the standalone project.

}  // namespace hfsim
