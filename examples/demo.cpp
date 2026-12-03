// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hf-channel-sim demo: build an hfsim::Channel, run a few scenarios over a test tone, and print
// before/after statistics (RMS, peak, crest factor, measured in-band SNR).
//
// Build:  g++ -std=c++17 -O2 -I ../include demo.cpp -o demo
//         (or `make` in this directory)
// Run:    ./demo

#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "hfsim/hfchan.hpp"

namespace {

constexpr double kFs = 9600.0;   // working sample rate
constexpr double kTone = 1000.0; // test-tone frequency (Hz)
constexpr double kSecs = 2.0;    // length of the test waveform

// A clean single-tone "signal" to push through the channel.
std::vector<float> make_tone()
{
	std::vector<float> x(size_t(kFs * kSecs));
	for (size_t i = 0; i < x.size(); i++)
		x[i] = float(std::sin(2.0 * M_PI * kTone * double(i) / kFs));
	return x;
}

struct Stats {
	double rms = 0, peak = 0, crest_db = 0;
};

Stats measure(const std::vector<float> &x)
{
	Stats s;
	double p = 0;
	for (float v : x) {
		double a = std::fabs(double(v));
		if (a > s.peak) s.peak = a;
		p += double(v) * double(v);
	}
	s.rms = std::sqrt(p / double(x.size() ? x.size() : 1));
	s.crest_db = (s.rms > 0) ? 20.0 * std::log10(s.peak / s.rms) : 0.0;
	return s;
}

void run(const std::string &name, hfsim::Channel ch, std::mt19937_64 &rng)
{
	auto x = make_tone();
	const Stats before = measure(x);
	const double cfg_snr = ch.snr_db;
	ch.apply(x, rng);
	const Stats after = measure(x);
	// cfg SNR is the knob you set; crest factor is the honest readout of impulsive/structured degradation
	// (a clean tone is 3 dB; QRN and strong interference push it up). Fading changes RMS, so RMS is shown
	// before->after rather than as a "measured SNR" (which a one-bin estimate gets wrong once the tone fades).
	char snr[16];
	if (cfg_snr >= 90) std::snprintf(snr, sizeof snr, "  off");
	else std::snprintf(snr, sizeof snr, "%4.0f dB", cfg_snr);
	std::printf("%-22s  cfg SNR %s   RMS %8.3f -> %10.3f   peak %10.3f   crest %5.1f dB\n",
	            name.c_str(), snr, before.rms, after.rms, after.peak, after.crest_db);
}

}  // namespace

int main()
{
	std::mt19937_64 rng(1234567);

	std::printf("hf-channel-sim demo  (fs=%.0f Hz, %.1f s, %.0f Hz test tone)\n", kFs, kSecs, kTone);
	std::printf("-------------------------------------------------------------------------------------------------\n");

	// Clean reference (no channel effects).
	{
		hfsim::Channel ch;  // defaults: snr_db=99 (no AWGN), no fade/interference/impulse
		ch.fs = kFs; ch.prop.fs = kFs;
		run("clean (bypass)", ch, rng);
	}

	// Named scenario presets.
	run("quiet_rural", hfsim::Channel::quiet_rural(kFs), rng);
	run("residential", hfsim::Channel::residential(kFs), rng);
	run("noisy_urban", hfsim::Channel::noisy_urban(kFs), rng);
	run("polar_flutter", hfsim::Channel::polar_flutter(kFs), rng);
	run("nvis_nearby_storm", hfsim::Channel::nvis_nearby_storm(kFs), rng);

	// A hand-built scenario exercising the individual knobs.
	{
		hfsim::Channel ch;
		ch.fs = kFs; ch.prop.fs = kFs;
		ch.snr_db = 8;                                         // 8 dB AWGN in ref_hz
		ch.floor_ratio = hfsim::NoiseFloor::power_ratio(7.0, hfsim::NoiseFloor::Residential);
		ch.prop.paths = hfsim::Propagation::moderate(kFs);    // Watterson moderate
		ch.prop.doppler_shift_hz = 2.0;                       // bulk Doppler shift
		ch.prop.faraday_rate_hz = 0.1;                        // slow polarization fade
		ch.prop.fade_events.push_back({0.5, 0.3, 20.0});      // 20 dB deep fade at t=0.5s for 0.3s
		ch.impulse = hfsim::ImpulsiveNoise(0.02, 200.0);      // impulsive QRN
		ch.cw.push_back(hfsim::CwCarrier{1500.0, 0.25});      // het/tuner-upper
		ch.sweep.push_back(hfsim::SweepingCarrier{});         // OTH-radar-like sweep
		ch.use_ssb = true;                                    // SSB passband filter
		ch.use_agc = true;                                    // AGC
		ch.clip_lim = 3.0;                                    // overload clipping
		ch.intermod_k = 0.03;                                 // front-end IMD
		run("custom (all knobs)", ch, rng);
	}

	std::printf("-------------------------------------------------------------------------------------------------\n");
	std::printf("cfg SNR is the AWGN knob (ref_hz); crest factor rises with impulsive QRN / interference;\n");
	std::printf("RMS changes with fading and front-end gain. See docs/ for every knob and the accuracy gate.\n");
	return 0;
}
