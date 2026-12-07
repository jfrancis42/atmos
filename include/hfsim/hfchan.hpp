// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim::Channel — the composite realistic HF channel: propagation/fading + interference + noise (floor +
// impulsive) + RX front-end, applied to a real passband waveform in the physical order. The top of the
// future standalone realistic-HF-sim project; self-contained (std-only + the sibling hfsim headers).
//
// Order (TX -> antenna -> RX): 1) propagation (multipath fade, Doppler shift, polarization, fade events,
// scatter); 2) add interference (CW / comb / sweep — other transmitters at the antenna); 3) add noise
// (AWGN background at the P.372-scaled floor + impulsive QRN); 4) RX front-end (SSB filter + group delay,
// intermod, clip/overload, AGC).  NON-RECIPROCITY: model the forward and return links as TWO independent
// Channel instances (different seeds/params) — critical for honest ARQ testing (the ACK path can be worse).
// RECORD-AND-REPLAY: set `recorded_noise` to a real off-air capture to inject ground-truth noise/QRM.
#pragma once
#include "version.hpp"
#include <cmath>
#include <random>
#include <string>
#include <vector>
#include "hfsim/hffade.hpp"
#include "hfsim/hfnoise.hpp"
#include "hfsim/hfinterf.hpp"
#include "hfsim/hffront.hpp"

namespace hfsim {

struct Channel {
	double fs = 9600, ref_hz = 3000;
	double snr_db = 99;                 // AWGN S/N in ref_hz (>=90 => no synthetic AWGN)
	double floor_ratio = 1.0;           // extra background-power factor (e.g. NoiseFloor::power_ratio)
	double noise_ref_power = 0;         // Stream: >0 = the AWGN/QRN floor is set against this signal power (a fixed,
	                                    // continuous floor: it does not follow a fade, and it is there between
	                                    // transmissions); 0 = against each block's own propagated power (as before)
	double interf_ref_rms = 0;          // Stream: >0 = structured interference (CW, comb, sweep), the clip and the
	                                    // intermod are anchored to this fixed signal RMS, so a carrier or a comb line
	                                    // is a steady tone, as on the air; 0 = each block's own RMS (as before: the
	                                    // lines rose and fell with every fade and every symbol of the signal, and
	                                    // froze at the last block's level between transmissions)

	Propagation prop;                   // multipath/fade/Doppler/polarization/events/scatter
	ImpulsiveNoise impulse;             // QRN (eps=0 => none)
	std::vector<CrashNoise> crashes;    // clustered static crashes (empty => none), on top of `impulse`
	MainsModulation mains;              // the floor's power swells with the mains cycle (hz=0 => off)
	std::vector<CwCarrier> cw;          // in-band carriers / tuner-uppers
	std::vector<PowerlineComb> comb;    // PLC / mains-harmonic combs
	std::vector<SweepingCarrier> sweep; // OTH radar / ionosonde sweeps
	SsbFilter ssb; bool use_ssb = false;
	Agc agc; bool use_agc = false;
	double clip_lim = 0;                // 0 => no clipping
	double intermod_k = 0;              // 0 => linear front-end
	std::vector<float> recorded_noise;  // real off-air capture to inject (empty => synthetic only)

	// mean power over signal-present (nonzero) samples, decode_equiv/channel.hpp convention
	static double sig_power(const std::vector<float> &y) {
		double p = 0; long n = 0; for (float v : y) if (v != 0.f) { p += double(v) * double(v); n++; }
		return n ? p / double(n) : 1e5;
	}

	void apply(std::vector<float> &y, std::mt19937_64 &r) const {
		// 1) propagation
		prop.apply(y, r);
		// 2) interference (at the antenna, before the noise floor)
		for (auto &c : cw) c.add(y, fs);
		for (auto &c : comb) c.add(y, fs);
		for (auto &s : sweep) s.add(y, fs);
		// 3) noise: AWGN floor (+ P.372 scaling) and impulsive QRN
		if (snr_db < 90) {
			const double ps = sig_power(y);
			const double sigma = std::sqrt(ps * (fs / 2) / ref_hz * std::pow(10.0, -snr_db / 10.0) * floor_ratio);
			std::normal_distribution<double> g(0.0, 1.0);
			std::uniform_real_distribution<double> u(0.0, 1.0);
			if (!mains.on()) {
				for (auto &v : y) {
					double var = sigma * sigma * (u(r) < impulse.eps ? (1.0 + impulse.gamma) : 1.0);  // AWGN + QRN in one draw
					v += float(std::sqrt(var) * g(r));
				}
			} else {
				for (size_t i = 0; i < y.size(); i++) {
					double var = sigma * sigma * (u(r) < impulse.eps ? (1.0 + impulse.gamma) : 1.0) * mains.gain(double(i) / fs);
					y[i] += float(std::sqrt(var) * g(r));
				}
			}
			for (const auto &cn : crashes) {   // own generators: the floor's draws above are unchanged
				CrashGen cg(cn, fs, r());
				for (auto &v : y) v += float(cg.next(sigma));
			}
		}
		// 3b) record-and-replay: inject a real captured noise/QRM segment (scaled to the floor)
		if (!recorded_noise.empty()) {
			const double ps = sig_power(y);
			double rp = 0; for (float v : recorded_noise) rp += double(v) * v; rp = rp / double(recorded_noise.size()) + 1e-12;
			const double scale = std::sqrt(ps / rp * (fs / 2) / ref_hz * std::pow(10.0, -snr_db / 10.0));
			for (size_t i = 0; i < y.size(); i++) y[i] += float(scale * recorded_noise[i % recorded_noise.size()]);
		}
		// 4) RX front-end. The intermod and clip levels are SCALE-INVARIANT (anchored to the signal RMS), like
		// the streaming path Stream::process: a bare v*v*v and an absolute clip were calibrated for a
		// unit-amplitude signal and blew up / zeroed the signal at a ±8000-scale input. (Interference-amp
		// anchoring in this batch path is a follow-up; the streaming path is the reference calibration.)
		double arms = 0; { long nn = 0; for (float v : y) if (v != 0.f) { arms += double(v) * v; nn++; } arms = nn ? std::sqrt(arms / double(nn)) : 1.0; } if (arms <= 0) arms = 1.0;
		if (intermod_k > 0) { const double inv2 = 1.0 / (arms * arms); for (auto &v : y) v += float(intermod_k * double(v) * double(v) * double(v) * inv2); }
		{ const double cl = (clip_lim > 0 ? clip_lim : (snr_db < 90 ? 8.0 : 0.0)) * arms; if (cl > 0) clip(y, cl); }
		if (use_ssb) ssb.apply(y);
		if (use_agc) agc.apply(y);
	}

	// --- Named scenario presets -------------------------------------------------------------------------
	// Convenience starting points for common conditions. Each sets both Channel::fs and Propagation::fs to
	// the supplied working sample rate, picks a P.372-scaled floor (floor_ratio) for a representative band,
	// and wires up plausible fading / interference / QRN. These are REASONABLE DEFAULTS FOR STRESS-TESTING,
	// not calibrated to any measured path — tune the returned Channel's knobs, and see the README accuracy
	// gate before trusting the numbers. Reference band for floor_ratio is QuietRural at the same frequency.

	// Quiet rural QTH, good propagation: low floor, mild Watterson fade, no man-made QRM, no impulses.
	static Channel quiet_rural(double fs = 9600) {
		Channel c; c.fs = fs; c.prop.fs = fs;
		c.snr_db = 20;
		c.floor_ratio = 1.0;   // provisional: snr_db is the EFFECTIVE channel SNR; absolute P.372 floor modelling deferred to proper calibration
		c.prop.paths = Propagation::good(fs);
		c.impulse = ImpulsiveNoise(0.0, 0.0);   // no impulsive QRN
		return c;
	}

	// Typical residential QTH: moderate floor, moderate fade, a powerline/PLC comb, light impulsive QRN.
	static Channel residential(double fs = 9600) {
		Channel c; c.fs = fs; c.prop.fs = fs;
		c.snr_db = 10;
		c.floor_ratio = 1.0;   // provisional: snr_db is the EFFECTIVE channel SNR; absolute P.372 floor modelling deferred to proper calibration
		c.prop.paths = Propagation::moderate(fs);
		c.impulse = ImpulsiveNoise(0.01, 100.0);
		c.comb.push_back(PowerlineComb{});      // mains-harmonic / PLC buzz
		return c;
	}

	// Noisy urban QTH: high floor, poor fade, strong comb + a tuner-upper carrier, heavy QRN, front-end stress.
	static Channel noisy_urban(double fs = 9600) {
		Channel c; c.fs = fs; c.prop.fs = fs;
		c.snr_db = 3;
		c.floor_ratio = 1.0;   // provisional: snr_db is the EFFECTIVE channel SNR; absolute P.372 floor modelling deferred to proper calibration
		c.prop.paths = Propagation::poor(fs);
		c.impulse = ImpulsiveNoise(0.05, 300.0);
		PowerlineComb pc; pc.amp = 0.5; c.comb.push_back(pc);
		c.cw.push_back(CwCarrier{1500.0, 0.3}); // idling/tuner-upper carrier in the passband
		c.intermod_k = 0.05;                    // front-end IMD from strong in-band signals
		c.clip_lim = 8.0;                       // front-end overloads and clips on the strong QRN
		return c;
	}

	// Auroral / polar / TEP flutter: fast Doppler-spread fading on a moderate (14 MHz) floor.
	static Channel polar_flutter(double fs = 9600) {
		Channel c; c.fs = fs; c.prop.fs = fs;
		c.snr_db = 8;
		c.floor_ratio = 1.0;   // provisional: snr_db is the EFFECTIVE channel SNR; absolute P.372 floor modelling deferred to proper calibration
		c.prop.paths = Propagation::flutter(fs);
		c.impulse = ImpulsiveNoise(0.005, 100.0);
		return c;
	}

	// NVIS short-skip with a nearby thunderstorm: high-angle NVIS multipath + very heavy impulsive QRN.
	static Channel nvis_nearby_storm(double fs = 9600) {
		Channel c; c.fs = fs; c.prop.fs = fs;
		c.snr_db = 6;
		c.floor_ratio = 1.0;   // provisional: snr_db is the EFFECTIVE channel SNR; absolute P.372 floor modelling deferred to proper calibration
		c.prop.paths = Propagation::nvis(fs);
		c.impulse = ImpulsiveNoise(0.08, 800.0); // close lightning: frequent, very strong impulses
		return c;
	}

	// --- Crash-model presets (2026-12-07): clustered static crashes (CrashNoise) and mains-synchronous
	// floor modulation (MainsModulation) in place of the i.i.d. impulses, otherwise the same channels as the
	// presets they are named after. See docs/presets.md and docs/noise.md for the sources of each number.

	// nvis_nearby_storm with the storm as crashes: an active cell within ~20 km (one flash every 4 s,
	// 4 crashes per flash, median crash 30 dB over the floor) plus the frequent weak sferics of distant
	// storms (20 a second, 6 dB). Literature-parameterised (no recording with storm static yet).
	static Channel nvis_crashes(double fs = 9600) {
		Channel c = nvis_nearby_storm(fs);
		c.impulse = ImpulsiveNoise(0.0, 0.0);
		CrashNoise near; near.flash_rate = 0.25; near.strokes_mean = 4; near.stroke_gap_ms = 60;
		near.peak_db = 30; near.peak_sd_db = 6; near.peak_max_db = 50; near.subsequent_db = -6;
		near.decay_ms = 4; near.decay_sd = 0.6; near.rise_ms = 0.3;
		CrashNoise far; far.flash_rate = 20; far.strokes_mean = 1;
		far.peak_db = 6; far.peak_sd_db = 5; far.peak_max_db = 30; far.decay_ms = 1.5; far.decay_sd = 0.5; far.rise_ms = 0.2;
		c.crashes = {near, far};
		return c;
	}

	// noisy_urban with its impulses as crashes: distant-storm sferics (5 a second, 12 dB, some flashes of
	// several) and the mains-synchronous floor of the 80 m recordings (60 Hz, 7 dB peak to trough). The
	// comb, the tuner-upper carrier, the fading and the front end are noisy_urban's.
	static Channel urban_crashes(double fs = 9600) {
		Channel c = noisy_urban(fs);
		c.impulse = ImpulsiveNoise(0.0, 0.0);
		CrashNoise far; far.flash_rate = 3; far.strokes_mean = 2; far.stroke_gap_ms = 60;
		far.peak_db = 12; far.peak_sd_db = 6; far.peak_max_db = 40; far.decay_ms = 2; far.decay_sd = 0.6; far.rise_ms = 0.2;
		c.crashes = {far};
		c.mains.hz = 60; c.mains.depth_db = 7;
		return c;
	}

	// The presets by name (the names above, plus "nvis" for nvis_nearby_storm). False for an unknown name.
	static bool by_name(const std::string &name, double fs, Channel &out) {
		if (name == "quiet_rural") out = quiet_rural(fs);
		else if (name == "residential") out = residential(fs);
		else if (name == "noisy_urban") out = noisy_urban(fs);
		else if (name == "polar_flutter") out = polar_flutter(fs);
		else if (name == "nvis_nearby_storm" || name == "nvis") out = nvis_nearby_storm(fs);
		else if (name == "nvis_crashes") out = nvis_crashes(fs);
		else if (name == "urban_crashes") out = urban_crashes(fs);
		else return false;
		return true;
	}
};
#define HFSIM_HAS_PRESET_BY_NAME 1

}  // namespace hfsim
