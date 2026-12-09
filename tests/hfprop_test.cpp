// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// hfprop_test.cpp — unit tests for hfsim/hfprop.hpp (atmos flavor 2, work in progress): the parametric
// ionosphere, hop geometry, loss terms, antennas, noise floor, the mode table, the ham-experience sanity
// checks, the Link -> Channel mapping, and the clock/cache. These check the model does what it says and
// behaves like the bands qualitatively; they are NOT an accuracy validation.
// build: make hfprop_test (in tests/)   run: ./hfprop_test   (exit 0 = pass)
#include <cmath>
#include <cstdio>
#include <vector>
#include "hfsim/hfprop.hpp"
#include "hfsim/hfstream.hpp"

using namespace hfsim;
using namespace hfsim::prop;
static int oks = 0, fails = 0;
static void chk(const char *what, bool ok) { if (ok) oks++; else { fails++; std::printf("FAIL %s\n", what); } }
static bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

static Station st(const char *n, double lat, double lon) { Station s; s.name = n; s.lat = lat; s.lon = lon; return s; }
static const Station kDen = st("Denver", 39.74, -104.99), kLon = st("London", 51.5, -0.1), kSea = st("Seattle", 47.6, -122.3);
static Station nvis150() { Station s = st("150km", 0, 0); gc_destination(39.74, -104.99, 0.0, 150.0, s.lat, s.lon); return s; }
static Link lk(double khz, const Drivers &d, const Station &a, const Station &b, double t) { return Model(khz, d).link(a, b, t); }
static bool has_kind(const Link &L, ModeKind k) { for (auto &m : L.modes) if (m.kind == k && !m.screened) return true; return false; }

int main()
{
	const double dec_noon = utc_seconds(2026, 12, 6, 19), dec_midnight = utc_seconds(2026, 12, 6, 7);
	const double dec_morning = utc_seconds(2026, 12, 6, 16);
	const double jun_noon = utc_seconds(2026, 6, 21, 19);

	// ---- drivers ----
	{ Drivers d; d.sfi = 150; chk("R12 from SFI 150 ~ 105 (P.371 inverse)", near(d.r12(), 105, 1.5));
	  d.sfi = 70; chk("R12 from SFI 70 ~ 9", near(d.r12(), 8.5, 1.5));
	  d.sfi = 60; chk("R12 clamps at 0 for SFI < 64", d.r12() == 0);
	  d.ssn = 42; chk("explicit SSN wins", d.r12() == 42); }

	// ---- ionosphere ----
	{
		Drivers d; d.sfi = 150; ParametricIono io(d);
		const double R = d.r12();
		// foE at the subsolar point = 0.9 (180 + 1.44 R)^0.25 (Davies)
		SubSolar s; { int doy; double h; utc_doy_hour(dec_noon, doy, h); s = subsolar(doy, h); }
		chk("foE overhead sun matches Davies' formula", near(io.foE(s.lat, s.lon, dec_noon), 0.9 * std::pow(180 + 1.44 * R, 0.25), 0.05));
		chk("foE at night floors at 0.4 MHz", near(io.foE(39.74, -104.99, dec_midnight), 0.4, 1e-9));
		chk("foF2 Denver: noon > midnight", io.foF2(39.74, -104.99, dec_noon) > io.foF2(39.74, -104.99, dec_midnight) + 3);
		chk("foF2 Denver Dec noon SFI 150 in 8-12 MHz", io.foF2(39.74, -104.99, dec_noon) > 8 && io.foF2(39.74, -104.99, dec_noon) < 12);
		chk("foF2 Denver Dec midnight SFI 150 in 3-5.5 MHz", io.foF2(39.74, -104.99, dec_midnight) > 3 && io.foF2(39.74, -104.99, dec_midnight) < 5.5);
		chk("winter anomaly: Dec noon foF2 > Jun noon foF2 (SFI 150)", io.foF2(39.74, -104.99, dec_noon) > io.foF2(39.74, -104.99, jun_noon));
		Drivers lo; lo.sfi = 70; ParametricIono iol(lo);
		chk("foF2 rises with solar flux", io.foF2(39.74, -104.99, dec_noon) > iol.foF2(39.74, -104.99, dec_noon) + 2);
		chk("foF2 Denver Dec noon SFI 70 in 4.5-7 MHz", iol.foF2(39.74, -104.99, dec_noon) > 4.5 && iol.foF2(39.74, -104.99, dec_noon) < 7);
		Drivers st8 = d; st8.kp = 8; ParametricIono ios(st8);
		chk("Kp 8 lowers foF2 at high geomag latitude (Iceland)", ios.foF2(64, -20, dec_noon) < 0.85 * io.foF2(64, -20, dec_noon));
		chk("Kp 8 leaves the geomagnetic equator alone", near(ios.foF2(0, -75, dec_noon), io.foF2(0, -75, dec_noon), 1e-9));
		{
			Drivers dp = d; dp.model = IonoModel::Parametric; ParametricIono iop(dp);
			chk("Parametric: hmF2 = Shimazaki 1490/M - 176 (321 km at M=3)", near(iop.hmF2(39.74, -104.99, dec_noon), 1490.0 / 3 - 176, 1e-9));
		}
		chk("CCIR: winter-noon hmF2 is in 200-320 km (Bradley-Dudeney from the M(3000) map)", io.hmF2(39.74, -104.99, dec_noon) > 200 && io.hmF2(39.74, -104.99, dec_noon) < 320);
		chk("CCIR: the night layer is higher than the noon layer", io.hmF2(39.74, -104.99, dec_midnight) > io.hmF2(39.74, -104.99, dec_noon) + 20);
		chk("CCIR: M(3000)F2 from the map is in 2.5-3.9", io.m3000(39.74, -104.99, dec_noon) > 2.5 && io.m3000(39.74, -104.99, dec_noon) < 3.9);
		Drivers ov; ov.foF2_mhz = 6.5; ov.foE_mhz = 2.5; ov.hmF2_km = 280;
		ParametricIono ioo(ov);
		chk("foF2 override", ioo.foF2(10, 10, dec_noon) == 6.5);
		chk("foE override", ioo.foE(10, 10, dec_noon) == 2.5);
		chk("hmF2 override", ioo.hmF2(10, 10, dec_noon) == 280);
		Drivers mv; mv.muf3000_mhz = 21; ParametricIono iom(mv);
		chk("MUF(3000) override -> foF2 = MUF / M(3000)", near(iom.foF2(10, 10, dec_noon), 21.0 / iom.m3000(10, 10, dec_noon), 1e-9));
		Drivers mv3 = mv; mv3.m3000 = 3.0; ParametricIono iom3(mv3);
		chk("MUF(3000) override with a fixed M(3000) of 3 -> foF2 = 7", near(iom3.foF2(10, 10, dec_noon), 7.0, 1e-9));
		Drivers es; es.es_random = false; ParametricIono ioe(es);
		chk("no Es when the field is off", ioe.es_patch(40, -100, jun_noon) == 0);
		es.foEs_mhz = 8; ParametricIono ioe2(es);
		chk("foEs override everywhere", ioe2.es_patch(40, -100, dec_midnight) == 8);
		// the random field: summer daytime mid-latitude cells have Es more often than winter nights
		Drivers rf; ParametricIono ior(rf);
		int summer = 0, winter = 0;
		for (int i = 0; i < 400; i++) {
			const double lat = 30 + (i % 20), lon = -120 + 2 * (i / 20);
			if (ior.es_patch(lat, lon, utc_seconds(2026, 6, 21, 17)) > 0) summer++;   // ~10-11 local
			if (ior.es_patch(lat, lon, utc_seconds(2026, 12, 21, 8)) > 0) winter++;   // ~01 local
		}
		chk("Es field: summer late morning >> winter night", summer > 3 * winter && summer > 40);
		chk("Es field is deterministic", ior.es_patch(40, -100, jun_noon) == ParametricIono(rf).es_patch(40, -100, jun_noon));
	}

	// ---- geometry ----
	chk("elevation 90 deg at zero range", near(hop_elevation_deg(0, 300), 90, 1e-6));
	chk("elevation falls with hop length", hop_elevation_deg(500, 300) > hop_elevation_deg(1500, 300) && hop_elevation_deg(1500, 300) > hop_elevation_deg(3000, 300));
	chk("max F hop (321 km, 3 deg) ~3300-3500 km", max_hop_km(321) > 3300 && max_hop_km(321) < 3500);
	chk("max E hop (110 km, 3 deg) ~1700-1850 km", max_hop_km(110) > 1700 && max_hop_km(110) < 1850);
	chk("max E/Es hop at 1 deg ~2100-2300 km", max_hop_km(110, kMinElevEDeg) > 2100 && max_hop_km(110, kMinElevEDeg) < 2300);
	chk("hop at max length has the min elevation", near(hop_elevation_deg(max_hop_km(321), 321), kMinElevDeg, 0.01));
	chk("M(3000) factor is exactly m3000 at 3000 km", near(f2_muf_factor(3000, 321, 3.0), 3.0, 1e-9));
	chk("M factor ~1 at vertical incidence", near(f2_muf_factor(1, 321, 3.0), 1.0, 1e-3));
	chk("slant of a 0-km hop = 2 h", near(hop_slant_km(0.001, 300), 600, 0.01));

	// ---- loss terms ----
	chk("FSPL 1 MHz 1 km = 32.45 dB", near(fspl_db(1, 1), 32.45, 1e-9));
	chk("above-MUF: 0 below the MUF", above_muf_db(10, 12) == 0);
	chk("above-MUF: 5 dB at +10 %", near(above_muf_db(11, 10), 5, 1e-9));
	chk("above-MUF: capped at the scatter level", above_muf_db(18, 10) == kScatterDb);
	chk("above-MUF: nothing beyond twice the MUF", above_muf_db(21, 10) >= 999);
	chk("D absorption falls with frequency", d_absorption_db(3.6, 70, 100, 1) > 4 * d_absorption_db(14.3, 70, 100, 1));
	chk("D absorption rises with obliquity", d_absorption_db(14.3, 5, 100, 1) > 3 * d_absorption_db(14.3, 80, 100, 1));
	chk("D absorption index 0 at night", absorption_index(39.74, -104.99, dec_midnight) == 0);
	chk("D absorption index > 0 at noon", absorption_index(39.74, -104.99, dec_noon) > 0.3);
	chk("ground wave: loss grows with range", groundwave_loss_db(7, 100) > groundwave_loss_db(7, 30) + 10);
	chk("ground wave: worse at higher frequency", groundwave_loss_db(28, 50) > groundwave_loss_db(3.6, 50) + 15);
	chk("ground wave >= free space", groundwave_loss_db(1.8, 1) >= fspl_db(1.8, 1) - 1e-9);

	// ---- antennas ----
	{
		const Antenna dip = Antenna::dipole(10), vert = Antenna::vertical(0), iso = Antenna::isotropic();
		chk("isotropic is 0 dBi", antenna_gain_dbi(iso, 7.1, 30, 0, 0) == 0);
		chk("low 40 m dipole favours high angles (NVIS)", antenna_gain_dbi(dip, 7.1, 80, 0, 0) > antenna_gain_dbi(dip, 7.1, 10, 0, 0) + 6);
		chk("dipole has a null at the horizon", antenna_gain_dbi(dip, 14.3, 0.5, 0, 0) < -15);
		chk("dipole over ground peaks ~5-9 dBi", [&] { double g = -99; for (int e = 1; e <= 90; e++) g = std::max(g, antenna_gain_dbi(dip, 14.3, e, 0, 0)); return g > 4 && g < 9; }());
		chk("ground-mounted vertical: low angle beats overhead", antenna_gain_dbi(vert, 7.1, 15, 0, 0) > antenna_gain_dbi(vert, 7.1, 80, 0, 0) + 8);
		chk("vertical over real ground nulls the horizon", antenna_gain_dbi(vert, 14.3, 0.2, 0, 0) < antenna_gain_dbi(vert, 14.3, 15, 0, 0) - 10);
		Antenna y = Antenna::yagi(15, 7.0);
		const double fwd = antenna_gain_dbi(y, 14.3, 10, 45, 45), back = antenna_gain_dbi(y, 14.3, 10, 225, 45);
		chk("Yagi: forward - back ~ F/B", near(fwd - back, y.fb_db, 0.5));
		chk("Yagi beats a dipole at the same height off the nose", fwd > antenna_gain_dbi(Antenna::dipole(15), 14.3, 10, 45, 45) + 3);
		Antenna od = Antenna::dipole(10); od.azimuth_deg = 0;   // wire N-S
		chk("oriented dipole: broadside beats off the end at low angle",
		    antenna_gain_dbi(od, 14.3, 10, 90, 0) > antenna_gain_dbi(od, 14.3, 10, 0, 0) + 10);
		chk("ground wave: vertical couples far better than a dipole", antenna_groundwave_dbi(vert) > antenna_groundwave_dbi(dip) + 15);
	}

	// ---- noise ----
	{
		Station s = kDen;
		s.noise = NoiseFloor::Business; const double nb = noise_floor(s, 7.1, dec_noon, 10).total_dbm;
		s.noise = NoiseFloor::Residential; const double nr = noise_floor(s, 7.1, dec_noon, 10).total_dbm;
		s.noise = NoiseFloor::QuietRural; const double nq = noise_floor(s, 7.1, dec_noon, 10).total_dbm;
		chk("noise: business > residential > quiet rural", nb > nr && nr > nq + 10);
		chk("residential 14 MHz ~ -99 dBm in 3 kHz (P.372 Fam 40.5 dB)", near(noise_floor(kDen, 14.3, dec_noon, 20).total_dbm, -98.7, 1.0));
		chk("galactic only above the local foF2", noise_floor(kDen, 14.3, dec_noon, 20).galactic_db < -90 && noise_floor(kDen, 14.3, dec_noon, 8).galactic_db > 0);
		Station q = kDen; q.noise = NoiseFloor::QuietRural;
		chk("atmospheric noise louder at night than by day (80 m)", noise_floor(q, 3.6, dec_midnight, 3).atmospheric_db > noise_floor(q, 3.6, dec_noon, 3).atmospheric_db + 15);
		chk("quiet rural 80 m at night is atmospheric-limited", noise_floor(q, 3.6, dec_midnight, 3).atmos_dominant);
	}

	// ---- the ham-experience sanity checks (docs/propagation.md has the full table) ----
	{
		Drivers mod; mod.sfi = 120; Drivers lo; lo.sfi = 70; Drivers hi; hi.sfi = 150;
		const Station nv = nvis150();
		Link L = lk(7100, mod, kDen, nv, dec_noon);
		chk("40 m NVIS at 150 km works by day (SFI 120)", L.snr_db > 10 && L.best >= 0 && L.modes[size_t(L.best)].kind == ModeKind::NVIS);
		chk("80 m NVIS at 150 km works by day", lk(3600, mod, kDen, nv, dec_noon).snr_db > 10);
		chk("80 m NVIS at 150 km works at night at SFI 150", lk(3600, hi, kDen, nv, dec_midnight).snr_db > 10);
		chk("40 m at 150 km goes long at night (skip)", lk(7100, mod, kDen, nv, dec_midnight).snr_db < -10);
		// Unusable (well below what SSB or CW needs); with the CCIR maps the noon NVIS MUF is ~11.3 MHz, so
		// 14.3 MHz is 26 % above it and P.533's above-MUF loss leaves a scatter-level -16 dB.
		chk("20 m at 150 km is in the skip zone by day", lk(14300, hi, kDen, nv, dec_noon).snr_db < -10);
		chk("10 m Denver-London closed at night at low SFI", lk(28400, lo, kDen, kLon, dec_midnight).snr_db < -40);
		chk("10 m Denver-Seattle closed at night at low SFI", lk(28400, lo, kDen, kSea, dec_midnight).snr_db < -40);
		Link L20 = lk(14300, hi, kDen, kLon, dec_morning);
		chk("20 m Denver-London by day at SFI 150: a usable mode exists (>= marginal)", L20.snr_db > -20 && L20.best >= 0);
		Station den_q = kDen, lon_q = kLon; den_q.noise = lon_q.noise = NoiseFloor::Rural;
		den_q.ant = lon_q.ant = Antenna::yagi(15, 7.0);
		chk("20 m Denver-London by day: open with Yagis at rural QTHs", lk(14300, mod, den_q, lon_q, dec_morning).snr_db > 3);
		chk("20 m Denver-London closed at night (SFI 120)", lk(14300, mod, kDen, kLon, dec_midnight).snr_db < -40);
		chk("20 m Denver-Seattle open at midday (SFI 120)", lk(14300, mod, kDen, kSea, dec_noon).snr_db > 10);
		chk("40 m Denver-London better at night than at Denver noon", lk(7100, hi, kDen, kLon, dec_midnight).snr_db > lk(7100, hi, kDen, kLon, dec_noon).snr_db + 20);
		chk("80 m Denver-Seattle absorbed by day, open at night", lk(3600, mod, kDen, kSea, dec_midnight).snr_db > lk(3600, mod, kDen, kSea, dec_noon).snr_db + 30);
		// MUF gating: forcing the F2 layer up opens a closed band
		Drivers forced = lo; forced.foF2_mhz = 12;
		chk("raising foF2 opens 10 m Denver-Seattle", lk(28400, forced, kDen, kSea, dec_noon).snr_db > lk(28400, lo, kDen, kSea, dec_noon).snr_db + 20);
		// sporadic-E: a strong patch opens 10 m at 1640 km as an Es mode
		Drivers es = lo; es.foEs_mhz = 9; es.es_random = false;
		Link Les = lk(28400, es, kDen, kSea, jun_noon);
		chk("foEs 9 MHz opens 10 m Denver-Seattle via Es", Les.snr_db > 3 && Les.modes[size_t(Les.best)].kind == ModeKind::Es);
		Drivers noes = lo; noes.es_random = false;
		chk("no Es mode when Es is off", !has_kind(lk(28400, noes, kDen, kSea, jun_noon), ModeKind::Es));
		// storms hurt the trans-polar-ish path
		Drivers storm = hi; storm.kp = 8;
		chk("Kp 8 degrades 20 m Denver-London", lk(14300, storm, kDen, kLon, dec_morning).snr_db < L20.snr_db - 6);
		// long path delay ~ (circumference - 2 d) / c later than the short path
		double sp = -1, lp = -1;
		for (auto &m : L20.modes) { if (!m.long_path && m.kind == ModeKind::F2 && sp < 0) sp = m.delay_ms; if (m.long_path && lp < 0) lp = m.delay_ms; }
		chk("long-path echo arrives ~85 ms after the short path", sp > 0 && lp > 0 && near(lp - sp, (kEarthCircumference_km - 2 * L20.dist_km) / kC_kms * 1000.0, 10.0));
		// ground wave exists only for short paths and dominates at 1.9 MHz between verticals by day
		Station a = kDen, b = st("40km", 0, 0); gc_destination(a.lat, a.lon, 90, 40, b.lat, b.lon);
		a.ant = b.ant = Antenna::vertical(0);
		Link Lg = lk(1900, mod, a, b, dec_noon);
		chk("160 m 40 km by day between verticals: ground wave dominates", Lg.best >= 0 && Lg.modes[size_t(Lg.best)].kind == ModeKind::GroundWave && Lg.snr_db > 10);
		chk("no ground wave beyond 1000 km", !has_kind(L20, ModeKind::GroundWave));
		// grey line: dawn at both ends -> flagged on a low band
		bool grey = false;
		for (int h = 0; h < 24 * 4 && !grey; h++) {
			const double t = utc_seconds(2026, 12, 6) + h * 900.0;
			if (std::fabs(solar_elevation_at(kDen.lat, kDen.lon, t)) < 6 && std::fabs(solar_elevation_at(kLon.lat, kLon.lon, t)) < 6)
				for (auto &m : lk(3600, mod, kDen, kLon, t).modes) if (m.greyline) grey = true;
		}
		// Denver and London are ~7 h apart, so their terminators may never coincide within 6 deg in Dec;
		// check a pair that does share one: Denver and Lima (same longitude band, dawn together)
		if (!grey) {
			const Station lima = st("Lima", -12.0, -77.0);
			for (int h = 0; h < 24 * 4 && !grey; h++) {
				const double t = utc_seconds(2026, 12, 6) + h * 900.0;
				for (auto &m : lk(3600, mod, kDen, lima, t).modes) if (m.greyline) grey = true;
			}
		}
		chk("grey-line enhancement appears when both ends sit on the terminator", grey);
	}

	// ---- Link -> Channel ----
	{
		Drivers mod; mod.sfi = 120;
		const Link L = lk(7100, mod, kDen, nvis150(), dec_noon);
		const Channel c = to_channel(L);
		chk("channel snr = link snr when in range", near(c.snr_db, L.snr_db, 1e-9));
		chk("channel has 1-4 paths", c.prop.paths.size() >= 1 && c.prop.paths.size() <= 4);
		bool zero = false, nonneg = true;
		for (auto &p : c.prop.paths) { if (p.delay == 0) zero = true; if (p.delay < 0) nonneg = false; }
		chk("path delays relative, first at 0, none negative", zero && nonneg);
		chk("fs carried through", c.fs == 9600 && c.prop.fs == 9600);
		Drivers lo; lo.sfi = 70;
		const Channel dead = to_channel(lk(28400, lo, kDen, kLon, dec_midnight));
		chk("dead link -> snr at the floor (audio still passes, noise wins)", dead.snr_db == ChannelOpts().snr_floor_db);
		Station a = kDen, b = st("40km", 0, 0); gc_destination(a.lat, a.lon, 90, 40, b.lat, b.lon);
		a.ant = b.ant = Antenna::vertical(0);
		const Channel gw = to_channel(lk(1900, mod, a, b, dec_noon));
		chk("ground-wave-only link -> no fading taps (steady)", gw.prop.paths.empty());
		Drivers hi; hi.sfi = 150;
		const Link Llp = lk(14300, hi, kDen, kLon, dec_morning);
		ChannelOpts wide; wide.keep_within_db = 200; wide.max_paths = 8;
		const Channel cl = to_channel(Llp, wide);
		chk("max_paths respected", int(cl.prop.paths.size()) <= 8);
		// the produced Channel runs in the unchanged streaming DSP: finite output, and it is not a no-op
		hfsim::Stream s(c, 7);
		std::vector<float> in(9600), out(9600);
		for (size_t i = 0; i < in.size(); i++) in[i] = float(0.5 * std::sin(2 * M_PI * 1000.0 * double(i) / 9600.0));
		s.process(in.data(), out.data(), in.size());
		bool finite = true; double diff = 0;
		for (size_t i = 0; i < out.size(); i++) { if (!std::isfinite(out[i])) finite = false; diff += std::fabs(out[i] - in[i]); }
		chk("Stream runs the produced Channel: finite output", finite);
		chk("Stream runs the produced Channel: output differs from input", diff > 1.0);
	}

	// ---- model, clock, cache ----
	{
		bool threw = false; try { Model m(500, Drivers()); } catch (const std::invalid_argument &) { threw = true; }
		chk("centre frequency below 1 MHz is rejected", threw);
		threw = false; try { Model m(31000, Drivers()); } catch (const std::invalid_argument &) { threw = true; }
		chk("centre frequency above 30 MHz is rejected", threw);
		// a custom IonoSource (the hook for fetched data) is honoured
		struct Fixed : IonoSource { IonoPoint at(double, double, double) const override { IonoPoint p; p.foF2 = 15; p.foE = 0.4; p.hmF2 = 321; return p; } } fixed;
		Drivers d; d.sfi = 70;
		Model m(28400, d, &fixed);
		chk("IonoSource hook: a 15 MHz foF2 source opens 10 m to Seattle at midnight", m.link(kDen, kSea, dec_midnight).snr_db > 0);
		SimClock c(utc_seconds(2026, 12, 6, 12), 60.0);
		chk("time compression: 1 real s = 60 simulated s", near(c.sim_utc_after(1.0) - c.start_utc, 60.0, 1e-9));
		chk("real-time clock is near now", std::fabs(SimClock::now_realtime().sim_utc() - double(std::time(nullptr))) < 5);
		std::vector<Station> sts = {kDen, kLon, kSea};
		Model mm(14300, Drivers());
		PairCache pc;
		const double t0 = dec_noon;
		pc.get(mm, sts, 0, 1, t0); pc.get(mm, sts, 0, 1, t0 + 30); pc.get(mm, sts, 1, 0, t0 + 30);
		chk("cache: one compute per ordered pair within the interval", pc.recomputes == 2);
		pc.get(mm, sts, 0, 1, t0 + 61);
		chk("cache: recomputed after 60 simulated seconds", pc.recomputes == 3);
	}

	std::printf("%d ok, %d failed\n", oks, fails);
	return fails ? 1 : 0;
}
