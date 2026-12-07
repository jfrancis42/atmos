// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos compile + smoke test: exercises every module together and asserts basic sanity
// (the channel runs, produces finite output, and actually perturbs a clean signal). This is a
// correctness smoke test, not an accuracy validation — see the README accuracy gate for that.
//
// Build:  g++ -std=c++17 -O2 -I ../include smoke.cpp -o smoke   (or `make`)
// Run:    ./smoke      (exit 0 = pass)

#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#include "hfsim/hfnoise.hpp"
#include "hfsim/hfinterf.hpp"
#include "hfsim/hffade.hpp"
#include "hfsim/hffront.hpp"
#include "hfsim/hfchan.hpp"
#include "hfsim/hfstream.hpp"
#include "hfsim/hfchan.hpp"

namespace {

constexpr double kFs = 9600.0;

std::vector<float> tone(size_t n, double hz)
{
	std::vector<float> x(n);
	for (size_t i = 0; i < n; i++) x[i] = float(std::sin(2.0 * M_PI * hz * double(i) / kFs));
	return x;
}

bool all_finite(const std::vector<float> &x)
{
	for (float v : x) if (!std::isfinite(v)) return false;
	return true;
}

double rms(const std::vector<float> &x)
{
	double p = 0; for (float v : x) p += double(v) * double(v);
	return std::sqrt(p / double(x.size() ? x.size() : 1));
}

int failures = 0;
void check(bool ok, const char *what)
{
	std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) failures++;
}

}  // namespace

int main()
{
	std::mt19937_64 rng(42);

	// 1) ImpulsiveNoise + NoiseFloor
	{
		hfsim::ImpulsiveNoise imp(0.05, 200.0);
		std::vector<float> x(4096, 0.f);
		imp.add(x, 1.0, rng);
		check(all_finite(x) && rms(x) > 0.0, "ImpulsiveNoise.add produces finite nonzero noise");
		double fam = hfsim::NoiseFloor::fam_db(7.0, hfsim::NoiseFloor::Residential);
		double pr = hfsim::NoiseFloor::power_ratio(7.0, hfsim::NoiseFloor::Business);
		check(std::isfinite(fam) && pr > 1.0, "NoiseFloor fam_db / power_ratio (Business noisier than QuietRural)");
	}

	// 2) Interference: CW / comb / sweep
	{
		auto x = tone(8192, 1000.0);
		double r0 = rms(x);
		hfsim::CwCarrier{1500.0, 0.3}.add(x, kFs);
		hfsim::PowerlineComb{}.add(x, kFs);
		hfsim::SweepingCarrier{}.add(x, kFs);
		check(all_finite(x) && rms(x) > r0, "CwCarrier + PowerlineComb + SweepingCarrier add energy");
	}

	// 3) Propagation (all presets) + extra dynamics
	{
		for (auto presetfn : {hfsim::Propagation::good, hfsim::Propagation::moderate,
		                      hfsim::Propagation::poor, hfsim::Propagation::flutter,
		                      hfsim::Propagation::nvis}) {
			auto x = tone(8192, 1000.0);
			hfsim::Propagation p;
			p.fs = kFs;
			p.paths = presetfn(kFs);
			p.doppler_shift_hz = 1.5;
			p.doppler_drift_hz_s = 0.2;
			p.tid_depth_hz = 0.5; p.tid_period_s = 10.0;
			p.faraday_rate_hz = 0.2;
			p.scatter_delay = 0.001; p.scatter_doppler_hz = 20.0; p.scatter_amp = 0.2;
			p.fade_events.push_back({0.1, 0.05, 20.0});
			p.apply(x, rng);
			check(all_finite(x), "Propagation preset applies, output finite");
		}
	}

	// 4) RX front-end
	{
		auto x = tone(8192, 1000.0);
		hfsim::SsbFilter{}.apply(x);
		hfsim::Agc{}.apply(x);
		hfsim::clip(x, 0.9);
		hfsim::intermod(x, 0.05);
		check(all_finite(x), "SsbFilter + Agc + clip + intermod apply, output finite");
	}

	// 5) Composite Channel + every named preset
	{
		std::vector<std::pair<const char *, hfsim::Channel>> scenarios = {
			{"quiet_rural", hfsim::Channel::quiet_rural(kFs)},
			{"residential", hfsim::Channel::residential(kFs)},
			{"noisy_urban", hfsim::Channel::noisy_urban(kFs)},
			{"polar_flutter", hfsim::Channel::polar_flutter(kFs)},
			{"nvis_nearby_storm", hfsim::Channel::nvis_nearby_storm(kFs)},
		};
		for (auto &s : scenarios) {
			auto clean = tone(8192, 1000.0);
			auto y = clean;
			s.second.apply(y, rng);
			bool perturbed = false;
			for (size_t i = 0; i < y.size(); i++) if (std::fabs(y[i] - clean[i]) > 1e-6) { perturbed = true; break; }
			char msg[128];
			std::snprintf(msg, sizeof msg, "Channel preset '%s' runs, finite, perturbs signal", s.first);
			check(all_finite(y) && perturbed, msg);
		}
	}

	// 6) Record-and-replay hook + non-reciprocity (two independent instances)
	{
		hfsim::Channel fwd = hfsim::Channel::residential(kFs);
		hfsim::Channel rev = hfsim::Channel::noisy_urban(kFs);   // ACK path worse than data path
		std::vector<float> rec(2048);
		for (size_t i = 0; i < rec.size(); i++) rec[i] = float(0.1 * std::sin(0.05 * double(i)));
		fwd.recorded_noise = rec;
		fwd.snr_db = 12;
		auto a = tone(8192, 1000.0), b = tone(8192, 1000.0);
		fwd.apply(a, rng);
		rev.apply(b, rng);
		check(all_finite(a) && all_finite(b), "record-and-replay + independent fwd/return channels");
	}

	// Streaming: the band stays audible after a transmission ends. Until 2026-12-06 the anchor RMS was taken from
	// the filters' residue in the first silent block, the clip (8 x that RMS) collapsed to almost nothing, and the
	// noise floor, carriers and combs vanished between transmissions.
	for (int fixed = 0; fixed < 2; fixed++) {
		hfsim::Channel ch = hfsim::Channel::noisy_urban(kFs);
		ch.snr_db = 25;
		if (fixed) { ch.noise_ref_power = 0.5; ch.interf_ref_rms = 0.25; }
		hfsim::Stream st(ch, 7);
		const int blk = 64;
		std::vector<float> in(blk), out(blk);
		double during = 0, after = 0; long nd = 0, na = 0;
		for (int b = 0; b < int(3 * kFs) / blk; b++) {
			for (int i = 0; i < blk; i++) { const long n = long(b) * blk + i; in[size_t(i)] = n < long(kFs) ? float(0.25 * std::sqrt(2.0) * std::sin(2 * M_PI * 1000.0 * double(n) / kFs)) : 0.f; }
			st.process(in.data(), out.data(), size_t(blk));
			const long n0 = long(b) * blk;
			for (int i = 0; i < blk; i++) { const double v = double(out[size_t(i)]) * out[size_t(i)];
				if (n0 > long(0.5 * kFs) && n0 < long(kFs)) { during += v; nd++; } else if (n0 > long(1.5 * kFs)) { after += v; na++; } }
		}
		const double r = std::sqrt((after / double(na)) / (during / double(nd)));
		check(r > 0.1, fixed ? "Stream (fixed references): noise and interference persist after a transmission"
		                     : "Stream (block-anchored): noise and interference persist after a transmission");
	}

	// Crash model (2026-12-07): crashes add on top of the floor without changing the floor's draws, arrive in
	// clusters, and the mains modulation keeps the floor's average power.
	{
		auto run = [](hfsim::Channel ch, std::vector<float> &out) {
			ch.noise_ref_power = 1.0; ch.interf_ref_rms = 1.0; ch.snr_db = 25; ch.cw.clear(); ch.comb.clear();
			ch.clip_lim = 1e9; ch.intermod_k = 0;
			hfsim::Stream st(ch, 99);
			out.assign(size_t(60 * kFs), 0.f);
			for (size_t i = 0; i < out.size(); i += 64) st.process(&out[i], &out[i], 64);
		};
		hfsim::Channel base = hfsim::Channel::nvis_crashes(kFs);
		hfsim::Channel nocr = base; nocr.crashes.clear();
		std::vector<float> a, b; run(base, a); run(nocr, b);
		double floor_p = 0, diff_p = 0; long big = 0, same = 0;
		for (size_t i = 0; i < a.size(); i++) { floor_p += double(b[i]) * b[i]; const double d = double(a[i]) - b[i]; diff_p += d * d; if (std::fabs(d) > 10 * std::sqrt(floor_p / double(i + 1))) big++; if (a[i] == b[i]) same++; }
		const double ratio = diff_p / floor_p;
		double e2 = 0; for (auto &c : base.crashes) e2 += c.mean_power_ratio();
		check(all_finite(a) && big > 0, "CrashNoise: crashes present, finite");
		check(ratio > 0.3 * e2 && ratio < 3.0 * e2, "CrashNoise: crash power near mean_power_ratio()");
		check(same > long(a.size() / 4), "CrashNoise: the floor's draws are unchanged (identical output between crashes)");
		hfsim::Channel m = hfsim::Channel::quiet_rural(kFs); m.mains.hz = 60; m.mains.depth_db = 7;
		std::vector<float> c0, c1; run(hfsim::Channel::quiet_rural(kFs), c0); run(m, c1);
		const double pr = rms(c1) / rms(c0);
		check(pr > 0.97 && pr < 1.03, "MainsModulation keeps the floor's average power");
	}

	std::printf("\n%s (%d failure%s)\n", failures ? "SMOKE TEST FAILED" : "SMOKE TEST PASSED",
	            failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
