// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim streaming front-end. Channel::apply() is a one-shot over a whole buffer: it rebuilds the fading
// taps and restarts time (t = i/fs) on every call, so chopping a continuous link's audio into blocks and
// calling apply() per block SEAMS the fading, Doppler and carriers at every block boundary. Stream holds
// ONE persistent channel realisation (fader phases, a continuous sample clock, an overlap history for the
// multipath delays and the analytic transform) and degrades arbitrary-size blocks of a CONTINUOUS stream.
//
// Use one Stream per path DIRECTION (A->B and B->A are independent, non-reciprocal — see the README).
//
// v1 limitation: the stateful RX front-end (SsbFilter biquads, Agc envelope) is NOT applied here — its
// per-block state would pump/ring at block seams. The memoryless parts (clip, cubic intermod) ARE applied,
// and the dominant realism for modem stress — multipath/fading, Doppler, Faraday, deep-fade events,
// impulsive + Gaussian noise, and structured interference (carriers / PLC comb / sweeps) — is continuous.
#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <random>
#include <vector>
#include "hfchan.hpp"

namespace hfsim {

struct Stream {
	Channel ch;
	std::mt19937_64 rng;                 // noise draws + (once) fader seeding
	// persistent realisation
	bool inited = false;
	long n = 0;                          // output samples emitted so far; continuous time = n/fs
	std::vector<Fader> fad;              // one per multipath path, built once (phases persist)
	std::vector<float> hist;             // trailing input: max multipath delay + analytic edge guard
	size_t guard = 0;
	std::vector<double> swf, swph;       // per sweeping-carrier: persistent instantaneous freq + phase

	explicit Stream(const Channel &c, uint64_t seed = 0x1234) : ch(c), rng(seed) {}

	void ensure_init() {
		if (inited) return;
		inited = true;
		long maxd = 0;
		for (auto &p : ch.prop.paths) maxd = std::max(maxd, p.delay);
		if (ch.prop.scatter_amp > 0) maxd = std::max(maxd, long(std::lround(ch.prop.scatter_delay * ch.prop.fs)));
		guard = size_t(maxd) + 512;      // delay reach + analytic transform edge guard
		hist.assign(guard, 0.0f);
		for (auto &p : ch.prop.paths) fad.emplace_back(rng, p.doppler_hz);
		swf.assign(ch.sweep.size(), 0.0);
		swph.assign(ch.sweep.size(), 0.0);
		for (size_t k = 0; k < ch.sweep.size(); k++) swf[k] = ch.sweep[k].f0;
	}

	// Degrade m input samples in place-to-out. out may alias in.
	void process(const float *in, float *out, size_t m) {
		ensure_init();
		const double fs = ch.fs;
		const auto &P = ch.prop;
		const bool any_prop = !P.paths.empty() || P.doppler_shift_hz != 0 || P.doppler_drift_hz_s != 0 ||
		                      P.faraday_rate_hz != 0 || P.scatter_amp != 0 || !P.fade_events.empty() || P.tid_period_s != 0;

		std::vector<float> work(guard + m);
		std::copy(hist.end() - long(guard), hist.end(), work.begin());
		for (size_t i = 0; i < m; i++) work[guard + i] = in[i];

		std::vector<float> y(m);
		if (!any_prop) {
			for (size_t i = 0; i < m; i++) y[i] = work[guard + i];
		} else {
			const auto z = analytic(work);                    // analytic signal over history+block (edge guard = history)
			for (size_t i = 0; i < m; i++) {
				const size_t wi = guard + i;
				const double t = double(n + long(i)) / fs;
				cd v = 0;
				if (P.paths.empty()) v = z[wi];
				else for (size_t k = 0; k < P.paths.size(); k++) { long d = P.paths[k].delay; if (long(wi) >= d) v += fad[k].at(t) * z[wi - size_t(d)]; }
				if (P.scatter_amp > 0) { long d = std::lround(P.scatter_delay * fs); if (long(wi) >= d) v += P.scatter_amp * std::polar(1.0, 2 * M_PI * P.scatter_doppler_hz * t) * z[wi - size_t(d)]; }
				double fsh = P.doppler_shift_hz + P.doppler_drift_hz_s * t + (P.tid_period_s > 0 ? P.tid_depth_hz * std::sin(2 * M_PI * t / P.tid_period_s) : 0.0);
				if (fsh != 0) v *= std::polar(1.0, 2 * M_PI * fsh * t);
				if (P.faraday_rate_hz > 0) v *= (0.1 + 0.9 * std::fabs(std::cos(2 * M_PI * P.faraday_rate_hz * t)));
				for (auto &e : P.fade_events) if (t >= e[0] && t < e[0] + e[1]) v *= std::pow(10.0, -e[2] / 20.0);
				y[i] = float(v.real());
			}
		}

		// structured interference — continuous time / persistent phase
		for (auto &c : ch.cw) for (size_t i = 0; i < m; i++) y[i] += float(c.amp * std::cos(2 * M_PI * c.hz * double(n + long(i)) / fs + c.phase));
		for (auto &cb : ch.comb) { double a = cb.amp; for (double f = cb.base_hz; f <= cb.f_hi; f += cb.base_hz, a *= cb.rolloff) { if (f < cb.f_lo) continue; for (size_t i = 0; i < m; i++) y[i] += float(a * std::cos(2 * M_PI * f * double(n + long(i)) / fs)); } }
		for (size_t k = 0; k < ch.sweep.size(); k++) {
			const auto &s = ch.sweep[k];
			for (size_t i = 0; i < m; i++) { swph[k] += 2 * M_PI * swf[k] / fs; y[i] += float(s.amp * std::cos(swph[k])); swf[k] += s.sweep_hz_per_s / fs; if (swf[k] > s.f1) swf[k] = s.f0; }
		}

		// noise: AWGN floor (+ P.372 scaling) and impulsive QRN — one draw per sample, continuous rng
		if (ch.snr_db < 90) {
			double ps = 0; long np = 0; for (float v : y) if (v != 0.f) { ps += double(v) * v; np++; }
			ps = np ? ps / double(np) : 1e5;
			const double sigma = std::sqrt(ps * (fs / 2) / ch.ref_hz * std::pow(10.0, -ch.snr_db / 10.0) * ch.floor_ratio);
			std::normal_distribution<double> g(0.0, 1.0);
			std::uniform_real_distribution<double> u(0.0, 1.0);
			for (size_t i = 0; i < m; i++) { double var = sigma * sigma * (u(rng) < ch.impulse.eps ? (1.0 + ch.impulse.gamma) : 1.0); y[i] += float(std::sqrt(var) * g(rng)); }
		}

		// memoryless RX front-end (stateful SSB/AGC omitted in streaming v1)
		if (ch.intermod_k > 0) for (float &v : y) v += float(ch.intermod_k * double(v) * v * v);
		if (ch.clip_lim > 0) for (float &v : y) v = std::max(float(-ch.clip_lim), std::min(float(ch.clip_lim), v));

		for (size_t i = 0; i < m; i++) out[i] = y[i];
		n += long(m);
		// retain the last `guard` raw-input samples as history for the next block
		if (m >= guard) { std::copy(work.end() - long(guard), work.end(), hist.begin()); }
		else { std::rotate(hist.begin(), hist.begin() + long(m), hist.end()); std::copy(in, in + m, hist.end() - long(m)); }
	}
};

}  // namespace hfsim
