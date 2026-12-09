// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfsim/ccir.hpp — the CCIR numerical maps of foF2 and M(3000)F2 (CCIR Report 340, the monthly-median
// climatology behind IRI, ITU-R P.1239 and VOACAP), evaluated anywhere on Earth at any hour, month and
// 12-month smoothed sunspot number R12.
//
// Method (Jones & Gallet 1962/1965, as specified in CCIR Report 340 and ITU-R P.1239):
//   value(T, modip, lat, lon) = sum_j U_j(T) G_j(modip, lat, lon)
//   U_j(T) = a_j0 + sum_k [ a_j(2k-1) sin(kT) + a_j(2k) cos(kT) ],   T = 15 UT - 180 degrees
//   G_j    = sin^n(modip) and cos^m(lat) sin^n(modip) {cos, sin}(m lon), ordered by the map's index table
//   a      = linear in R12 between the R12 = 0 and R12 = 100 sets, R12 limited to 0..150 (CCIR's guidance:
//            foF2 stops following R12 above ~150)
// modip is the modified dip latitude atan(I / sqrt(cos lat)), I the magnetic dip at 300 km, from the
// sixth-degree field model the maps were built with (the one in the VOACAP distribution); using a
// modern field would mis-place the maps' magnetic features slightly.
//
// The coefficients come from the VOACAP distribution (NTIA/ITS, U.S. Government work, not subject to
// copyright in the U.S.), generated into ccir_maps.hpp by tools/gen_ccir.py. This file is our own
// implementation of the published method; the evaluation was checked against VOACAP's own routines
// (tests/ccir_test.cpp holds reference values).
//
// Between months the maps are interpolated linearly from mid-month to mid-month, so the climatology
// changes smoothly through the year instead of jumping on the 1st.
#pragma once
#include <cmath>
#include "ccir_maps.hpp"

namespace hfsim {
namespace ccir {

// Magnetic field at (lat, east lon, 300 km), a degree-6 spherical-harmonic model (gauss), returned as
// the modified dip in radians.
inline double modip_rad(double lat_rad, double elon_rad)
{
	// Schmidt-normalised Gauss coefficients g(n,m), h(n,m), n = 1..6 (index [n][m]); the associated
	// Legendre functions follow the Schmidt recursion P(n,m) = cos(theta) P(n-1,m) - K P(n-2,m) with
	// K = ((n-1)^2 - m^2) / ((2n-1)(2n-3)).
	static const double G[7][7] = {
		{0, 0, 0, 0, 0, 0, 0},
		{.304112, .021474, 0, 0, 0, 0, 0},
		{.024035, -.051253, -.013381, 0, 0, 0, 0},
		{-.031518, .062130, -.024898, -.006496, 0, 0, 0},
		{-.041794, -.045298, -.021795, .007008, -.002044, 0, 0},
		{.016256, -.034407, -.019447, -.000608, .002775, .000697, 0},
		{-.019523, -.004853, .003212, .021413, .001051, .000227, .001115}};
	static const double H[7][7] = {
		{0, 0, 0, 0, 0, 0, 0},
		{0, -.057989, 0, 0, 0, 0, 0},
		{0, .033124, -.001579, 0, 0, 0, 0},
		{0, .014870, -.004075, .00021, 0, 0, 0},
		{0, -.011825, .010006, .00043, .001385, 0, 0},
		{0, -.000796, -.002, .004597, .002421, -.001218, 0},
		{0, -.005758, -.008735, -.003406, -.000118, -.001116, -.000325}};
	const double kPoleClamp = 1.56905124;   // 89.9 degrees: the field formulas divide by cos(lat)
	double lat = lat_rad, lon = elon_rad;
	if (lat > kPoleClamp) { lat = kPoleClamp; lon = 0; }
	if (lat < -kPoleClamp) { lat = -kPoleClamp; lon = 0; }
	const double ar = 6371200.0 / (6371200.0 + 300000.0);
	const double c = std::sin(lat), s = std::cos(lat);   // cos and sin of the colatitude
	double P[7][7] = {}, DP[7][7] = {};
	P[0][0] = 1;
	double sp[7], cp[7], aor[7];
	sp[0] = 0; cp[0] = 1;
	sp[1] = std::sin(lon); cp[1] = std::cos(lon);
	for (int m = 2; m < 7; m++) { sp[m] = sp[1] * cp[m - 1] + cp[1] * sp[m - 1]; cp[m] = cp[1] * cp[m - 1] - sp[1] * sp[m - 1]; }
	aor[0] = ar * ar;
	for (int n = 1; n < 7; n++) aor[n] = ar * aor[n - 1];   // aor[n] = (a/r)^(n+2)
	double bv = 0, bn = 0, bphi = 0;
	for (int n = 1; n < 7; n++) {
		double sumr = 0, sumt = 0, sump = 0;
		for (int m = 0; m <= n; m++) {
			if (m == n) {
				P[n][n] = s * P[n - 1][n - 1];
				DP[n][n] = s * DP[n - 1][n - 1] + c * P[n - 1][n - 1];
			} else if (n == 1) {
				P[1][0] = c; DP[1][0] = -s;
			} else {
				const double ct = double((n - 1) * (n - 1) - m * m) / double((2 * n - 1) * (2 * n - 3));
				P[n][m] = c * P[n - 1][m] - ct * P[n - 2][m];
				DP[n][m] = c * DP[n - 1][m] - s * P[n - 1][m] - ct * DP[n - 2][m];
			}
			const double ts = G[n][m] * cp[m] + H[n][m] * sp[m];
			sumr += P[n][m] * ts;
			sumt += DP[n][m] * ts;
			sump += m * P[n][m] * (-G[n][m] * sp[m] + H[n][m] * cp[m]);
		}
		bv += aor[n] * (n + 1) * sumr;
		bn -= aor[n] * sumt;
		bphi -= aor[n] * sump;
	}
	const double up = -bv, north = bn, east = -bphi / s;
	const double horiz = std::sqrt(north * north + east * east);
	const double dip = std::atan(-up / horiz);
	double gob = std::cos(lat);
	if (gob <= 1e-6) gob = 1e-6;
	return std::atan(dip / std::sqrt(gob));
}

namespace detail {
// One Jones & Gallet map: coefficient block X (Fortran order, I time coefficients x J geographic
// functions x 2 sunspot levels), its index table kim[9] (last function index of longitude order 0..8).
inline double eval_map(const float *X, int I, int J, const int kim[9], double r12, double t_rad,
                       double modip, double lat, double elon)
{
	double g[80];
	const double sx = std::sin(modip);
	g[0] = 1;
	for (int k = 1; k <= kim[0]; k++) g[k] = sx * g[k - 1];
	const double cl = std::cos(lat);
	double cx = 1;
	for (int m = 1; m <= 8; m++) {
		if (kim[m] - kim[m - 1] == 0) break;
		cx *= cl;
		const int base = kim[m - 1] + 1;
		g[base] = cx * std::cos(m * elon);
		g[base + 1] = cx * std::sin(m * elon);
		for (int k = base + 2; k + 1 <= kim[m]; k += 2) { g[k] = sx * g[k - 2]; g[k + 1] = sx * g[k - 1]; }
	}
	const int H = (I - 1) / 2;
	double sn[8], cs[8];
	for (int k = 1; k <= H; k++) { sn[k] = std::sin(k * t_rad); cs[k] = std::cos(k * t_rad); }
	const double w0 = (100.0 - r12) / 100.0, w1 = r12 / 100.0;
	double v = 0;
	for (int j = 0; j < J; j++) {
		const float *a0 = X + I * j, *a1 = X + I * (j + J);
		double u = w0 * a0[0] + w1 * a1[0];
		for (int k = 1; k <= H; k++)
			u += sn[k] * (w0 * a0[2 * k - 1] + w1 * a1[2 * k - 1]) + cs[k] * (w0 * a0[2 * k] + w1 * a1[2 * k]);
		v += u * g[j];
	}
	return v;
}
const int kF2Kim[9] = {11, 35, 53, 63, 67, 69, 71, 73, 75};   // 76 functions, 6 harmonics (13 coefficients)
const int kM3Kim[9] = {6, 22, 34, 40, 44, 46, 48, 48, 48};    // 49 functions, 4 harmonics (9 coefficients)

// Month weights: interpolate linearly between mid-month maps. doy 1..366, returns month indices 0..11.
inline void month_weights(int doy, double frac_day, int &m0, int &m1, double &w1)
{
	static const double mid[12] = {15.5, 45, 74.5, 105, 135.5, 166, 196.5, 227.5, 258, 288.5, 319, 349.5};
	const double d = doy - 1 + frac_day;   // 0-based day of year
	int k = 0;
	while (k < 12 && d >= mid[k]) k++;
	if (k == 0) { m0 = 11; m1 = 0; w1 = (d + 365 - mid[11]) / (mid[0] + 365 - mid[11]); return; }
	if (k == 12) { m0 = 11; m1 = 0; w1 = (d - mid[11]) / (mid[0] + 365 - mid[11]); return; }
	m0 = k - 1; m1 = k; w1 = (d - mid[k - 1]) / (mid[k] - mid[k - 1]);
}
}  // namespace detail

// Monthly-median foF2 (MHz) and M(3000)F2 at a place and time.
//   lat, lon: degrees (east positive); ut_h: universal time, hours; doy: day of year 1..366;
//   r12: 12-month smoothed sunspot number on the scale the maps use (the original Zurich/v1 scale).
struct F2Values { double foF2 = 0, m3000 = 0; };
// Which foF2 coefficient set: CCIR (Report 340, 1967) or URSI-88 (Rush et al. 1989). M(3000)F2 is CCIR
// in both cases (URSI-88 replaced only the foF2 maps).
enum class F2Maps { Ccir, Ursi };
inline F2Values f2(double lat_deg, double lon_deg, int doy, double ut_h, double r12, F2Maps maps = F2Maps::Ccir)
{
	const double d2r = M_PI / 180.0;
	const double lat = lat_deg * d2r;
	double elon = std::fmod(lon_deg, 360.0);
	if (elon < 0) elon += 360.0;
	elon *= d2r;
	const double R = r12 < 0 ? 0 : (r12 > 150 ? 150 : r12);
	const double t = (15.0 * ut_h - 180.0) * d2r;
	const double md = modip_rad(lat, elon);
	int m0, m1; double w1;
	detail::month_weights(doy, ut_h / 24.0, m0, m1, w1);
	F2Values a, b, out;
	const float (*F)[13 * 76 * 2] = maps == F2Maps::Ursi ? ccir_data::kF2Ursi : ccir_data::kF2;
	a.foF2 = detail::eval_map(F[m0], 13, 76, detail::kF2Kim, R, t, md, lat, elon);
	b.foF2 = detail::eval_map(F[m1], 13, 76, detail::kF2Kim, R, t, md, lat, elon);
	a.m3000 = detail::eval_map(ccir_data::kM3[m0], 9, 49, detail::kM3Kim, R, t, md, lat, elon);
	b.m3000 = detail::eval_map(ccir_data::kM3[m1], 9, 49, detail::kM3Kim, R, t, md, lat, elon);
	out.foF2 = a.foF2 + (b.foF2 - a.foF2) * w1;
	out.m3000 = a.m3000 + (b.m3000 - a.m3000) * w1;
	return out;
}

}  // namespace ccir
}  // namespace hfsim
