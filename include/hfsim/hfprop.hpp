// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfprop.hpp (atmos flavor 2, work in progress): per-station-pair HF PROPAGATION. Given two stations
// (lat/lon, ITU-R P.372 man-made noise category, antenna, TX power), one 3 kHz segment centred anywhere in
// 1-30 MHz, a UTC instant and the space-weather drivers (SFI / sunspot number / Kp, with optional foF2,
// foE, hmF2, foEs, MUF(3000) overrides), it decides which propagation modes exist — ground wave, NVIS,
// 1E, sporadic-E, n-hop F2 on the short and the long path, a chordal (ducted) long-haul variant, grey-line
// enhancement, auroral degradation — closes a link budget for each, and turns the result into an
// hfsim::Channel that the existing per-sample DSP (hfchan.hpp / hfstream.hpp, UNCHANGED) consumes.
//
// THIS IS AN APPROXIMATION, NOT IRI AND NOT VOACAP. The ionosphere is, by default, the CCIR numerical
// maps of foF2 and M(3000)F2 (the climatology inside IRI and VOACAP; hfsim/ccir.hpp) driven by R12, with
// live ionosonde corrections when the server has them (IonoObs below); the older hand-fitted model is kept
// as IonoModel::Parametric. The loss terms follow the structure of ITU-R P.533 (free-space loss + D-layer absorption +
// above-MUF loss + ground-reflection loss + an empirical excess-loss term) with simplified inputs. Expect
// it to get the qualitative band behaviour right (what is open, roughly when, roughly how strong) and the
// absolute levels within ~10 dB on a good day. Every formula below cites where it came from, and says so
// when a number was hand-fitted rather than published. docs/propagation.md has the full discussion.
//
// Units: frequencies in kHz at the API (the owner's convention) and MHz inside the physics; distances km;
// angles degrees; powers dBm; time = UTC seconds since the Unix epoch.
#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "hfsim/ccir.hpp"
#include "hfsim/hfchan.hpp"
#include "hfsim/hfgeo.hpp"
#include "hfsim/hfnoise.hpp"

namespace hfsim {
namespace prop {

// =====================================================================================================
// Inputs
// =====================================================================================================

// One ionosonde measurement (e.g. from prop.kc2g.com, which relays the GIRO network): where, when, and
// how much to trust it. The model turns each into a correction factor against its own climatology at that
// place and time, and spreads the factors to nearby control points (see ParametricIono::correction()).
struct IonoObs {
	std::string code, name;   // URSI station code (e.g. "BC840") and a readable name
	double lat = 0, lon = 0;  // degrees, east positive
	double t = 0;             // measurement time, UTC seconds
	double foF2 = 0;          // MHz (<= 0: unusable)
	double m3000 = 0;         // M(3000)F2 (<= 0: not given)
	double conf = 1;          // 0..1, the autoscaling confidence (KC2G "cs" / 100)
};
using IonoObsSet = std::vector<IonoObs>;

// Which ionosphere climatology to use. Ccir (default): the CCIR Report 340 maps. Parametric: atmos's
// original hand-fitted model (kept for comparison and for reproducing results made with atmos < 2.0).
enum class IonoModel { Ccir, Ursi, Parametric };

// Space-weather drivers. Negative / zero override fields mean "use the model".
struct Drivers {
	IonoModel model = IonoModel::Ccir;
	double sfi = 120;       // 10.7 cm solar flux (sfu)
	double ssn = -1;        // smoothed sunspot number R12; < 0 => derived from sfi (ITU-R P.371 relation)
	double kp = 2;          // planetary K index 0..9
	// Optional overrides (all <= 0 => model). Each applies everywhere (a single global value): they are for
	// reproducible tests and "the ionosonde says X right now", not for maps.
	double foF2_mhz = 0;    // F2 critical frequency
	double foE_mhz = 0;     // E critical frequency
	double hmF2_km = 0;     // F2 peak height (used as the mirror height for hop geometry)
	double foEs_mhz = 0;    // sporadic-E: > 0 => an Es layer of this foEs exists everywhere (deterministic)
	double muf3000_mhz = 0; // MUF(3000)F2; > 0 => foF2 = muf3000 / M(3000)F2 everywhere
	double m3000 = 0;       // M(3000)F2 factor (MUF(3000) / foF2); > 0 => this value everywhere, <= 0 => the
	                        // CCIR map (IonoModel::Ccir) or the textbook 3.0 (IonoModel::Parametric)
	// Live ionosonde measurements (null or empty => climatology only). Shared, so copying Drivers is cheap.
	std::shared_ptr<const IonoObsSet> obs;
	double obs_radius_km = 1000;   // a measurement's influence falls off as exp(-(d / radius)^2)
	double obs_tau_s = 7200;       // ... and as exp(-|t - t_obs| / tau): old news fades, and a simulated
	                               // time far from the measurements gets the climatology alone
	double obs_prior = 0.25;       // weight of the climatology against the measurements' total weight
	// Sporadic-E random patch field (used only when foEs_mhz <= 0). es_random = false => no Es at all.
	bool es_random = true;
	uint64_t es_seed = 1;
	// Real stations against the model's ideal ones: a loss taken off every received signal (feedline, ground,
	// compromise antennas, the gap between a P.372 noise category and a real house). 0 here, the model as
	// derived; atmos-server and proptable default to 20 dB: the +8 to +11 dB measured against ~150 million
	// WSPR spots (docs/propagation.md, Validation), raised by ear (WSPR medians count only decoded spots).
	double station_loss_db = 0;

	// R12 from SFI when not given: R = sqrt(93918.4 + 1117.3 * SFI) - 406.37  (inverse of the ITU-R P.371
	// relation SFI = 63.7 + 0.728 R + 0.00089 R^2). Clamped at 0 (SFI < ~64).
	double r12() const {
		if (ssn >= 0) return ssn;
		const double r = std::sqrt(93918.4 + 1117.3 * sfi) - 406.37;
		return r > 0 ? r : 0;
	}
};

// Ionosphere state at one control point. The parametric model fills it; a fetched / assimilated source
// (ionosonde, prop.kc2g.com-style MUF maps, IRI) would fill the same struct.
struct IonoPoint {
	double foF2 = 0, foE = 0, hmF2 = 300, foEs = 0;   // MHz / km; foEs 0 = no Es here
	double m3000 = 3.0;
};

// Source of ionosphere state. ParametricIono implements it here. A FETCHED source (ionosonde / assimilated
// foF2 + MUF maps) is stage-2 work: it would implement this same interface, with a cache and a fallback to
// ParametricIono when the network is unavailable. Nothing in this header fetches anything.
struct IonoSource {
	virtual ~IonoSource() = default;
	virtual IonoPoint at(double lat, double lon, double t_utc) const = 0;
};

enum class AntennaType { Isotropic, Dipole, Vertical, Yagi, Loop };

// Parametric antenna: gain vs elevation (and azimuth, for the Yagi and an oriented dipole) from closed
// forms over "average ground" with a Fresnel ground reflection. Not NEC.
struct Antenna {
	AntennaType type = AntennaType::Dipole;
	double height_m = 10;        // height of the element (dipole/Yagi/loop centre; vertical: base height, 0 = ground-mounted)
	double gain_dbi = 7.0;       // Yagi only: free-space forward gain
	double fb_db = 20.0;         // Yagi only: front-to-back (floor of the azimuth pattern)
	double azimuth_deg = -1;     // Dipole: wire-axis bearing (< 0 => azimuth-averaged, the default).
	                             // Yagi: beam heading (< 0 => pointed at the far station on the short path).
	double efficiency_db = 0;    // extra loss (e.g. -2 for a vertical over few radials); added to everything

	static Antenna isotropic() { Antenna a; a.type = AntennaType::Isotropic; return a; }
	static Antenna dipole(double h_m = 10) { Antenna a; a.type = AntennaType::Dipole; a.height_m = h_m; return a; }
	static Antenna vertical(double base_m = 0) { Antenna a; a.type = AntennaType::Vertical; a.height_m = base_m; a.efficiency_db = -2.0; return a; }
	static Antenna yagi(double h_m = 15, double g_dbi = 7.0) { Antenna a; a.type = AntennaType::Yagi; a.height_m = h_m; a.gain_dbi = g_dbi; return a; }
	static Antenna loop(double h_m = 3) { Antenna a; a.type = AntennaType::Loop; a.height_m = h_m; a.efficiency_db = -3.0; return a; }
};

struct Station {
	std::string name;
	double lat = 0, lon = 0;
	NoiseFloor::Env noise = NoiseFloor::Residential;   // ITU-R P.372 man-made category (Business = city/industrial)
	Antenna ant;                                       // default: dipole at 10 m
	double tx_w = 100;                                 // default: 100 W
	double rx_nf_db = 10;                              // receiver noise figure (rarely matters on HF)
};

// =====================================================================================================
// Ionosphere: the parametric model
// =====================================================================================================

namespace detail {
inline double clamp01(double x) { return x < 0 ? 0 : (x > 1 ? 1 : x); }
inline double smoothstep(double a, double b, double x) { const double t = clamp01((x - a) / (b - a)); return t * t * (3 - 2 * t); }
inline double db10(double x) { return 10.0 * std::log10(x); }
inline double undb(double d) { return std::pow(10.0, d / 10.0); }
inline double cos_chi(double lat, double lon, double t) { return std::sin(deg2rad(solar_elevation_at(lat, lon, t))); }
// season weight: +1 at local midwinter, -1 at local midsummer (hemisphere-aware)
inline double winter_weight(double lat, double t) {
	int doy; double h; utc_doy_hour(t, doy, h);
	const double w = std::cos(2 * M_PI * (doy - 355) / 365.25);
	return lat >= 0 ? w : -w;
}
// deterministic hash -> [0,1) for the Es patch field (splitmix64)
inline double hash01(uint64_t x) {
	x += 0x9E3779B97F4A7C15ull; x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull; x ^= x >> 31;
	return double(x >> 11) * (1.0 / 9007199254740992.0);
}
}  // namespace detail

// ParametricIono — the ionosphere model (the name predates the CCIR maps; kept for API stability).
//
//  foF2 : IonoModel::Ccir (default) — the CCIR Report 340 monthly-median maps (hfsim/ccir.hpp), any place,
//         hour and month, linear in R12 up to 150. IonoModel::Parametric — atmos's original hand fit to
//         Boulder-like mid-latitude medians (noon ~5.5 MHz at R12=10 to ~10 at R12=150, winter anomaly,
//         pre-dawn ~2.6-5 MHz, day/night blend on the solar zenith angle one hour earlier, a crude
//         latitude shape). Either way Kp > 3 lowers foF2 by 4 %/Kp-step at geomagnetic latitudes over
//         35 deg (the negative storm phase, fully by 60 deg): the maps are quiet-time medians.
//         Then, when Drivers::obs holds live ionosonde measurements, the result is CORRECTED: each
//         measurement gives the ratio measured / modelled at its own place and time; a control point takes
//         the weighted mean of the log-ratios of the measurements near it in space and time, shrunk toward
//         no correction by Drivers::obs_prior (see correction()). A station with a good ionosonde within a
//         few hundred km therefore follows the measurement; one with none nearby keeps the climatology.
//  M(3000)F2 : the CCIR map (Ccir) or 3.0 (Parametric), Drivers::m3000 > 0 overrides; corrected like foF2
//         when measurements carry it (the correction is limited to +-20 %).
//  hmF2 : ITU-R P.533 (Bradley & Dudeney 1973): hmF2 = 1490 / (M(3000)F2 + dM) - 176 km,
//         dM = 0.18 / (x - 1.4) + 0.096 (R12 - 25) / 150, x = foF2 / foE (>= 1.7). Parametric keeps the
//         older Shimazaki form without dM (with M = 3 that is a constant 321 km).
//  foE  : Chapman-layer law as given by Davies ("Ionospheric Radio", 1990):
//           foE = 0.9 [ (180 + 1.44 R12) cos(chi) ]^0.25  MHz,   floored at 0.4 MHz at night.
//  foEs : sporadic-E as a random PATCH FIELD (see es_patch()).
struct ParametricIono : IonoSource {
	Drivers drv;
	// One usable measurement with its log-ratios against this model's climatology (computed once).
	struct Ref { const IonoObs *o; double lr_f, lr_m; double cx, cy, cz; };
	std::vector<Ref> refs;
	explicit ParametricIono(const Drivers &d = Drivers()) : drv(d) {
		if (!drv.obs) return;
		for (const IonoObs &o : *drv.obs) {
			if (!(o.foF2 > 0) || !(o.conf > 0)) continue;
			const double base = climate_foF2(o.lat, o.lon, o.t);
			if (!(base > 0)) continue;
			Ref r{&o, std::log(std::clamp(o.foF2 / base, 0.4, 2.5)), 0, 0, 0, 0};
			if (o.m3000 > 0) r.lr_m = std::log(std::clamp(o.m3000 / climate_m3000(o.lat, o.lon, o.t), 0.8, 1.25));
			unit(o.lat, o.lon, r.cx, r.cy, r.cz);
			refs.push_back(r);
		}
	}
	// refs point into *drv.obs, which is shared and immutable: a copy shares obs, so its refs stay valid.
	static void unit(double lat, double lon, double &x, double &y, double &z) {
		const double a = deg2rad(lat), b = deg2rad(lon);
		x = std::cos(a) * std::cos(b); y = std::cos(a) * std::sin(b); z = std::sin(a);
	}
	// The live correction at a point: multiplicative factors for foF2 and M(3000), the total measurement
	// weight (0 = none applies) and the most influential station. Weight of measurement i:
	//   w_i = conf_i * exp(-(d_i / radius)^2) * exp(-|t - t_i| / tau);  factor = exp(sum w_i lr_i / (prior + sum w_i))
	struct Correction { double f = 1, m = 1, weight = 0; const IonoObs *nearest = nullptr; double nearest_km = 0; };
	Correction correction(double lat, double lon, double t) const {
		Correction c;
		if (refs.empty()) return c;
		double x, y, z; unit(lat, lon, x, y, z);
		double sw = 0, sf = 0, sm = 0, swm = 0, best = 0;
		for (const Ref &r : refs) {
			const double d = 6371.0 * std::acos(std::clamp(x * r.cx + y * r.cy + z * r.cz, -1.0, 1.0));
			const double q = d / drv.obs_radius_km;
			if (q > 4) continue;
			const double w = r.o->conf * std::exp(-q * q) * std::exp(-std::fabs(t - r.o->t) / drv.obs_tau_s);
			if (w < 1e-6) continue;
			sw += w; sf += w * r.lr_f;
			if (r.o->m3000 > 0) { swm += w; sm += w * r.lr_m; }
			if (w > best) { best = w; c.nearest = r.o; c.nearest_km = d; }
		}
		if (sw <= 0) return c;
		c.weight = sw;
		c.f = std::exp(sf / (drv.obs_prior + sw));
		if (swm > 0) c.m = std::exp(sm / (drv.obs_prior + swm));
		return c;
	}
	// Climatology alone (no overrides, no storm, no live correction): the maps or the hand fit.
	double climate_foF2(double lat, double lon, double t) const {
		if (drv.model != IonoModel::Parametric) {
			int doy; double h; utc_doy_hour(t, doy, h);
			return ccir::f2(lat, lon, doy, h, drv.r12(), drv.model == IonoModel::Ursi ? ccir::F2Maps::Ursi : ccir::F2Maps::Ccir).foF2;
		}
		return parametric_foF2(lat, lon, t);
	}
	double climate_m3000(double lat, double lon, double t) const {
		if (drv.model != IonoModel::Parametric) {
			int doy; double h; utc_doy_hour(t, doy, h);
			return ccir::f2(lat, lon, doy, h, drv.r12()).m3000;
		}
		return 3.0;
	}

	double foE(double lat, double lon, double t) const {
		if (drv.foE_mhz > 0) return drv.foE_mhz;
		const double R = drv.r12(), c = detail::cos_chi(lat, lon, t);
		const double v = c > 0 ? 0.9 * std::pow((180.0 + 1.44 * R) * c, 0.25) : 0.0;
		return std::max(v, 0.4);
	}
	// atmos < 2.0 hand-fitted foF2 (IonoModel::Parametric), without the storm factor.
	double parametric_foF2(double lat, double lon, double t) const {
		const double R = std::min(drv.r12(), 160.0);
		// season: anomaly applies at mid latitudes (weight 1 between 25 and 60 deg, tapering outside)
		const double alat = std::fabs(lat);
		const double midw = detail::smoothstep(10, 25, alat) * (1 - detail::smoothstep(60, 75, alat));
		const double W = detail::winter_weight(lat, t) * midw;
		const double mean = 5.15 + 0.034 * R;               // annual-mean noon value (hand fit, see above)
		const double anom = 0.024 + 0.00098 * R;            // winter-anomaly amplitude (hand fit)
		const double fday = mean * (1 + anom * W);
		const double fnight = (2.4 + 0.018 * R) * (1 - 0.10 * W);
		const double c = detail::cos_chi(lat, lon, t - 3600.0);   // F2 lags the sun ~1 h
		const double w = detail::smoothstep(std::sin(deg2rad(-12.0)), std::sin(deg2rad(20.0)), c);
		double f = fnight + (fday - fnight) * w;
		// latitude shape (crude): equatorial-anomaly crests and the high-latitude fall-off
		f *= 1.0 + 0.25 * std::exp(-std::pow((alat - 15.0) / 12.0, 2.0)) * w - 0.20 * detail::smoothstep(55, 75, alat);
		return f;
	}
	// Geomagnetic storm (negative phase) at mid/high geomagnetic latitude: the maps are quiet-time medians.
	double storm_factor(double lat, double lon) const {
		const double ml = std::fabs(geomag_lat_deg(lat, lon));
		return 1.0 - 0.04 * std::max(0.0, drv.kp - 3.0) * detail::smoothstep(35, 60, ml);
	}
	double m3000(double lat, double lon, double t) const {
		if (drv.m3000 > 0) return drv.m3000;
		return climate_m3000(lat, lon, t) * correction(lat, lon, t).m;
	}
	double foF2(double lat, double lon, double t) const {
		if (drv.foF2_mhz > 0) return drv.foF2_mhz;
		if (drv.muf3000_mhz > 0) return drv.muf3000_mhz / m3000(lat, lon, t);
		const Correction c = correction(lat, lon, t);
		// A measurement already includes any storm: apply the storm factor only to the share of the value
		// the climatology still decides.
		const double share = c.weight / (drv.obs_prior + c.weight);
		const double storm = 1.0 + (storm_factor(lat, lon) - 1.0) * (1.0 - share);
		return climate_foF2(lat, lon, t) * c.f * storm;
	}
	double hmF2(double lat, double lon, double t) const {
		if (drv.hmF2_km > 0) return drv.hmF2_km;
		const double M = m3000(lat, lon, t);
		if (drv.model == IonoModel::Parametric) return 1490.0 / M - 176.0;
		const double x = std::max(foF2(lat, lon, t) / foE(lat, lon, t), 1.7);
		const double dM = 0.18 / (x - 1.4) + 0.096 * (std::min(drv.r12(), 150.0) - 25.0) / 150.0;
		return std::clamp(1490.0 / (M + dM) - 176.0, 180.0, 500.0);
	}

	// Sporadic-E patch field. A 2 x 2 degree cell holds an intense Es patch for a 20-minute slot with
	// probability p = 0.25 * season * local-time * latitude, where season = 1 at midsummer falling to 0.15
	// in winter (a small secondary midwinter bump), local time peaks late morning and early evening with a
	// 0.3 night floor, and latitude favours 25-55 deg (0.3 elsewhere). A patch's foEs is drawn 4-11 MHz.
	// The shape follows the well-known Es climatology (summer, daytime, mid-latitude); the numbers are a
	// hand-set guess. Deterministic for a given es_seed. foEs_mhz > 0 replaces the field with a fixed value.
	double es_patch(double lat, double lon, double t) const {
		if (drv.foEs_mhz > 0) return drv.foEs_mhz;
		if (!drv.es_random) return 0.0;
		const double alat = std::fabs(lat);
		const double summer = -detail::winter_weight(lat, t);                 // +1 midsummer
		const double season = 0.15 + 0.85 * detail::clamp01((summer + 0.2) / 1.2) + 0.1 * detail::clamp01(-summer - 0.8) * 5;
		double lt = std::fmod(std::fmod(t / 3600.0, 24.0) + lon / 15.0 + 48.0, 24.0);
		const double tod = std::max(0.3, std::max(std::exp(-std::pow((lt - 11.0) / 2.5, 2.0)), 0.8 * std::exp(-std::pow((lt - 19.0) / 2.0, 2.0))));
		const double latw = (alat >= 25 && alat <= 55) ? 1.0 : 0.3;
		const double p = 0.25 * std::min(season, 1.0) * tod * latw;
		const int64_t cy = int64_t(std::floor((lat + 90.0) / 2.0)), cx = int64_t(std::floor((lon + 180.0) / 2.0));
		const int64_t slot = int64_t(std::floor(t / 1200.0));
		const uint64_t key = drv.es_seed * 0x100000001B3ull ^ (uint64_t(cy) << 48) ^ (uint64_t(cx) << 32) ^ uint64_t(slot);
		if (detail::hash01(key) >= p) return 0.0;
		return 4.0 + 7.0 * detail::hash01(key ^ 0xA5A5A5A5A5A5A5A5ull);
	}
	IonoPoint at(double lat, double lon, double t) const override {
		IonoPoint p;
		p.foF2 = foF2(lat, lon, t); p.foE = foE(lat, lon, t); p.hmF2 = hmF2(lat, lon, t);
		p.foEs = es_patch(lat, lon, t); p.m3000 = m3000(lat, lon, t);
		return p;
	}
};

// =====================================================================================================
// Hop geometry (spherical Earth, mirror reflection at height h)
// =====================================================================================================

constexpr double kMinElevDeg = 3.0;     // lowest usable takeoff angle for F modes (decision: P.533 uses 3 deg)
constexpr double kMinElevEDeg = 1.0;    // ... for E / Es: single-hop Es is routinely seen to ~2200 km, which needs ~1 deg
constexpr double kC_kms = 299792.458;

// Elevation angle (deg) of a hop of ground length d_km reflecting at height h_km.
inline double hop_elevation_deg(double d_km, double h_km)
{
	const double th = d_km / (2.0 * kEarthR_km);
	if (th < 1e-9) return 90.0;
	return rad2deg(std::atan((std::cos(th) - kEarthR_km / (kEarthR_km + h_km)) / std::sin(th)));
}
// Angle of incidence (deg from vertical) at height h for a ray leaving the ground at elevation e.
inline double incidence_deg(double elev_deg, double h_km)
{
	return rad2deg(std::asin(kEarthR_km * std::cos(deg2rad(elev_deg)) / (kEarthR_km + h_km)));
}
inline double sec_incidence(double elev_deg, double h_km) { return 1.0 / std::cos(deg2rad(incidence_deg(elev_deg, h_km))); }
// Longest hop (km) at height h with the takeoff angle held at min_elev_deg.
inline double max_hop_km(double h_km, double min_elev_deg = kMinElevDeg)
{
	const double e = deg2rad(min_elev_deg);
	const double th = M_PI / 2 - e - std::asin(kEarthR_km * std::cos(e) / (kEarthR_km + h_km));
	return 2.0 * kEarthR_km * th;
}
// Slant (ray) length of one hop (km), ground to mirror to ground.
inline double hop_slant_km(double d_km, double h_km)
{
	const double th = d_km / (2.0 * kEarthR_km), R = kEarthR_km, Rh = kEarthR_km + h_km;
	return 2.0 * std::sqrt(R * R + Rh * Rh - 2 * R * Rh * std::cos(th));
}
// MUF factor M(d) for an F2 hop: 1 at vertical incidence, Drivers::m3000 at 3000 km, linear in the secant
// of the incidence angle in between and beyond (so the textbook M(3000)F2 = 3 is honoured exactly while
// the distance dependence comes from the secant law, as ITU-R P.533 scales MUF(3000) with distance).
inline double f2_muf_factor(double d_km, double h_km, double m3000)
{
	const double s = sec_incidence(hop_elevation_deg(d_km, h_km), h_km);
	const double s3 = sec_incidence(hop_elevation_deg(3000.0, h_km), h_km);
	return 1.0 + (m3000 - 1.0) * (s - 1.0) / (s3 - 1.0);
}

// =====================================================================================================
// Antennas
// =====================================================================================================

// Average-ground constants (decision: ITU-R P.527 "medium dry ground" is ~15 / 0.001; "average ground" as
// used by most amateur modelling is 13 / 0.005 — we use 13 / 0.005).
constexpr double kGroundEr = 13.0, kGroundSigma = 0.005;

namespace detail {
// Fresnel reflection coefficients of average ground at elevation e, wavelength lam (m).
inline void fresnel(double elev_deg, double lam_m, std::complex<double> &rh, std::complex<double> &rv)
{
	const std::complex<double> ec(kGroundEr, -60.0 * kGroundSigma * lam_m);
	const double s = std::sin(deg2rad(elev_deg)), c2 = std::pow(std::cos(deg2rad(elev_deg)), 2);
	const std::complex<double> root = std::sqrt(ec - c2);
	rh = (s - root) / (s + root);
	rv = (ec * s - root) / (ec * s + root);
}
// |1 + R e^{-j 2 k h sin e}|^2 : direct + ground-reflected ray, as a power factor
inline double ground_factor(std::complex<double> R, double elev_deg, double h_m, double lam_m)
{
	const double ph = 2.0 * (2 * M_PI / lam_m) * h_m * std::sin(deg2rad(elev_deg));
	return std::norm(1.0 + R * std::polar(1.0, -ph));
}
// to (-180, 180]: fmod, never a loop (a huge or non-finite angle used to spin here for ever)
inline double wrap180(double a)
{
	if (!std::isfinite(a)) return 0;
	a = std::fmod(a, 360.0);
	if (a > 180) a -= 360; else if (a <= -180) a += 360;
	return a;
}
}  // namespace detail

// Antenna power gain (dBi) at elevation elev_deg toward bearing brg_deg; partner_brg_deg is the short-path
// bearing to the far station (a Yagi with azimuth_deg < 0 is assumed turned toward it).
// Forms (all ignore mutual-impedance changes with height, worth ~1 dB):
//   Dipole  : 2.15 dBi x (1 - cos^2 e sin^2 phi) [azimuth-averaged: 1 - cos^2 e / 2] x |1 + Rh e^{-j2kh sin e}|^2
//   Vertical: ground-mounted (base < lam/10): 5.15 dBi (quarter-wave over perfect ground) x cos^2 e x
//             |1 + Rv|^2 / 4 — real ground pulls the horizon down to a null and the peak up to ~15-25 deg;
//             elevated: 2.15 dBi x cos^2 e x |1 + Rv e^{-j2kh sin e}|^2 with h = base + lam/4.
//   Yagi    : free-space gain G with a cos^n power pattern in elevation and azimuth (n from the half-power
//             beamwidth implied by G, equal E/H planes), floored at -fb_db, x the horizontal ground factor.
//   Loop    : small vertical loop, 1.76 dBi, half vertically polarised (cos^2 e, Rv) and half horizontally
//             (omni, Rh) — crude.
//   Isotropic: 0 dBi.
inline double antenna_gain_dbi(const Antenna &a, double f_mhz, double elev_deg, double brg_deg, double partner_brg_deg)
{
	using namespace detail;
	const double lam = 299.792458 / f_mhz;
	const double e = std::max(elev_deg, 0.1);
	const double ce2 = std::pow(std::cos(deg2rad(e)), 2);
	std::complex<double> rh, rv; fresnel(e, lam, rh, rv);
	double g = 0;   // linear power gain
	switch (a.type) {
	case AntennaType::Isotropic:
		return 0.0 + a.efficiency_db;
	case AntennaType::Dipole: {
		const double elem = a.azimuth_deg < 0 ? 1.0 - ce2 / 2.0 : 1.0 - ce2 * std::pow(std::cos(deg2rad(brg_deg - a.azimuth_deg)), 2);
		g = undb(2.15) * std::max(elem, 1e-4) * ground_factor(rh, e, a.height_m, lam);
		break;
	}
	case AntennaType::Vertical: {
		if (a.height_m < lam / 10.0) g = undb(5.15) * ce2 * std::norm(1.0 + rv) / 4.0;
		else g = undb(2.15) * ce2 * ground_factor(rv, e, a.height_m + lam / 4.0, lam);
		break;
	}
	case AntennaType::Yagi: {
		const double hpbw = std::sqrt(41253.0 / undb(a.gain_dbi));           // deg, equal E/H planes
		const double n = std::log(0.5) / std::log(std::cos(deg2rad(std::min(hpbw, 170.0) / 2.0)));
		const double head = a.azimuth_deg < 0 ? partner_brg_deg : a.azimuth_deg;
		const double daz = deg2rad(std::fabs(wrap180(brg_deg - head)));
		const double paz = daz < M_PI / 2 ? std::pow(std::cos(daz), n) : 0.0;
		const double pel = std::pow(std::cos(deg2rad(e)), n);
		g = undb(a.gain_dbi) * std::max(paz * pel, undb(-a.fb_db)) * ground_factor(rh, e, a.height_m, lam);
		break;
	}
	case AntennaType::Loop: {
		g = undb(1.76) * (0.5 * ce2 * ground_factor(rv, e, a.height_m, lam) + 0.5 * ground_factor(rh, e, a.height_m, lam));
		break;
	}
	}
	return db10(std::max(g, 1e-6)) + a.efficiency_db;
}
// Ground-wave coupling (dBi equivalent) — the ground wave is vertically polarised. Vertical: the
// short-monopole directivity over ground (4.8 dBi); horizontal antennas couple ~20 dB worse (decision).
inline double antenna_groundwave_dbi(const Antenna &a)
{
	switch (a.type) {
	case AntennaType::Isotropic: return 0.0 + a.efficiency_db;
	case AntennaType::Vertical: return 4.8 + a.efficiency_db;
	case AntennaType::Loop: return 1.76 - 3.0 + a.efficiency_db;
	default: return -20.0 + a.efficiency_db;
	}
}

// =====================================================================================================
// Loss terms
// =====================================================================================================

constexpr double kExcessLossDb = 8.72;   // ITU-R P.533 "Lz", the empirical term not otherwise included
constexpr double kGroundReflDb = 2.0;    // loss per intermediate ground reflection (P.533-style, average ground)
// Above-MUF loss. ITU-R P.533 uses Lm = 130 (f/MUF - 1)^2 dB, a SOFT curve (20 % over the MUF costs only
// 5 dB) because a monthly-median prediction has to absorb the day-to-day spread of the MUF. This simulator
// is one instance of one day, and the design decision is "above the MUF there is no sky-wave copy, at most
// weak scatter", so the curve is steeper — Lm = 500 (f/MUF - 1)^2 (5 dB at +10 %, 20 dB at +20 %) — and
// is capped at kScatterDb as a stand-in for weak scatter (side/back/forward scatter off the F region)
// out to twice the MUF; beyond 2 x MUF the mode does not exist.
constexpr double kAboveMufCoef = 500.0;
constexpr double kScatterDb = 55.0;

inline double fspl_db(double f_mhz, double d_km) { return 32.45 + 20 * std::log10(f_mhz) + 20 * std::log10(std::max(d_km, 0.01)); }
inline double above_muf_db(double f_mhz, double muf_mhz)
{
	if (muf_mhz <= 0 || f_mhz > 2.0 * muf_mhz) return 999.0;
	return f_mhz <= muf_mhz ? 0.0 : std::min(kAboveMufCoef * std::pow(f_mhz / muf_mhz - 1.0, 2.0), kScatterDb);
}
// Non-deviative D-layer absorption for ONE hop (two D-layer traversals), the Laitinen-Haydon / George form
// used by CCIR Report 252 and the classic amateur predictors:
//   L = 677.2 I sec(phi) / ((f + fH)^1.98 + 10.2) dB,   I = (1 + 0.0037 R12) (cos 0.881 chi)^1.3
// phi = incidence angle at 100 km; fH = 1.2 MHz (mid-latitude gyrofrequency term); chi from the two D-layer
// crossing points (averaged). I = 0 once 0.881 chi passes 90 deg (night).
inline double d_absorption_db(double f_mhz, double elev_deg, double r12, double cos_chi_avg_index)
{
	const double secphi = sec_incidence(elev_deg, 100.0);
	return 677.2 * (1.0 + 0.0037 * r12) * cos_chi_avg_index * secphi / (std::pow(f_mhz + 1.2, 1.98) + 10.2);
}
inline double absorption_index(double lat, double lon, double t)
{
	const double chi = 90.0 - solar_elevation_at(lat, lon, t);
	const double a = 0.881 * chi;
	return a >= 90.0 ? 0.0 : std::pow(std::cos(deg2rad(a)), 1.3);
}
// Ground wave over average land, flat earth, Norton/Sommerfeld attenuation factor (vertical polarisation):
//   p = (pi d / (lam x)) cos b,  x = 18000 sigma / f_MHz,  b = atan((er + 1) / x),
//   A = (2 + 0.3 p) / (2 + p + 0.6 p^2)          (Terman, "Electronic and Radio Engineering")
// Loss = free-space loss - 20 log A. Flat earth is optimistic past ~100 km at upper HF (no diffraction term).
inline double groundwave_loss_db(double f_mhz, double d_km)
{
	const double lam = 299.792458 / f_mhz, x = 18000.0 * kGroundSigma / f_mhz;
	const double b = std::atan((kGroundEr + 1.0) / x);
	const double p = M_PI * d_km * 1000.0 / (lam * x) * std::cos(b);
	const double A = (2.0 + 0.3 * p) / (2.0 + p + 0.6 * p * p);
	return fspl_db(f_mhz, d_km) - 20.0 * std::log10(std::min(A, 1.0));
}

// =====================================================================================================
// Receiver noise floor (ITU-R P.372, approximated)
// =====================================================================================================

struct NoiseBudget {
	double manmade_db = 0, atmospheric_db = 0, galactic_db = -99, receiver_db = 0;   // F_a, dB above kT0
	double total_dbm = 0;                                                            // in 3 kHz
	bool atmos_dominant = false;
};
constexpr double kKTB3k_dBm = -174.0 + 34.77;   // kT0B, B = 3 kHz

// Man-made: the P.372 Fam = c - d log f lines already in hfnoise.hpp (NoiseFloor).
// Atmospheric: P.372's real atmospheric noise is a set of world maps by season and 4-hour block; this is a
// CRUDE STAND-IN with the right shape: Fa = A - 35 log10(f) with A = 75 dB at night and 55 dB by day at
// 1 MHz, +5 dB in summer / -5 in winter, up to +10 dB toward the tropics and -10 toward the poles.
// Galactic: Fa = 52 - 23 log f (P.372), only when f exceeds the local foF2 (otherwise it cannot get down).
// Receiver: its noise figure. All are added as powers.
inline NoiseBudget noise_floor(const Station &rx, double f_mhz, double t, double local_foF2)
{
	using namespace detail;
	NoiseBudget n;
	n.manmade_db = NoiseFloor::fam_db(f_mhz, rx.noise);
	const double el = solar_elevation_at(rx.lat, rx.lon, t);
	const double night = 1.0 - smoothstep(-12, 6, el);
	const double summer = -winter_weight(rx.lat, t);
	const double latadj = std::max(-10.0, std::min(10.0, 10.0 * (1.0 - std::fabs(rx.lat) / 40.0)));
	n.atmospheric_db = 55.0 + 20.0 * night + 5.0 * summer + latadj - 35.0 * std::log10(f_mhz);
	if (f_mhz > local_foF2) n.galactic_db = 52.0 - 23.0 * std::log10(f_mhz);
	n.receiver_db = rx.rx_nf_db;
	const double tot = undb(n.manmade_db) + undb(n.atmospheric_db) + undb(n.galactic_db) + undb(n.receiver_db);
	n.total_dbm = db10(tot) + kKTB3k_dBm;
	n.atmos_dominant = undb(n.atmospheric_db) > undb(n.manmade_db);
	return n;
}

// =====================================================================================================
// Modes and the per-pair result
// =====================================================================================================

enum class ModeKind { GroundWave, NVIS, E, Es, F2, Chordal };
inline const char *mode_kind_name(ModeKind k)
{
	switch (k) {
	case ModeKind::GroundWave: return "GW";
	case ModeKind::NVIS: return "NVIS";
	case ModeKind::E: return "E";
	case ModeKind::Es: return "Es";
	case ModeKind::F2: return "F2";
	case ModeKind::Chordal: return "chordal";
	}
	return "?";
}

struct Mode {
	ModeKind kind = ModeKind::F2;
	int hops = 1;
	bool long_path = false;
	bool greyline = false;        // both ends near the terminator (and the low-band enhancement applied)
	bool auroral = false;         // a reflection point inside the auroral oval
	bool screened = false;        // F ray turned back by the E layer (mode not usable)
	double ground_km = 0;         // ground length of the path this mode travels
	double elev_deg = 0;          // takeoff = arrival angle (symmetric hops)
	double muf_mhz = 0;           // the mode's MUF (lowest control point); 0 for ground wave
	double fspl_db = 0, absorption_db = 0, above_muf_db = 0, other_db = 0;   // other = ground refl + excess + auroral - grey-line
	double loss_db = 0;           // basic transmission loss = sum of the above
	double gt_dbi = 0, gr_dbi = 0;
	double prx_dbm = -999, snr_db = -999;
	double delay_ms = 0;          // absolute group delay (approx: ray length / c)
	double doppler_spread_hz = 0, doppler_shift_hz = 0;
	std::string label() const {
		std::string s = (kind == ModeKind::F2 || kind == ModeKind::E || kind == ModeKind::Es) ? std::to_string(hops) + mode_kind_name(kind) : mode_kind_name(kind);
		if (long_path) s += " LP";
		return s;
	}
};

struct Link {
	double f_mhz = 0, t_utc = 0;
	double dist_km = 0, bearing_deg = 0;
	double tx_dbm = 0;
	std::vector<Mode> modes;      // every candidate, including dead ones (snr very low / screened)
	NoiseBudget noise;
	double snr_db = -999;         // all usable modes' power summed, over the receiver's noise
	int best = -1;                // index of the strongest usable mode, -1 if none
	const char *verdict() const { return snr_db >= 3 ? "open" : snr_db >= -20 ? "marginal" : "closed"; }
};

// =====================================================================================================
// The model
// =====================================================================================================

struct Model {
	double f_khz = 14300;
	Drivers drv;
	const IonoSource *iono = nullptr;   // null => the built-in ParametricIono(drv)
	ParametricIono builtin;

	Model(double centre_khz, const Drivers &d, const IonoSource *src = nullptr) : f_khz(centre_khz), drv(d), iono(src), builtin(d) {
		if (!(centre_khz >= 1000.0 && centre_khz <= 30000.0)) throw std::invalid_argument("atmos: centre frequency must be 1000-30000 kHz");
	}
	IonoPoint iono_at(double lat, double lon, double t) const { return iono ? iono->at(lat, lon, t) : builtin.at(lat, lon, t); }

	// The ordered-pair link tx -> rx at UTC t.
	Link link(const Station &tx, const Station &rx, double t) const {
		using namespace detail;
		Link L;
		const double f = f_khz / 1000.0;
		L.f_mhz = f; L.t_utc = t;
		L.dist_km = gc_distance_km(tx.lat, tx.lon, rx.lat, rx.lon);
		L.bearing_deg = gc_bearing_deg(tx.lat, tx.lon, rx.lat, rx.lon);
		const double rx_brg = gc_bearing_deg(rx.lat, rx.lon, tx.lat, tx.lon);   // bearing from rx back to tx
		L.tx_dbm = db10(std::max(tx.tx_w, 1e-6) * 1000.0);
		const double R = drv.r12();
		const IonoPoint rxi = iono_at(rx.lat, rx.lon, t);
		L.noise = noise_floor(rx, f, t, rxi.foF2);

		const bool tx_grey = std::fabs(solar_elevation_at(tx.lat, tx.lon, t)) <= 6.0;
		const bool rx_grey = std::fabs(solar_elevation_at(rx.lat, rx.lon, t)) <= 6.0;

		// --- ground wave (short path only, up to 1000 km) ---
		if (L.dist_km <= 1000.0) {
			Mode m; m.kind = ModeKind::GroundWave; m.ground_km = L.dist_km; m.elev_deg = 0;
			m.fspl_db = fspl_db(f, std::max(L.dist_km, 0.1));
			m.loss_db = groundwave_loss_db(f, std::max(L.dist_km, 0.1));
			m.other_db = m.loss_db - m.fspl_db;
			m.gt_dbi = antenna_groundwave_dbi(tx.ant); m.gr_dbi = antenna_groundwave_dbi(rx.ant);
			m.delay_ms = L.dist_km / kC_kms * 1000.0;
			finish(L, m);
		}

		// --- sky-wave modes on the short path and the long path ---
		for (int lp = 0; lp < 2; lp++) {
			const double D = lp ? kEarthCircumference_km - L.dist_km : L.dist_km;
			const double brg_tx = lp ? L.bearing_deg + 180.0 : L.bearing_deg;
			const double brg_rx = lp ? rx_brg + 180.0 : rx_brg;
			if (lp && L.dist_km < 1000.0) continue;   // a long path round the planet for a local pair: skip
			// F2: the minimum hop count plus two more
			const double hF = iono_at(tx.lat, tx.lon, t).hmF2;   // mirror height for the hop-count choice
			const int nmin = std::max(1, int(std::ceil(D / max_hop_km(hF))));
			for (int n = nmin; n <= nmin + 2 && n <= 14; n++) sky_mode(L, tx, rx, t, f, R, D, brg_tx, brg_rx, n, lp != 0, ModeKind::F2, tx_grey && rx_grey);
			// chordal / ducted long-haul (heuristic, see docs): paths over 7000 km, where ITU-R P.533 itself
			// stops summing hops and switches to an empirical method because hop-by-hop sums are pessimistic.
			if (D > 7000.0) sky_mode(L, tx, rx, t, f, R, D, brg_tx, brg_rx, nmin, lp != 0, ModeKind::Chordal, tx_grey && rx_grey);
			if (lp) continue;
			// E: 1-hop and 2-hop on the short path, daytime layer
			const int nEmin = std::max(1, int(std::ceil(D / max_hop_km(110.0, kMinElevEDeg))));
			for (int n = nEmin; n <= nEmin + 1 && n <= 3; n++) sky_mode(L, tx, rx, t, f, R, D, brg_tx, brg_rx, n, false, ModeKind::E, false);
			// Es: single hop, 500-2300 km
			if (D >= 500.0 && D <= 2300.0) sky_mode(L, tx, rx, t, f, R, D, brg_tx, brg_rx, 1, false, ModeKind::Es, false);
		}

		// --- combine ---
		double ptot = 0, best = -1e9;
		for (size_t i = 0; i < L.modes.size(); i++) {
			const Mode &m = L.modes[i];
			if (m.screened) continue;
			ptot += undb(m.prx_dbm);
			if (m.prx_dbm > best) { best = m.prx_dbm; L.best = int(i); }
		}
		L.snr_db = ptot > 0 ? db10(ptot) - L.noise.total_dbm : -999;
		return L;
	}

private:
	void finish(Link &L, Mode &m) const {
		m.prx_dbm = L.tx_dbm + m.gt_dbi + m.gr_dbi - m.loss_db - drv.station_loss_db;
		m.snr_db = m.prx_dbm - L.noise.total_dbm;
		L.modes.push_back(m);
	}

	// One sky-wave mode: n equal hops of kind k along the path that leaves tx on bearing brg_tx.
	void sky_mode(Link &L, const Station &tx, const Station &rx, double t, double f, double R, double D,
	              double brg_tx, double brg_rx, int n, bool lp, ModeKind k, bool both_grey) const {
		using namespace detail;
		Mode m; m.kind = k; m.hops = n; m.long_path = lp; m.ground_km = D;
		const double d = D / n;
		// reflection points (hop midpoints) and the ionosphere there
		std::vector<IonoPoint> ip(n);
		std::vector<std::pair<double, double>> rp(n);
		double hsum = 0;
		for (int i = 0; i < n; i++) {
			gc_destination(tx.lat, tx.lon, brg_tx, d * (i + 0.5), rp[i].first, rp[i].second);
			ip[i] = iono_at(rp[i].first, rp[i].second, t);
			hsum += ip[i].hmF2;
		}
		double h = (k == ModeKind::F2 || k == ModeKind::Chordal) ? hsum / n : (k == ModeKind::Es ? 105.0 : 110.0);
		m.elev_deg = hop_elevation_deg(d, h);
		const bool elayer = (k == ModeKind::E || k == ModeKind::Es);
		if (m.elev_deg < (elayer ? kMinElevEDeg : kMinElevDeg) - 1e-6) return;   // hop too long for this layer
		if (k == ModeKind::F2 && n == 1 && D < 600.0 && m.elev_deg > 45.0) m.kind = ModeKind::NVIS;
		// MUF: the lowest control point
		double muf = 1e9;
		for (int i = 0; i < n; i++) {
			double mi;
			if (k == ModeKind::E) mi = ip[i].foE * sec_incidence(m.elev_deg, h);
			else if (k == ModeKind::Es) mi = ip[i].foEs * sec_incidence(m.elev_deg, h);
			else mi = ip[i].foF2 * f2_muf_factor(d, h, ip[i].m3000);
			muf = std::min(muf, mi);
		}
		m.muf_mhz = muf;
		if (k == ModeKind::Es && muf <= 0) return;            // no Es patch over this path now
		if (k == ModeKind::E && muf < 0.6 * f) return;         // no meaningful E reflection (night / far above foE)
		// E-layer screening of an F ray: the ray meets the E layer first, and is turned back there if f is
		// below the E-layer MUF for its incidence (any hop's end-adjacent E crossing; evaluated at the hop
		// midpoint's foE — approximate).
		if (k == ModeKind::F2 || k == ModeKind::NVIS || k == ModeKind::Chordal) {
			// (a chordal ray only meets the E layer at the two ends of the path)
			for (int i = 0; i < n; i++) {
				if (k == ModeKind::Chordal && i != 0 && i != n - 1) continue;
				if (f < ip[i].foE * sec_incidence(m.elev_deg, 110.0)) m.screened = true;
			}
			// a sporadic-E patch blankets too
			for (int i = 0; i < n; i++) if (!(k == ModeKind::Chordal && i != 0 && i != n - 1) && ip[i].foEs > 0 && f < ip[i].foEs * sec_incidence(m.elev_deg, 105.0)) m.screened = true;
		}
		m.above_muf_db = above_muf_db(f, muf);
		// path length and delay
		const double slant = n * hop_slant_km(d, h);
		m.fspl_db = fspl_db(f, slant);
		m.delay_ms = slant / kC_kms * 1000.0;
		// D-layer absorption: per hop, chi at the two D-layer crossings (where the ray passes 100 km), which
		// lie ~100 km / tan(elev) from each hop end (capped at the hop midpoint).
		const double xoff = std::min(d / 2.0, 100.0 / std::tan(deg2rad(std::max(m.elev_deg, 1.0))));
		double absorb = 0;
		for (int i = 0; i < n; i++) {
			if (k == ModeKind::Chordal && i != 0 && i != n - 1) continue;   // chordal: no D traversals mid-path
			double a1, o1, a2, o2;
			gc_destination(tx.lat, tx.lon, brg_tx, d * i + xoff, a1, o1);
			gc_destination(tx.lat, tx.lon, brg_tx, d * (i + 1) - xoff, a2, o2);
			const double idx = 0.5 * (absorption_index(a1, o1, t) + absorption_index(a2, o2, t));
			double hop_abs = d_absorption_db(f, m.elev_deg, R, idx);
			if (k == ModeKind::Chordal && n > 1) hop_abs *= 0.5;            // only the one end of each end hop
			absorb += hop_abs;
		}
		m.absorption_db = absorb;
		// other losses
		double other = kExcessLossDb;
		if (k != ModeKind::Chordal) other += kGroundReflDb * (n - 1);
		else other += 3.0;                                    // chordal: no ground bounces, a guessed 3 dB tilt/defocus
		// High-latitude loss. (1) A quiet-time term in the spirit of P.533's Lh ("auroral and other signal
		// losses", which is non-zero for control points poleward of 42.5 deg geomagnetic): 0 dB below 45 deg
		// rising linearly to 5 dB at 65 deg, from the most poleward reflection point — the values are a
		// guess, not P.533's table. (2) Auroral absorption: reflection points inside the auroral oval,
		// whose equatorward edge is taken at 67 - 2 Kp deg geomagnetic (rule of thumb), cost
		// 1.5 (Kp - 2) dB each when Kp > 2.
		const double oval = 67.0 - 2.0 * drv.kp;
		int in_oval = 0; double mlmax = 0;
		for (int i = 0; i < n; i++) {
			const double ml = std::fabs(geomag_lat_deg(rp[i].first, rp[i].second));
			mlmax = std::max(mlmax, ml);
			if (ml >= oval) in_oval++;
		}
		other += 5.0 * clamp01((mlmax - 45.0) / 20.0);
		if (in_oval) { m.auroral = true; other += in_oval * 1.5 * std::max(0.0, drv.kp - 2.0); }
		// chordal hops are helped by the layer tilt at the terminator: a reflection point within 10 deg of it
		// takes another 3 dB off (heuristic)
		if (k == ModeKind::Chordal) {
			bool near_term = false;
			for (int i = 0; i < n; i++) if (std::fabs(solar_elevation_at(rp[i].first, rp[i].second, t)) <= 10.0) near_term = true;
			if (near_term) other -= 3.0;
		}
		// grey-line enhancement (heuristic): both ends within 6 deg of the terminator and below 10 MHz -> 3 dB
		// of F-layer tilt focusing on top of the (already modelled) collapse of D-layer absorption.
		if (both_grey && f < 10.0 && k != ModeKind::Es && k != ModeKind::E) { m.greyline = true; other -= 3.0; }
		m.other_db = other;
		if (m.above_muf_db >= 999.0) return;                  // more than twice the MUF: no mode at all
		m.loss_db = m.fspl_db + m.absorption_db + m.above_muf_db + m.other_db;
		// antennas at the takeoff/arrival angle and the bearing each end actually uses
		const double rx_partner = gc_bearing_deg(rx.lat, rx.lon, tx.lat, tx.lon);
		m.gt_dbi = antenna_gain_dbi(tx.ant, f, m.elev_deg, brg_tx, L.bearing_deg);
		m.gr_dbi = antenna_gain_dbi(rx.ant, f, m.elev_deg, brg_rx, rx_partner);
		// Doppler spread (Hz) — heuristic values from the Watterson / CCIR 520 quiet-moderate-disturbed
		// range: ~0.1 Hz NVIS/one hop by day, more for each hop and at night, more near the MUF, 1-10 Hz
		// auroral flutter (Kp-scaled), ~2 Hz post-sunset equatorial spread-F.
		double sp;
		switch (m.kind) {
		case ModeKind::NVIS: sp = 0.1; break;
		case ModeKind::E: sp = 0.1; break;
		case ModeKind::Es: sp = 0.3; break;
		case ModeKind::Chordal: sp = 0.5; break;
		default: sp = 0.1 + 0.1 * n; break;
		}
		const double mid_el = solar_elevation_at(rp[n / 2].first, rp[n / 2].second, t);
		if (mid_el < -6.0) sp *= 2.0;
		if (m.muf_mhz > 0 && f / m.muf_mhz > 0.9) sp *= 1.5;
		if (m.auroral) sp = std::max(sp, 0.3 + 0.5 * std::max(0.0, drv.kp - 1.0));   // 0.8 Hz at Kp 2, 4.3 at Kp 9
		for (int i = 0; i < n; i++) {
			const double ml = std::fabs(geomag_lat_deg(rp[i].first, rp[i].second));
			const double el = solar_elevation_at(rp[i].first, rp[i].second, t);
			if (ml < 20.0 && el < -6.0 && el > -60.0 && (k == ModeKind::F2 || k == ModeKind::Chordal)) sp = std::max(sp, 2.0);
		}
		m.doppler_spread_hz = sp;
		// Bulk Doppler shift (heuristic): a sunrise lowers the reflecting layer (positive shift, shortening
		// path) and a sunset raises it. 3 Hz per unit d(cos chi)/dh at 10 MHz per hop, scaled with f, applied
		// at reflection points within the twilight band (-12..+15 deg); ~+0.8 Hz on a dawn 10 MHz hop.
		double shift = 0;
		for (int i = 0; i < n; i++) {
			const double el = solar_elevation_at(rp[i].first, rp[i].second, t);
			if (el < -12.0 || el > 15.0) continue;
			const double dc = cos_chi(rp[i].first, rp[i].second, t + 1800.0) - cos_chi(rp[i].first, rp[i].second, t - 1800.0);
			shift += 3.0 * dc * (f / 10.0);
		}
		m.doppler_shift_hz = shift;
		finish(L, m);
	}
};

// =====================================================================================================
// Per-pair result -> hfsim::Channel (the DSP is reused unchanged)
// =====================================================================================================

struct ChannelOpts {
	double fs = 9600;
	int max_paths = 4;          // engine taps (cost is linear in this)
	double keep_within_db = 15; // drop modes this far below the strongest
	double snr_floor_db = -40;  // below this the audio is noise anyway; keeps the AWGN arithmetic sane
	double snr_ceiling_db = 60;
};

// The engine's Path has no amplitude: every tap is a unit-mean-power Rayleigh fader and the taps are
// power-normalised together. So the mode powers can only be expressed as (a) the link SNR — the summed
// power of the usable modes over the receiver's noise — and (b) WHICH modes get a tap: the strongest
// mode and any within keep_within_db of it, up to max_paths. Weaker kept modes are therefore OVER-weighted
// (equal power); this is the price of keeping the DSP unchanged and is documented. A link whose only
// strong mode is the ground wave (stronger than every sky mode by 6 dB) gets NO taps — the engine then
// passes the signal unfaded, which is what a steady ground wave is.
inline Channel to_channel(const Link &L, const ChannelOpts &o = ChannelOpts())
{
	Channel c; c.fs = o.fs; c.prop.fs = o.fs;
	c.floor_ratio = 1.0;
	double snr = L.snr_db;
	if (snr < o.snr_floor_db) snr = o.snr_floor_db;
	if (snr > o.snr_ceiling_db) snr = o.snr_ceiling_db;
	c.snr_db = snr;
	// usable modes sorted by received power
	std::vector<const Mode *> ms;
	for (const auto &m : L.modes) if (!m.screened) ms.push_back(&m);
	std::sort(ms.begin(), ms.end(), [](const Mode *a, const Mode *b) { return a->prx_dbm > b->prx_dbm; });
	const Mode *gw = nullptr; const Mode *sky = nullptr;
	for (auto *m : ms) { if (m->kind == ModeKind::GroundWave) { if (!gw) gw = m; } else if (!sky) sky = m; }
	const bool gw_only = gw && (!sky || gw->prx_dbm > sky->prx_dbm + 6.0);
	if (!gw_only && !ms.empty()) {
		std::vector<const Mode *> taps;
		const double top = sky->prx_dbm;
		for (auto *m : ms) {
			if (m->kind == ModeKind::GroundWave) continue;
			if (m->prx_dbm < top - o.keep_within_db) break;
			taps.push_back(m);
			if (int(taps.size()) >= o.max_paths) break;
		}
		double dmin = 1e9; for (auto *m : taps) dmin = std::min(dmin, m->delay_ms);
		for (auto *m : taps) {
			Path p;
			p.delay = std::lround((m->delay_ms - dmin) / 1000.0 * o.fs);
			p.doppler_hz = m->doppler_spread_hz;
			c.prop.paths.push_back(p);
		}
		// a single sky mode is still two magneto-ionic rays (O and X) a fraction of a ms apart; give it a
		// second tap so a lone mode fades frequency-selectively instead of flat (0.1 ms per hop, heuristic)
		if (taps.size() == 1) {
			Path p; p.delay = std::max(1L, std::lround(0.0001 * taps[0]->hops * o.fs)); p.doppler_hz = taps[0]->doppler_spread_hz;
			c.prop.paths.push_back(p);
		}
		c.prop.doppler_shift_hz = sky->doppler_shift_hz;
	}
	// impulsive QRN: atmospheric-dominated floors are impulsive; man-made floors lightly so; quiet none
	if (L.noise.atmos_dominant) c.impulse = ImpulsiveNoise(0.02, 300.0);
	else if (L.noise.manmade_db > 45.0) c.impulse = ImpulsiveNoise(0.01, 100.0);
	else c.impulse = ImpulsiveNoise(0.0, 0.0);
	return c;
}

// =====================================================================================================
// Clock and per-pair cache
// =====================================================================================================

// Simulated propagation clock: locked to real time by default; `compression` > 1 runs the ionosphere
// faster than real time (audio is always real time — this clock only drives the physics).
struct SimClock {
	double start_utc = 0;        // simulated UTC at the moment the clock was started
	double compression = 1.0;
	std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
	SimClock() = default;
	SimClock(double start, double comp = 1.0) : start_utc(start), compression(comp) {}
	static SimClock now_realtime() {
		const double s = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
		return SimClock(s, 1.0);
	}
	double sim_utc() const { return sim_utc_after(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()); }
	double sim_utc_after(double real_elapsed_s) const { return start_utc + compression * real_elapsed_s; }
};

// Per-ordered-pair cache: a pair's Link is recomputed when the simulated time has moved `interval_s`
// (default 60 s) past its last computation — the terminator sweeps ~0.25 deg per simulated minute.
struct PairCache {
	double interval_s = 60.0;
	struct Entry { double t = -1e18; Link link; };
	std::map<std::pair<int, int>, Entry> table;
	int recomputes = 0;
	const Link &get(const Model &m, const std::vector<Station> &st, int a, int b, double t) {
		Entry &e = table[{a, b}];
		if (std::fabs(t - e.t) >= interval_s) { e.link = m.link(st[size_t(a)], st[size_t(b)], t); e.t = t; recomputes++; }
		return e.link;
	}
	void invalidate() { table.clear(); }   // e.g. after a re-tune or new drivers
};

}  // namespace prop
}  // namespace hfsim
