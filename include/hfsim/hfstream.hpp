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
	std::vector<float> hist;             // trailing input: max multipath delay + analytic edge guard (+ lookahead)
	size_t guard = 0;
	// Lookahead (samples of added latency). The analytic (Hilbert) transform is non-causal: a sample's
	// quadrature part needs the signal AFTER it too. With lookahead 0 the current block sits at the trailing
	// edge of the transform window, so its quadrature part is wrong; that error is harmless with no
	// propagation (only the real part is used) but any fading or Doppler mixes it in as signal-proportional
	// distortion (~27 dB below the signal at 64-sample blocks) that no S/N setting can get under. A lookahead
	// of L delays the output by L samples and gives every output sample L future samples. Set it BEFORE the
	// first process() call. The analytic part is taken with a windowed FIR Hilbert transformer of half-length
	// L (Blackman), which is accurate where it matters (away from DC and Nyquist), unlike a truncated FFT.
	size_t lookahead = 0;
	std::vector<double> hilb;            // FIR Hilbert taps h[k], k = -L..L (odd k only nonzero)
	std::vector<double> swf, swph;       // per sweeping-carrier: persistent instantaneous freq + phase
	double last_srms = 0;                // last block's signal RMS (anchors absolute components during silent gaps)
	uint64_t seed0;                      // seeds the crash generators (their own RNGs: the floor's draws do not change)
	std::vector<CrashGen> crash;         // one per Channel::crashes entry

	explicit Stream(const Channel &c, uint64_t seed = 0x1234) : ch(c), rng(seed), seed0(seed) {}

	void ensure_init() {
		if (inited) return;
		inited = true;
		long maxd = 0;
		for (auto &p : ch.prop.paths) maxd = std::max(maxd, p.delay);
		if (ch.prop.scatter_amp > 0) maxd = std::max(maxd, long(std::lround(ch.prop.scatter_delay * ch.prop.fs)));
		guard = size_t(maxd) + 512;      // delay reach + analytic transform edge guard
		hist.assign(guard + lookahead, 0.0f);
		if (lookahead > 0) {
			const long L = long(lookahead);
			hilb.assign(size_t(2 * L + 1), 0.0);
			for (long k = -L; k <= L; k++) {
				if (k % 2 == 0) continue;
				const double w = 0.42 + 0.5 * std::cos(M_PI * double(k) / double(L + 1)) + 0.08 * std::cos(2 * M_PI * double(k) / double(L + 1));
				hilb[size_t(k + L)] = 2.0 / (M_PI * double(k)) * w;
			}
		}
		for (auto &p : ch.prop.paths) fad.emplace_back(rng, p.doppler_hz);
		swf.assign(ch.sweep.size(), 0.0);
		swph.assign(ch.sweep.size(), 0.0);
		for (size_t k = 0; k < ch.sweep.size(); k++) swf[k] = ch.sweep[k].f0;
		for (size_t k = 0; k < ch.crashes.size(); k++) crash.emplace_back(ch.crashes[k], ch.fs, seed0 ^ (0xC7A5B3D1E9F02468ull + 0x9E3779B97F4A7C15ull * (k + 1)));
	}

	// Degrade m input samples in place-to-out. out may alias in.
	void process(const float *in, float *out, size_t m) {
		ensure_init();
		const double fs = ch.fs;
		const auto &P = ch.prop;
		const bool any_prop = !P.paths.empty() || P.doppler_shift_hz != 0 || P.doppler_drift_hz_s != 0 ||
		                      P.faraday_rate_hz != 0 || P.scatter_amp != 0 || !P.fade_events.empty() || P.tid_period_s != 0;

		const size_t H = guard + lookahead;
		std::vector<float> work(H + m);
		std::copy(hist.end() - long(H), hist.end(), work.begin());
		for (size_t i = 0; i < m; i++) work[H + i] = in[i];
		// output sample i is work[guard + i]: `lookahead` samples behind the newest input

		std::vector<float> y(m);
		if (!any_prop) {
			for (size_t i = 0; i < m; i++) y[i] = work[guard + i];
		} else {
			std::vector<cd> z;
			if (lookahead == 0) z = analytic(work);           // analytic signal over history+block (edge guard = history)
			else {
				// FIR Hilbert with L samples of lookahead, only where it is read: the output samples and their
				// multipath taps (guard - maxdelay .. guard + m); the rest stays 0 and is never read.
				z.assign(work.size(), cd(0, 0));
				const long L = long(lookahead);
				// read range: output samples guard..guard+m-1 minus a delay of at most guard-512 => from 512
				for (long j = std::max(L, 512L); j < long(guard + m); j++) {
					double q = 0;
					for (long k = 1; k <= L; k += 2) q += hilb[size_t(k + L)] * (double(work[size_t(j - k)]) - double(work[size_t(j + k)]));
					z[size_t(j)] = cd(work[size_t(j)], q);
				}
			}
			for (size_t i = 0; i < m; i++) {
				const size_t wi = guard + i;
				const double t = double(n + long(i)) / fs;
				cd v = 0;
				if (P.paths.empty()) v = z[wi];
				else {
					for (size_t k = 0; k < P.paths.size(); k++) { long d = P.paths[k].delay; if (long(wi) >= d) v += fad[k].at(t) * z[wi - size_t(d)]; }
					v *= 1.0 / std::sqrt(double(P.paths.size()));   // power-conserving multipath: N unit-mean-power Rayleigh paths summed would otherwise multiply the AVERAGE signal power by N (and rail on constructive peaks). Normalising keeps the mean level — the instantaneous Rayleigh fades still vary.
				}
				if (P.scatter_amp > 0) { long d = std::lround(P.scatter_delay * fs); if (long(wi) >= d) v += P.scatter_amp * std::polar(1.0, 2 * M_PI * P.scatter_doppler_hz * t) * z[wi - size_t(d)]; }
				double fsh = P.doppler_shift_hz + P.doppler_drift_hz_s * t + (P.tid_period_s > 0 ? P.tid_depth_hz * std::sin(2 * M_PI * t / P.tid_period_s) : 0.0);
				if (fsh != 0) v *= std::polar(1.0, 2 * M_PI * fsh * t);
				if (P.faraday_rate_hz > 0) v *= (0.1 + 0.9 * std::fabs(std::cos(2 * M_PI * P.faraday_rate_hz * t)));
				for (auto &e : P.fade_events) if (t >= e[0] && t < e[0] + e[1]) v *= std::pow(10.0, -e[2] / 20.0);
				y[i] = float(v.real());
			}
		}

		// Signal RMS of the propagated signal (before interference/noise). The ABSOLUTE-amplitude channel
		// components — interference tone amplitudes and the clip/overload level — are anchored to it, so the
		// model is SCALE-INVARIANT: a consumer feeding ±8000 samples gets the same relative channel as one
		// feeding ±1 (the AWGN floor is already signal-relative, via its own power estimate). An amp of 0.3 thus
		// means "0.3 x the signal RMS", and clip_lim is "that many x the signal RMS". A silent block reuses the
		// last block's RMS so interference/overload persist through gaps. (Provisional anchoring — proper
		// absolute calibration against a real receiver's levels is a later pass.)
		// The anchor follows a rising signal at once but falls slowly (~3 dB per second at 9.6 kHz, 64-sample
		// blocks): a fade, or the silence after a transmission (where only the filters' residue is non-zero), must
		// not become it. Until 2026-12-06 it was each block's own RMS, so the clip (8 x the anchor) collapsed in the
		// first silent block and pinned everything — the noise floor, carriers, combs — to near zero between
		// transmissions, and carriers and combs rose and fell with every fade. Channel::interf_ref_rms, when set,
		// replaces it with a fixed level.
		{ double sp = 0; long sn = 0; for (float v : y) if (v != 0.f) { sp += double(v) * v; sn++; }
		  const double r = sn ? std::sqrt(sp / double(sn)) : 0.0;
		  const double decay = std::pow(0.5, double(m) / (fs * 2.0));   // halves (in amplitude) in 2 s
		  last_srms = std::max(r, last_srms * decay); }
		const double arms = ch.interf_ref_rms > 0 ? ch.interf_ref_rms : (last_srms > 0 ? last_srms : 1.0);

		// structured interference — amplitudes RELATIVE to the signal RMS
		for (auto &c : ch.cw) for (size_t i = 0; i < m; i++) y[i] += float(arms * c.amp * std::cos(2 * M_PI * c.hz * double(n + long(i)) / fs + c.phase));
		for (auto &cb : ch.comb) { double a = cb.amp; for (double f = cb.base_hz; f <= cb.f_hi; f += cb.base_hz, a *= cb.rolloff) { if (f < cb.f_lo) continue; for (size_t i = 0; i < m; i++) y[i] += float(arms * a * std::cos(2 * M_PI * f * double(n + long(i)) / fs)); } }
		for (size_t k = 0; k < ch.sweep.size(); k++) {
			const auto &s = ch.sweep[k];
			for (size_t i = 0; i < m; i++) { swph[k] += 2 * M_PI * swf[k] / fs; y[i] += float(arms * s.amp * std::cos(swph[k])); swf[k] += s.sweep_hz_per_s / fs; if (swf[k] > s.f1) swf[k] = s.f0; }
		}

		// noise: AWGN floor (+ P.372 scaling) and impulsive QRN — one draw per sample, continuous rng
		if (ch.snr_db < 90) {
			double ps = 0; long np = 0; for (float v : y) if (v != 0.f) { ps += double(v) * v; np++; }
			ps = np ? ps / double(np) : (arms * arms);
			if (ch.noise_ref_power > 0) ps = ch.noise_ref_power;   // absolute floor (see Channel::noise_ref_power)
			const double sigma = std::sqrt(ps * (fs / 2) / ch.ref_hz * std::pow(10.0, -ch.snr_db / 10.0) * ch.floor_ratio);
			std::normal_distribution<double> g(0.0, 1.0);
			std::uniform_real_distribution<double> u(0.0, 1.0);
			if (!ch.mains.on()) {
				for (size_t i = 0; i < m; i++) { double var = sigma * sigma * (u(rng) < ch.impulse.eps ? (1.0 + ch.impulse.gamma) : 1.0); y[i] += float(std::sqrt(var) * g(rng)); }
			} else {
				for (size_t i = 0; i < m; i++) {
					double var = sigma * sigma * (u(rng) < ch.impulse.eps ? (1.0 + ch.impulse.gamma) : 1.0) * ch.mains.gain(double(n + long(i)) / fs);
					y[i] += float(std::sqrt(var) * g(rng));
				}
			}
			// clustered crashes, each from its own generator (continuous across blocks)
			for (auto &cg : crash) for (size_t i = 0; i < m; i++) y[i] += float(cg.next(sigma));
		}

		// memoryless RX front-end (stateful SSB/AGC omitted in streaming v1). Third-order IMD is SCALE-INVARIANT:
		// the cube is normalised by the signal RMS squared, so intermod_k is the distortion at ~RMS level (a bare
		// v*v*v exploded at a ±8000 input — it was implicitly calibrated for a unit-amplitude signal).
		if (ch.intermod_k > 0 && arms > 0) { const double inv2 = 1.0 / (arms * arms); for (float &v : y) v += float(ch.intermod_k * double(v) * double(v) * double(v) * inv2); }
		// Clip/overload, RELATIVE to the signal RMS. An explicit clip_lim is in RMS units; otherwise, when a
		// noise/QRN model is active, a default of 8 x RMS (well above the signal's OFDM peaks, below a 16-bit
		// consumer's ceiling for a signal at ~1/4 scale) guards against extreme impulse spikes overflowing the
		// sample range like a real front-end would, without touching the signal on a quiet channel.
		const double clip = (ch.clip_lim > 0 ? ch.clip_lim : (ch.snr_db < 90 ? 8.0 : 0.0)) * arms;
		if (clip > 0) for (float &v : y) v = std::max(float(-clip), std::min(float(clip), v));

		for (size_t i = 0; i < m; i++) out[i] = y[i];
		n += long(m);
		// retain the last `guard + lookahead` raw-input samples as history for the next block
		std::copy(work.end() - long(H), work.end(), hist.begin());
	}
};

}  // namespace hfsim
