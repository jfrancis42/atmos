// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// noisegen: write a preset's noise (no signal) as raw float32 mono, to measure its statistics against
// recorded band noise (APD, kurtosis, crash rates). The channel runs through hfsim::Stream exactly as a
// streaming consumer would, with a fixed reference: signal power 1 (so the floor is set by --snr against
// it), interference and the clip anchored to an RMS of 1.
//   noisegen PRESET SECONDS [--seed N] [--snr DB] [--fs HZ] [--no-tones] [--no-crashes] [--no-qrn] [--mains HZ,DB] > out.f32
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "hfsim/hfstream.hpp"

int main(int argc, char **argv)
{
	if (argc < 3) { std::fprintf(stderr, "noisegen PRESET SECONDS [--seed N] [--snr DB] [--fs HZ] [--no-tones] [--no-crashes] [--no-qrn] [--mains HZ,DB]\n"); return 2; }
	const std::string name = argv[1];
	const double secs = std::atof(argv[2]);
	double fs = 9600, snr = -1000; unsigned long long seed = 1; bool notones = false, nocrash = false, noqrn = false; double mhz = -1, mdb = 0;
	for (int i = 3; i < argc; i++) {
		const std::string a = argv[i];
		if (a == "--seed" && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 10);
		else if (a == "--snr" && i + 1 < argc) snr = std::atof(argv[++i]);
		else if (a == "--fs" && i + 1 < argc) fs = std::atof(argv[++i]);
		else if (a == "--no-tones") notones = true;
		else if (a == "--mains" && i + 1 < argc) { if (std::sscanf(argv[++i], "%lf,%lf", &mhz, &mdb) != 2) return 2; }
		else if (a == "--no-crashes") nocrash = true;
		else if (a == "--no-qrn") noqrn = true;
		else { std::fprintf(stderr, "noisegen: unknown option %s\n", a.c_str()); return 2; }
	}
	hfsim::Channel c;
	if (!hfsim::Channel::by_name(name, fs, c)) { std::fprintf(stderr, "noisegen: unknown preset %s\n", name.c_str()); return 2; }
	if (snr > -999) c.snr_db = snr;
	if (notones) { c.cw.clear(); c.comb.clear(); c.sweep.clear(); }
	if (nocrash) c.crashes.clear();
	if (noqrn) c.impulse = hfsim::ImpulsiveNoise(0.0, 0.0);
	if (mhz >= 0) { c.mains.hz = mhz; c.mains.depth_db = mdb; }
	c.noise_ref_power = 1.0; c.interf_ref_rms = 1.0;
	hfsim::Stream st(c, seed);
	const size_t blk = 64; std::vector<float> buf(blk);
	for (long done = 0; done < long(secs * fs); done += long(blk)) {
		std::fill(buf.begin(), buf.end(), 0.0f);
		st.process(buf.data(), buf.data(), blk);
		std::fwrite(buf.data(), sizeof(float), blk, stdout);
	}
	return 0;
}
