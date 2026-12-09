// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
// Validate atmos's ionosphere climatology against an ionosonde archive (NOAA NCEI daily scaled files
// "STATION_YYYYDDD.dat": UT foF2 hmF2 ...). For every measurement: the CCIR model and the old parametric
// model at the station, driven by the month's smoothed sunspot number (SILSO, v2, scaled by `scale`).
// Prints overall and per-local-hour statistics of log(model/measured), monthly-median errors, and an
// NVIS check: how often foF2 >= F (MHz) by local hour, measured vs modelled.
// Usage: iono_validate LAT LON TZ_HOURS SILSO.csv SCALE NVIS_MHZ files...
#include "hfsim/hfprop.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using namespace hfsim; using namespace hfsim::prop;
struct Acc { std::vector<double> c, p; int n = 0; };
static double median(std::vector<double> v) { if (v.empty()) return NAN; std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
static double rms(const std::vector<double> &v) { double s = 0; for (double x : v) s += x * x; return v.empty() ? NAN : std::sqrt(s / v.size()); }
static double mean(const std::vector<double> &v) { double s = 0; for (double x : v) s += x; return v.empty() ? NAN : s / v.size(); }
int main(int argc, char **argv) {
	if (argc < 8) { std::fprintf(stderr, "usage\n"); return 2; }
	const double lat = std::atof(argv[1]), lon = std::atof(argv[2]), tz = std::atof(argv[3]);
	std::map<int, double> ssn;   // yyyy*100+mm -> smoothed SN v2
	{ FILE *f = std::fopen(argv[4], "r"); char ln[256];
	  while (std::fgets(ln, sizeof ln, f)) { int y, m; double fy, s; if (std::sscanf(ln, "%d;%d;%lf;%lf", &y, &m, &fy, &s) == 4 && s >= 0) ssn[y * 100 + m] = s; } std::fclose(f); }
	const double scale = std::atof(argv[5]), nvis = std::atof(argv[6]);
	Acc all; std::map<int, Acc> byhour;
	// monthly median per (month, hour): measured, ccir, param
	std::map<std::pair<int,int>, std::vector<double>> mm, mc, mp;
	std::map<int, std::array<int,6>> nv;   // hour -> {n, meas_open, ccir_open, param_open, both, ...}
	for (int k = 7; k < argc; k++) {
		FILE *f = std::fopen(argv[k], "r"); if (!f) continue;
		char ln[512];
		while (std::fgets(ln, sizeof ln, f)) {
			if (ln[0] == '#') continue;
			int y, doy, hh, mi, ss; double fo, hm;
			if (std::sscanf(ln, "%d %d %d:%d:%d %lf %lf", &y, &doy, &hh, &mi, &ss, &fo, &hm) < 6 || !(fo > 0.5)) continue;
			const double t = utc_seconds(y, 1, 1, 0) + (doy - 1) * 86400.0 + hh * 3600 + mi * 60 + ss;
			int yy, mo, dd; { time_t tt = time_t(t); struct tm g; gmtime_r(&tt, &g); yy = g.tm_year + 1900; mo = g.tm_mon + 1; dd = g.tm_mday; (void)dd; }
			auto it = ssn.find(yy * 100 + mo); if (it == ssn.end()) continue;
			Drivers d; d.ssn = it->second * scale; ParametricIono c(d);
			Drivers dp = d; dp.model = getenv("ALT") && std::string(getenv("ALT")) == "ursi" ? IonoModel::Ursi : IonoModel::Parametric; ParametricIono p(dp);
			const double fc = c.foF2(lat, lon, t), fp = p.foF2(lat, lon, t);
			const double lc = std::log(fc / fo), lp = std::log(fp / fo);
			all.c.push_back(lc); all.p.push_back(lp);
			int lh = int(std::floor(std::fmod(hh + mi / 60.0 + tz + 48, 24)));
			byhour[lh].c.push_back(lc); byhour[lh].p.push_back(lp);
			mm[{yy * 100 + mo, lh}].push_back(fo); mc[{yy * 100 + mo, lh}].push_back(fc); mp[{yy * 100 + mo, lh}].push_back(fp);
			auto &a = nv[lh]; a[0]++; a[1] += fo >= nvis; a[2] += fc >= nvis; a[3] += fp >= nvis; a[4] += (fo >= nvis) == (fc >= nvis); a[5] += (fo >= nvis) == (fp >= nvis);
		}
		std::fclose(f);
	}
	std::printf("%zu measurements. log-ratio model/measured:  CCIR bias %+.3f rms %.3f | parametric bias %+.3f rms %.3f\n",
	            all.c.size(), mean(all.c), rms(all.c), mean(all.p), rms(all.p));
	std::vector<double> mec, mep;
	for (auto &kv : mm) { const double m = median(kv.second); mec.push_back(std::log(median(mc[kv.first]) / m)); mep.push_back(std::log(median(mp[kv.first]) / m)); }
	std::printf("monthly-median foF2 by local hour (%zu month-hours): CCIR bias %+.3f rms %.3f | parametric bias %+.3f rms %.3f\n",
	            mec.size(), mean(mec), rms(mec), mean(mep), rms(mep));
	std::printf("local hour | CCIR bias rms | param bias rms | NVIS foF2>=%.1f: measured  CCIR  param | agree CCIR param\n", nvis);
	for (auto &kv : byhour) { auto &a = nv[kv.first];
		std::printf("   %02d      | %+.3f %.3f   | %+.3f %.3f    |          %4.0f%%  %4.0f%%  %4.0f%% |  %4.0f%% %4.0f%%\n", kv.first, mean(kv.second.c), rms(kv.second.c), mean(kv.second.p), rms(kv.second.p),
		            100.0 * a[1] / a[0], 100.0 * a[2] / a[0], 100.0 * a[3] / a[0], 100.0 * a[4] / a[0], 100.0 * a[5] / a[0]); }
}
