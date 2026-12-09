// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// proptable — print the per-pair propagation mode table (hfprop.hpp, atmos flavor 2 work in progress) and
// the hfsim::Channel parameters it produces.
//
//   ./proptable                       the built-in sanity table (Denver to London / Seattle / a station
//                                     150 km away, 3.6-28.4 MHz, day and night, SFI 70 and 150)
//   ./proptable --from LAT,LON --to LAT,LON --khz 14300 --utc "2026-12-06 16:00"
//               [--station-loss 9.5] [--sfi 120] [--ssn R] [--kp 2] [--foF2 MHz] [--foE MHz] [--hmF2 km] [--foEs MHz]
//               [--muf3000 MHz] [--no-es] [--es-seed N]
//               [--tx-ant dipole|vertical|yagi|loop|iso] [--tx-h M] [--rx-ant ...] [--rx-h M]
//               [--tx-w 100] [--rx-noise business|residential|rural|quiet]
//
// Frequencies are in kHz. No network access: every driver comes from the command line.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "hfsim/hfprop.hpp"

using namespace hfsim;
using namespace hfsim::prop;

static void print_link(const Station &a, const Station &b, const Link &L, bool verbose)
{
	std::printf("%s -> %s  %.0f km  brg %.0f  %.1f kHz  SNR %.1f dB (%s)  noise %.1f dBm/3kHz [mm %.0f atm %.0f gal %.0f dB]\n",
	            a.name.c_str(), b.name.c_str(), L.dist_km, L.bearing_deg, L.f_mhz * 1000.0, L.snr_db > -900 ? L.snr_db : -99.0,
	            L.verdict(), L.noise.total_dbm, L.noise.manmade_db, L.noise.atmospheric_db, L.noise.galactic_db);
	if (!verbose) return;
	std::printf("   %-10s %6s %5s %6s %6s %6s %6s %6s %6s %6s %6s %7s %6s %5s %5s %s\n", "mode", "elev", "MUF", "FSPL", "absD", "aMUF",
	            "other", "loss", "Gt", "Gr", "Prx", "SNR", "dly_ms", "dopS", "dopF", "flags");
	for (const auto &m : L.modes) {
		std::printf("   %-10s %6.1f %5.1f %6.1f %6.1f %6.1f %6.1f %6.1f %6.1f %6.1f %6.1f %7.1f %6.2f %5.2f %5.2f %s%s%s\n", m.label().c_str(), m.elev_deg,
		            m.muf_mhz, m.fspl_db, m.absorption_db, std::min(m.above_muf_db, 999.0), m.other_db, std::min(m.loss_db, 9999.0), m.gt_dbi, m.gr_dbi,
		            std::max(m.prx_dbm, -999.0), std::max(m.snr_db, -999.0), m.delay_ms, m.doppler_spread_hz, m.doppler_shift_hz,
		            m.screened ? "E-screened " : "", m.greyline ? "greyline " : "", m.auroral ? "auroral" : "");
	}
	const Channel c = to_channel(L);
	std::printf("   Channel: snr_db %.1f, %zu path(s):", c.snr_db, c.prop.paths.size());
	for (const auto &p : c.prop.paths) std::printf(" [delay %ld smp, spread %.2f Hz]", p.delay, p.doppler_hz);
	std::printf("  shift %.2f Hz, QRN eps %.3f gamma %.0f\n", c.prop.doppler_shift_hz, c.impulse.eps, c.impulse.gamma);
}

static Antenna parse_ant(const char *s, double h)
{
	if (!std::strcmp(s, "vertical")) return Antenna::vertical(h < 0 ? 0 : h);
	if (!std::strcmp(s, "yagi")) return Antenna::yagi(h < 0 ? 15 : h);
	if (!std::strcmp(s, "loop")) return Antenna::loop(h < 0 ? 3 : h);
	if (!std::strcmp(s, "iso")) return Antenna::isotropic();
	return Antenna::dipole(h < 0 ? 10 : h);
}
static NoiseFloor::Env parse_noise(const char *s)
{
	if (!std::strcmp(s, "business")) return NoiseFloor::Business;
	if (!std::strcmp(s, "rural")) return NoiseFloor::Rural;
	if (!std::strcmp(s, "quiet")) return NoiseFloor::QuietRural;
	return NoiseFloor::Residential;
}
static double parse_utc(const char *s)
{
	int y, mo, d, h = 0, mi = 0;
	if (std::sscanf(s, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) < 3) { std::fprintf(stderr, "bad --utc '%s'\n", s); std::exit(2); }
	return utc_seconds(y, mo, d, h, mi);
}

static void sanity_table()
{
	Station den; den.name = "Denver"; den.lat = 39.74; den.lon = -104.99;
	Station lon; lon.name = "London"; lon.lat = 51.5; lon.lon = -0.1;
	Station sea; sea.name = "Seattle"; sea.lat = 47.6; sea.lon = -122.3;
	Station nv; nv.name = "150km-N"; gc_destination(den.lat, den.lon, 0.0, 150.0, nv.lat, nv.lon);
	const double fr[] = {3600, 7100, 14300, 21300, 28400};
	struct T { const char *label; double t; } times[] = {
		{"2026-12-06 19:00Z (Denver noon, London dark)", utc_seconds(2026, 12, 6, 19)},
		{"2026-12-06 15:30Z (Denver morning, London afternoon)", utc_seconds(2026, 12, 6, 15, 30)},
		{"2026-12-06 07:00Z (Denver midnight)", utc_seconds(2026, 12, 6, 7)},
		{"2026-06-21 19:00Z (Denver summer noon)", utc_seconds(2026, 6, 21, 19)},
	};
	const double sfis[] = {70, 150};
	for (double sfi : sfis) {
		Drivers d; d.sfi = sfi; d.kp = 2;
		for (auto &tt : times) {
			std::printf("\n=== SFI %.0f (R12 %.0f), Kp 2, %s\n", sfi, d.r12(), tt.label);
			std::printf("%-9s", "path");
			for (double f : fr) std::printf(" %14.0f", f);
			std::printf("\n");
			const Station *dst[] = {&nv, &sea, &lon};
			for (auto *b : dst) {
				std::printf("%-9s", b->name.c_str());
				for (double f : fr) {
					Model m(f, d);
					const Link L = m.link(den, *b, tt.t);
					std::string best = L.best >= 0 ? L.modes[size_t(L.best)].label() : "-";
					char cell[64]; std::snprintf(cell, sizeof cell, "%+.0f %s", L.snr_db > -99 ? L.snr_db : -99.0, best.c_str());
					std::printf(" %14s", cell);
				}
				std::printf("\n");
			}
		}
	}
	std::printf("\ncell = link SNR in 3 kHz (dB; -99 = nothing) and the strongest mode. 100 W, dipoles at 10 m, residential noise both ends.\n");
	std::printf("ionosphere at Denver (19:00Z / 07:00Z Dec): ");
	for (double sfi : sfis) {
		Drivers d; d.sfi = sfi; ParametricIono io(d);
		std::printf("SFI %.0f foF2 %.1f/%.1f foE %.1f/%.1f MHz  ", sfi, io.foF2(den.lat, den.lon, utc_seconds(2026, 12, 6, 19)),
		            io.foF2(den.lat, den.lon, utc_seconds(2026, 12, 6, 7)), io.foE(den.lat, den.lon, utc_seconds(2026, 12, 6, 19)),
		            io.foE(den.lat, den.lon, utc_seconds(2026, 12, 6, 7)));
	}
	std::printf("\n");
}

int main(int argc, char **argv)
{
	if (argc == 1) { sanity_table(); return 0; }
	Station a, b; a.name = "A"; b.name = "B";
	bool have_a = false, have_b = false;
	double khz = 14300, t = utc_seconds(2026, 12, 6, 16);
	Drivers d;
	d.station_loss_db = 9.5;   // as atmos-server: real stations, not ideal ones (--station-loss 0 = the bare model)
	const char *tx_ant = "dipole", *rx_ant = "dipole"; double tx_h = -1, rx_h = -1;
	for (int i = 1; i < argc; i++) {
		std::string k = argv[i];
		auto next = [&]() -> const char * { if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", k.c_str()); std::exit(2); } return argv[++i]; };
		if (k == "--from") { std::sscanf(next(), "%lf,%lf", &a.lat, &a.lon); have_a = true; }
		else if (k == "--to") { std::sscanf(next(), "%lf,%lf", &b.lat, &b.lon); have_b = true; }
		else if (k == "--khz") khz = std::atof(next());
		else if (k == "--utc") t = parse_utc(next());
		else if (k == "--sfi") d.sfi = std::atof(next());
		else if (k == "--station-loss") d.station_loss_db = std::atof(next());
		else if (k == "--ssn") d.ssn = std::atof(next());
		else if (k == "--kp") d.kp = std::atof(next());
		else if (k == "--foF2") d.foF2_mhz = std::atof(next());
		else if (k == "--foE") d.foE_mhz = std::atof(next());
		else if (k == "--hmF2") d.hmF2_km = std::atof(next());
		else if (k == "--foEs") d.foEs_mhz = std::atof(next());
		else if (k == "--muf3000") d.muf3000_mhz = std::atof(next());
		else if (k == "--no-es") d.es_random = false;
		else if (k == "--es-seed") d.es_seed = std::strtoull(next(), nullptr, 10);
		else if (k == "--tx-ant") tx_ant = next();
		else if (k == "--rx-ant") rx_ant = next();
		else if (k == "--tx-h") tx_h = std::atof(next());
		else if (k == "--rx-h") rx_h = std::atof(next());
		else if (k == "--tx-w") a.tx_w = std::atof(next());
		else if (k == "--rx-noise") b.noise = parse_noise(next());
		else { std::fprintf(stderr, "unknown option %s (run with no arguments for the sanity table)\n", k.c_str()); return 2; }
	}
	if (!have_a || !have_b) { std::fprintf(stderr, "--from and --to are required\n"); return 2; }
	a.ant = parse_ant(tx_ant, tx_h); b.ant = parse_ant(rx_ant, rx_h);
	try {
		Model m(khz, d);
		std::printf("SFI %.0f  R12 %.0f  Kp %.1f\n", d.sfi, d.r12(), d.kp);
		print_link(a, b, m.link(a, b, t), true);
		print_link(b, a, m.link(b, a, t), true);
	} catch (const std::exception &e) {
		std::fprintf(stderr, "%s\n", e.what());
		return 2;
	}
	return 0;
}
