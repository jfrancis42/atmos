// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfgeo.hpp (atmos flavor-2 WIP, git-excluded under design/): the GEOMETRY that per-station-pair HF
// propagation is built on — great-circle distance & bearing between two lat/lon, and the solar geometry
// (subsolar point, solar elevation at a place/time, day/night, distance to the terminator) that drives
// D-layer absorption, the grey-line enhancement, and NVIS/day-night mode gating.
//
// Pure math, no deps, header-only, namespace hfsim — matches the rest of atmos so it can graduate into
// include/hfsim/ when flavor 2 is built for real. It deliberately stops at geometry: the propagation model
// (MUF/LUF, layer critical frequencies, path loss, fading per mode) that CONSUMES this geometry is the
// physics-judgement part and is only sketched in the design notes, not implemented here yet.
#pragma once
#include <cmath>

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

}  // namespace hfsim
