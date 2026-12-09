// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// ccir_test — the CCIR foF2 / M(3000)F2 maps (hfsim/ccir.hpp) and the live ionosonde correction in the
// propagation model (hfsim/hfprop.hpp, ParametricIono::correction()).
//
// The reference values were produced by VOACAP's own routines (MAGVAR, VIRTIM, VERSY from the voacapl
// distribution, compiled with gfortran) on the same coefficient files, for single months (no month
// interpolation). Over a 2,592-point global grid the implementation agreed to 0.00014 MHz in foF2 and
// 0.00001 in M(3000)F2 (float precision); a sample of those points is checked here.
#include "hfsim/hfprop.hpp"
#include <cstdio>
#include <cmath>
using namespace hfsim;
using namespace hfsim::prop;

static int fails = 0, oks = 0;
static void chk(const char *what, bool ok) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); (ok ? oks : fails)++; }

int main()
{
	struct Ref { int month; double ssn, ut; int lat, lon; double foF2, m3000; };
	const Ref refs[] = {
		{1, 0, 1.5, -80, 0, 4.77416, 3.19257},   {1, 60, 1.5, -80, 30, 5.27861, 2.84566},
		{1, 150, 1.5, -80, 60, 6.32583, 2.36520}, {7, 0, 1.5, -80, 90, 2.11213, 3.25861},
		{1, 0, 13.5, -40, 0, 6.33145, 2.96212},   {1, 0, 13.5, 0, 0, 8.31885, 2.53975},
		{1, 0, 13.5, 40, 0, 5.65659, 3.64418},    {1, 0, 19.5, 60, 0, 2.15122, 3.22869},
		{1, 60, 13.5, 0, 0, 10.05463, 2.36302},
		{7, 150, 13.5, -40, 240, 3.85977, 2.86669},
		{7, 150, 13.5, -40, 270, 7.01982, 3.22604},
		{7, 150, 13.5, -40, 300, 9.66359, 3.42917},
		{7, 150, 13.5, 40, 240, 5.54312, 2.65528}
	};
	const double d2r = M_PI / 180;
	double worst_f = 0, worst_m = 0;
	for (const Ref &r : refs) {
		const double la = r.lat * d2r, lo = r.lon * d2r, t = (15.0 * r.ut - 180) * d2r;
		const double md = ccir::modip_rad(la, lo);
		const double f = ccir::detail::eval_map(ccir_data::kF2[r.month - 1], 13, 76, ccir::detail::kF2Kim, r.ssn, t, md, la, lo);
		const double m = ccir::detail::eval_map(ccir_data::kM3[r.month - 1], 9, 49, ccir::detail::kM3Kim, r.ssn, t, md, la, lo);
		worst_f = std::fmax(worst_f, std::fabs(f - r.foF2)); worst_m = std::fmax(worst_m, std::fabs(m - r.m3000));
	}
	chk("foF2 matches VOACAP's routines to 0.001 MHz", worst_f < 0.001);
	chk("M(3000)F2 matches VOACAP's routines to 0.0001", worst_m < 0.0001);

	// Month interpolation is continuous across a month boundary (mid-month to mid-month).
	{
		const ccir::F2Values a = ccir::f2(39.4, -104.75, 334, 23.99, 70), b = ccir::f2(39.4, -104.75, 335, 0.0, 70);
		chk("no jump across Nov 30 -> Dec 1", std::fabs(a.foF2 - b.foF2) < 0.05);
		const ccir::F2Values y0 = ccir::f2(39.4, -104.75, 365, 23.99, 70), y1 = ccir::f2(39.4, -104.75, 1, 0.0, 70);
		chk("no jump across Dec 31 -> Jan 1", std::fabs(y0.foF2 - y1.foF2) < 0.05);
	}
	// R12 is limited to 150.
	chk("R12 above 150 = R12 150", ccir::f2(10, 10, 100, 12, 150).foF2 == ccir::f2(10, 10, 100, 12, 250).foF2);

	// Live correction.
	const double t0 = utc_seconds(2026, 12, 9, 17);
	Drivers base; base.sfi = 120;
	ParametricIono clim(base);
	const double here = clim.foF2(50.1, 4.6, t0);   // Dourbes, Belgium
	auto obs = std::make_shared<IonoObsSet>();
	IonoObs o; o.code = "DB049"; o.name = "Dourbes"; o.lat = 50.1; o.lon = 4.6; o.t = t0; o.foF2 = here * 1.3; o.conf = 1;
	obs->push_back(o);
	Drivers live = base; live.obs = obs;
	ParametricIono io(live);
	const double at = io.foF2(50.1, 4.6, t0);
	chk("at the ionosonde the model follows the measurement (80 % with prior 0.25)", std::fabs(std::log(at / here) - 0.8 * std::log(1.3)) < 1e-6);
	chk("300 km away most of the correction remains", io.foF2(52.8, 4.6, t0) / clim.foF2(52.8, 4.6, t0) > 1.2);
	chk("3000 km away the climatology is untouched", std::fabs(io.foF2(39.4, -104.75, t0) / clim.foF2(39.4, -104.75, t0) - 1) < 1e-6);
	chk("6 h later the correction has faded below 5 %", io.foF2(50.1, 4.6, t0 + 6 * 3600) / clim.foF2(50.1, 4.6, t0 + 6 * 3600) < 1.05);
	{
		const ParametricIono::Correction c = io.correction(50.4, 4.6, t0);
		chk("the correction names the station that drives it", c.nearest && c.nearest->code == "DB049" && c.nearest_km < 40);
	}
	{   // a copy of the model (the server copies Drivers/Model) keeps the correction
		ParametricIono cp = io;
		chk("a copied model applies the same correction", cp.foF2(50.1, 4.6, t0) == at);
	}
	{   // a storm: the measurement already contains it, so the storm factor only applies to the rest
		Drivers ls = live; ls.kp = 8; ParametricIono ios(ls);
		Drivers cs = base; cs.kp = 8; ParametricIono cls(cs);
		const double r_live = ios.foF2(50.1, 4.6, t0) / io.foF2(50.1, 4.6, t0);
		const double r_clim = cls.foF2(50.1, 4.6, t0) / clim.foF2(50.1, 4.6, t0);
		chk("near a fresh measurement the storm factor is mostly withheld", r_live > r_clim && r_live < 1.0);
	}
	{   // unusable measurements are ignored
		auto bad = std::make_shared<IonoObsSet>();
		IonoObs b = o; b.foF2 = 0; bad->push_back(b);
		IonoObs c = o; c.conf = 0; bad->push_back(c);
		Drivers lb = base; lb.obs = bad; ParametricIono iob(lb);
		chk("zero foF2 or zero confidence is ignored", iob.foF2(50.1, 4.6, t0) == here);
	}
	std::printf("%d ok, %d failed\n", oks, fails);
	return fails ? 1 : 0;
}
