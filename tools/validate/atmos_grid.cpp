// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
// atmos over VOACAP's calibration grid: reads voa.csv, writes atmos.csv (same keys + atmos columns).
#include "hfsim/hfprop.hpp"
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>
using namespace hfsim; using namespace hfsim::prop;
int main(int argc, char **argv) {
	const char *model = argc > 1 ? argv[1] : "ccir";
	FILE *in = std::fopen("voa.csv", "r"), *out = std::fopen(argc > 2 ? argv[2] : "atmos.csv", "w");
	char ln[1024]; std::fgets(ln, sizeof ln, in);
	std::fprintf(out, "%s", "origin,dist,month,ssn,hour,freq,a_snr3k,a_muf,a_mode,a_loss,a_elev,a_prx_dbm,a_noise_dbm3k,a_fspl,a_abs,a_other\n");
	while (std::fgets(ln, sizeof ln, in)) {
		std::vector<std::string> f; std::stringstream ss(ln); std::string x;
		while (std::getline(ss, x, ',')) f.push_back(x);
		Station a, b; a.lat = std::stod(f[1]); a.lon = std::stod(f[2]); b.lat = std::stod(f[3]); b.lon = std::stod(f[4]);
		a.ant = b.ant = Antenna::isotropic(); a.tx_w = b.tx_w = 100; a.noise = b.noise = NoiseFloor::Residential;
		const int month = std::stoi(f[6]), hour = std::stoi(f[8]); const double ssn = std::stod(f[7]), fr = std::stod(f[10]);
		Drivers d; d.ssn = ssn; d.kp = 2; d.es_random = false;
		if (!std::strcmp(model, "param")) d.model = IonoModel::Parametric;
		const double t = utc_seconds(2026, month, 15, hour);
		Link L = Model(fr * 1000.0, d).link(a, b, t);
		double muf = 0; for (auto &m : L.modes) if (!m.long_path && (m.kind == ModeKind::F2 || m.kind == ModeKind::NVIS) && !m.screened) muf = std::max(muf, m.muf_mhz);
		std::string mode = L.best >= 0 ? L.modes[size_t(L.best)].label() : "-";
		const double loss = L.best >= 0 ? L.modes[size_t(L.best)].loss_db : 0, el = L.best >= 0 ? L.modes[size_t(L.best)].elev_deg : 0;
		const Mode *bm = L.best >= 0 ? &L.modes[size_t(L.best)] : nullptr;
		std::fprintf(out, "%s,%s,%d,%.0f,%d,%.2f,%.1f,%.2f,%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n", f[0].c_str(), f[5].c_str(), month, ssn, hour, fr, L.snr_db, muf, mode.c_str(), loss, el,
		             bm ? bm->prx_dbm : -999, L.noise.total_dbm, bm ? bm->fspl_db : 0, bm ? bm->absorption_db : 0, bm ? bm->other_db : 0);
	}
}
