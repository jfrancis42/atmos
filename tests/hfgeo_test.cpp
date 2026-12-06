// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfgeo_test.cpp — unit tests for hfsim/hfgeo.hpp (atmos flavor 2).
// build: make hfgeo_test (in tests/)   run: ./hfgeo_test   (exit 0 = pass)
#include "hfsim/hfgeo.hpp"
#include <cstdio>
#include <cmath>
using namespace hfsim;
static int oks = 0, fails = 0;
static void chk(const char *what, bool ok) { if (ok) oks++; else { fails++; std::printf("FAIL %s\n", what); } }
static bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

int main()
{
	// --- great-circle distance against exact references ---
	chk("quarter equator (0,0)->(0,90) ~ 10008 km", near(gc_distance_km(0, 0, 0, 90), 10007.5, 5));
	chk("half equator (0,0)->(0,180) ~ 20015 km", near(gc_distance_km(0, 0, 0, 180), 20015, 10));
	chk("to the pole (0,0)->(90,0) ~ 10008 km", near(gc_distance_km(0, 0, 90, 0), 10007.5, 5));
	chk("same point = 0", near(gc_distance_km(40, -105, 40, -105), 0, 1e-6));
	// Denver -> London ~ 7480 km (reference)
	chk("Denver->London ~ 7480 km", near(gc_distance_km(39.74, -104.99, 51.51, -0.13), 7500, 120));

	// --- bearing ---
	chk("(0,0)->(0,90) bearing = 90 (due east)", near(gc_bearing_deg(0, 0, 0, 90), 90, 0.5));
	chk("(0,0)->(90,0) bearing = 0 (due north)", near(gc_bearing_deg(0, 0, 90, 0), 0, 0.5));
	chk("(0,0)->(0,-90) bearing = 270 (due west)", near(gc_bearing_deg(0, 0, 0, -90), 270, 0.5));

	// --- midpoint ---
	double ml, mo; gc_midpoint(0, 0, 0, 90, ml, mo);
	chk("midpoint of (0,0)-(0,90) ~ (0,45)", near(ml, 0, 0.5) && near(mo, 45, 0.5));

	// --- solar geometry (equinox, UT noon: subsolar ~ 0N,0E) ---
	const int doy = 80;             // ~ Mar 21 (equinox)
	SubSolar s = subsolar(doy, 12.0);
	chk("equinox UT-noon subsolar near (0,0)", near(s.lat, 0, 2.0) && near(s.lon, 0, 3.0));
	chk("sun overhead at the subsolar point", solar_elevation_deg(s.lat, s.lon, doy, 12.0) > 85.0);
	chk("daytime at (0,0) at UT noon", is_daytime(0, 0, doy, 12.0));
	chk("night on the far side (0,180) at UT noon", !is_daytime(0, 180, doy, 12.0));
	chk("terminator ~90 deg away is grey-line", near_greyline(0, 90, doy, 12.0, 8.0));
	// subsolar sweeps ~15 deg/hour westward
	SubSolar s2 = subsolar(doy, 13.0);
	chk("subsolar moves ~15 deg west per hour", near(s2.lon - s.lon, -15, 2.0) || near(s2.lon - s.lon + 360, -15, 2.0));

	// --- destination along a bearing ---
	double dl, dn; gc_destination(0, 0, 90, gc_distance_km(0, 0, 0, 90), dl, dn);
	chk("destination: 10008 km east of (0,0) is (0,90)", near(dl, 0, 0.01) && near(dn, 90, 0.01));
	{ // walking A's bearing for the full A->B distance lands on B (Denver -> London)
		const double d = gc_distance_km(39.74, -104.99, 51.5, -0.1), b = gc_bearing_deg(39.74, -104.99, 51.5, -0.1);
		gc_destination(39.74, -104.99, b, d, dl, dn);
		chk("destination: Denver + bearing/dist = London", near(dl, 51.5, 0.01) && near(dn, -0.1, 0.01));
		// the long path: bearing + 180 for (circumference - d) also lands on London
		gc_destination(39.74, -104.99, b + 180, kEarthCircumference_km - d, dl, dn);
		chk("destination: long path also lands on London", near(dl, 51.5, 0.05) && near(dn, -0.1, 0.05));
	}

	// --- geomagnetic latitude ---
	chk("geomag pole is at geomag lat 90", near(geomag_lat_deg(80.65, -72.68), 90, 0.01));
	chk("Denver geomag lat ~48-49 N", geomag_lat_deg(39.74, -104.99) > 47 && geomag_lat_deg(39.74, -104.99) < 50.5);

	// --- civil time ---
	int y, m, d; civil_from_days(days_from_civil(2026, 12, 6), y, m, d);
	chk("civil round trip 2026-12-06", y == 2026 && m == 12 && d == 6);
	chk("epoch day 0 = 1970-01-01", days_from_civil(1970, 1, 1) == 0);
	int doy2; double uh; utc_doy_hour(utc_seconds(2024, 12, 31, 18, 30), doy2, uh);
	chk("2024-12-31 is doy 366 (leap year), 18.5 h", doy2 == 366 && near(uh, 18.5, 1e-9));
	utc_doy_hour(utc_seconds(2026, 3, 20, 12, 0), doy2, uh);
	chk("2026-03-20 is doy 79", doy2 == 79 && near(uh, 12.0, 1e-9));
	// Denver: daytime at 19 UTC (noon MST), night at 07 UTC (midnight MST), December
	chk("Denver day at 19 UTC Dec", solar_elevation_at(39.74, -104.99, utc_seconds(2026, 12, 6, 19)) > 20);
	chk("Denver night at 07 UTC Dec", solar_elevation_at(39.74, -104.99, utc_seconds(2026, 12, 6, 7)) < -40);

	std::printf("%d ok, %d failed\n", oks, fails);
	return fails ? 1 : 0;
}
