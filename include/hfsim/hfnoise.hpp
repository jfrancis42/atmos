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
#include <cmath>
#include <random>
#include <vector>

namespace hfsim {

// Two-component Gaussian mixture: each sample is background N(0, sigma_bg^2) with prob (1-eps), or
// impulsive N(0, sigma_bg^2 * (1 + gamma)) with prob eps.  gamma = impulse/background power ratio.
//   eps   ~ 0.005..0.1   (fraction of samples hit by an impulse)
//   gamma ~ 100..1000+    (+20..+30 dB impulse power over background)
// eps=0 reduces to pure AWGN. Real QRN is bursty (impulses cluster); a future version adds burst state.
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
