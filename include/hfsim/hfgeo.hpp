// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfgeo.hpp (atmos flavor 2, work in progress): the GEOMETRY that per-station-pair HF
// propagation is built on — great-circle distance & bearing between two lat/lon, and the solar geometry
// (subsolar point, solar elevation at a place/time, day/night, distance to the terminator) that drives
// D-layer absorption, the grey-line enhancement, and NVIS/day-night mode gating.
//
// Pure math, no deps, header-only, namespace hfsim. It deliberately stops at geometry: the propagation
// model that consumes it (layers, MUF, absorption, link budget) is hfprop.hpp.
#pragma once
#include <cmath>
#include <cstdint>

namespace hfsim {

// ---- angles ----
inline double deg2rad(double d) { return d * M_PI / 180.0; }
inline double rad2deg(double r) { return r * 180.0 / M_PI; }
constexpr double kEarthR_km = 6371.0088;   // mean Earth radius

// ---- great-circle: distance (km) and initial bearing (deg, 0=N, clockwise) ----
inline double gc_distance_km(double lat1, double lon1, double lat2, double lon2)
{
	const double p1 = deg2rad(lat1), p2 = deg2rad(lat2);
	const double dp = deg2rad(lat2 - lat1), dl = deg2rad(lon2 - lon1);
	const double a = std::sin(dp / 2) * std::sin(dp / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
	return kEarthR_km * 2.0 * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
}
inline double gc_bearing_deg(double lat1, double lon1, double lat2, double lon2)
{
	const double p1 = deg2rad(lat1), p2 = deg2rad(lat2), dl = deg2rad(lon2 - lon1);
	const double y = std::sin(dl) * std::cos(p2);
	const double x = std::cos(p1) * std::sin(p2) - std::sin(p1) * std::cos(p2) * std::cos(dl);
	double b = rad2deg(std::atan2(y, x));
	return b < 0 ? b + 360.0 : b;
}

// ---- solar geometry ----
// Subsolar point (the lat/lon where the sun is overhead) at a UTC instant. ut_hours = fractional UTC hour
// of day (0..24); doy = day of year (1..366). A low-order NOAA-style approximation: good to a fraction of
// a degree, plenty for propagation gating (D-layer / grey-line / day-night), not for navigation.
struct SubSolar { double lat, lon; };
inline SubSolar subsolar(int doy, double ut_hours)
{
	// Solar declination (deg): Cooper's approximation, zero at the equinoxes (doy ~81/264), +/-23.44 at the
	// solstices. Good to <1 deg — ample for D-layer / grey-line / day-night gating.
	const double decl = 23.44 * std::sin(deg2rad(360.0 / 365.0 * (doy - 81)));
	// Subsolar longitude: the sun is over ~0 deg at UT solar noon and sweeps 15 deg/hour westward. The
	// equation of time (+/-~15 min ~ +/-4 deg) is ignored on purpose; it does not matter for propagation gating.
	double lon = -(ut_hours - 12.0) * 15.0;
	while (lon > 180) lon -= 360;
	while (lon < -180) lon += 360;
	return {decl, lon};
}
// Solar elevation (deg above the horizon) at a place/time. >0 day, <0 night; ~0 is the terminator.
inline double solar_elevation_deg(double lat, double lon, int doy, double ut_hours)
{
	const SubSolar s = subsolar(doy, ut_hours);
	const double c = gc_distance_km(lat, lon, s.lat, s.lon) / kEarthR_km;        // angular distance to the subsolar point (rad)
	return 90.0 - rad2deg(c);                                                    // elevation = 90 - zenith angle
}
inline bool is_daytime(double lat, double lon, int doy, double ut_hours) { return solar_elevation_deg(lat, lon, doy, ut_hours) > 0.0; }
// Near the grey line: the point is within `band` degrees of the terminator (|elevation| small) — where
// D-layer absorption collapses and low-band long paths open briefly.
inline bool near_greyline(double lat, double lon, int doy, double ut_hours, double band_deg = 6.0)
{
	return std::fabs(solar_elevation_deg(lat, lon, doy, ut_hours)) <= band_deg;
}
// Midpoint of the great-circle path (for evaluating the ionosphere "where the hop reflects").
inline void gc_midpoint(double lat1, double lon1, double lat2, double lon2, double &mlat, double &mlon)
{
	const double p1 = deg2rad(lat1), p2 = deg2rad(lat2), l1 = deg2rad(lon1), dl = deg2rad(lon2 - lon1);
	const double bx = std::cos(p2) * std::cos(dl), by = std::cos(p2) * std::sin(dl);
	mlat = rad2deg(std::atan2(std::sin(p1) + std::sin(p2), std::sqrt((std::cos(p1) + bx) * (std::cos(p1) + bx) + by * by)));
	mlon = rad2deg(l1 + std::atan2(by, std::cos(p1) + bx));
}

// Point reached by travelling `dist_km` along the great circle that leaves (lat,lon) on initial bearing
// `brg_deg`. Walking a path this way (from A, on A's bearing) covers both the short path (bearing to B) and
// the long path (that bearing + 180, for 2*pi*R - d km) with the same code.
inline void gc_destination(double lat, double lon, double brg_deg, double dist_km, double &olat, double &olon)
{
	const double p1 = deg2rad(lat), l1 = deg2rad(lon), b = deg2rad(brg_deg), a = dist_km / kEarthR_km;
	const double p2 = std::asin(std::sin(p1) * std::cos(a) + std::cos(p1) * std::sin(a) * std::cos(b));
	const double l2 = l1 + std::atan2(std::sin(b) * std::sin(a) * std::cos(p1), std::cos(a) - std::sin(p1) * std::sin(p2));
	olat = rad2deg(p2);
	olon = rad2deg(l2);
	while (olon > 180) olon -= 360;
	while (olon < -180) olon += 360;
}
constexpr double kEarthCircumference_km = 2.0 * M_PI * kEarthR_km;

// Geomagnetic (centred-dipole) latitude. Dipole north pole at 80.65 N, 72.68 W (IGRF-13, epoch 2020) —
// close enough for auroral-oval and storm-effect gating, which is all it is used for.
inline double geomag_lat_deg(double lat, double lon)
{
	const double pl = deg2rad(80.65), pn = deg2rad(-72.68), p = deg2rad(lat), l = deg2rad(lon);
	return rad2deg(std::asin(std::sin(p) * std::sin(pl) + std::cos(p) * std::cos(pl) * std::cos(l - pn)));
}

// ---- UTC time (seconds since the Unix epoch, UTC) -> civil date, day of year, fractional UT hour ----
// Howard Hinnant's days_from_civil / civil_from_days (public domain), proleptic Gregorian.
inline int64_t days_from_civil(int y, int m, int d)
{
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = unsigned(y - era * 400);
	const unsigned doy = (153 * unsigned(m + (m > 2 ? -3 : 9)) + 2) / 5 + unsigned(d) - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + int64_t(doe) - 719468;
}
inline void civil_from_days(int64_t z, int &y, int &m, int &d)
{
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = unsigned(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	d = int(doy - (153 * mp + 2) / 5 + 1);
	m = int(mp < 10 ? mp + 3 : mp - 9);
	y = int(int64_t(yoe) + era * 400 + (m <= 2));
}
// UTC seconds since the epoch for a civil UTC date/time.
inline double utc_seconds(int y, int mo, int d, int h = 0, int mi = 0, double s = 0)
{
	return double(days_from_civil(y, mo, d)) * 86400.0 + h * 3600.0 + mi * 60.0 + s;
}
// Day of year (1..366) and fractional UT hour for a UTC instant.
inline void utc_doy_hour(double t_utc, int &doy, double &ut_hours)
{
	const double days = std::floor(t_utc / 86400.0);
	int y, m, d; civil_from_days(int64_t(days), y, m, d);
	doy = int(int64_t(days) - days_from_civil(y, 1, 1)) + 1;
	ut_hours = (t_utc - days * 86400.0) / 3600.0;
}
// Solar elevation at a place for a UTC instant (seconds since the epoch).
inline double solar_elevation_at(double lat, double lon, double t_utc)
{
	int doy; double h; utc_doy_hour(t_utc, doy, h);
	return solar_elevation_deg(lat, lon, doy, h);
}

}  // namespace hfsim
