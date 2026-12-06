// hfgeo_test.cpp — standalone test for hfgeo.hpp (atmos flavor-2 WIP).
// build: g++ -std=c++17 -O2 -I . hfgeo_test.cpp -o hfgeo_test && ./hfgeo_test
#include "hfgeo.hpp"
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

	std::printf("%d ok, %d failed\n", oks, fails);
	return fails ? 1 : 0;
}
