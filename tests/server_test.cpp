// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// server_test — end-to-end test of atmos-server on the loopback interface. Starts the server binary
// (../server/atmos-server) on 127.0.0.1 with an ephemeral port, connects four stations through the client
// library (REST registration + audio WebSocket), and checks what each one hears:
//
//   Run 1 (levels; --no-fading, no site interference, rural noise everywhere), 14300 kHz, 2026-12-06 18:00Z,
//   SFI 120, Kp 2, no sporadic-E. W0AAA (Denver) sends a full-power 1 kHz tone for 3 s.
//     * the server's per-pair SNR equals hfprop's own Model::link() for the same inputs
//     * K0BBB (Kansas City, 880 km, 1F2) and K7CCC (Seattle, 1670 km) hear the tone at the model SNR (+-1.5 dB)
//     * K0BBB is louder than K7CCC (the nearer station on an open band)
//     * R3DDD (Moscow, 8820 km, above the MUF) is "closed" and hears the tone at < -15 dB in 3 kHz
//     * each receiver's noise floor is the configured -60 dBFS in 3 kHz (+-0.5 dB)
//     * W0AAA's own receiver is exactly silent, and flagged muted, while it transmits
//     * W0AAA hears K0BBB's reply afterwards
//   Run 2 (fading on, site interference on at K0BBB): the tone still arrives, its level now varies (fading),
//   R3DDD still hears essentially nothing.
//
// Needs no network beyond loopback. Takes about 15 s (the server runs in real time).
#include <atomic>
#include <cstdarg>
#include <fcntl.h>
#include <cmath>
#include <complex>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include "atmos/client.hpp"
#include "hfsim/hfprop.hpp"

static int g_fail = 0, g_pass = 0;
static void check(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(bool ok, const char *fmt, ...)
{
	char buf[512];
	va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
	std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", buf);
	(ok ? g_pass : g_fail)++;
}

struct Server {
	pid_t pid = -1;
	int port = 0;
	bool start(const std::vector<std::string> &extra)
	{
		int pfd[2];
		if (::pipe(pfd) != 0) return false;
		pid = ::fork();
		if (pid == 0) {
			::dup2(pfd[1], 1);
			::close(pfd[0]); ::close(pfd[1]);
			if (!std::getenv("SERVER_TEST_VERBOSE")) { const int dn = ::open("/dev/null", O_WRONLY); if (dn >= 0) ::dup2(dn, 2); }
			std::vector<std::string> args = {"../server/atmos-server", "--bind", "127.0.0.1", "--port", "0", "--threads", "1", "--no-web", "--status-every", "1",
			                                 "--station-loss", "0"};   // compared against hfprop as derived
			args.insert(args.end(), extra.begin(), extra.end());
			std::vector<char *> av;
			for (auto &a : args) av.push_back(const_cast<char *>(a.c_str()));
			av.push_back(nullptr);
			::execv(av[0], av.data());
			std::perror("exec ../server/atmos-server");
			::_exit(127);
		}
		::close(pfd[1]);
		FILE *f = ::fdopen(pfd[0], "r");
		char line[256] = {0};
		char host[64];
		const bool ok = f && std::fgets(line, sizeof line, f) && std::sscanf(line, "listening %63s %d", host, &port) == 2;
		// keep the pipe open (the server's stdout); closing it is harmless as the server prints nothing more
		return ok;
	}
	void stop()
	{
		if (pid > 0) { ::kill(pid, SIGTERM); int st; ::waitpid(pid, &st, 0); }
		pid = -1;
	}
	~Server() { stop(); }
};

struct Rec { uint64_t seq; uint32_t flags; std::vector<int16_t> s; };

struct Station {
	const char *call;
	double lat, lon;
	Station(const char *c, double la, double lo) : call(c), lat(la), lon(lo) {}
	std::string noise = "rural";
	bool interference = false;
	atmos::Client cl;
	std::vector<Rec> rec;
	atmos::Json status;
	// transmit plan: seq range (relative to base) and tone
	long tx_from = -1, tx_to = -1;
	double tone = 1000;
	bool conductor = false;   // this station fixes the plan's time origin once everyone has settled
};

// One station's lockstep loop: answer every RX block with one TX block until seq >= base + end.
static void run_station(Station &s, std::atomic<long> &base, long end)
{
	std::vector<int16_t> rx, tx;
	long phase = 0;
	while (true) {
		uint64_t seq; uint32_t flags;
		if (!s.cl.recv_audio(rx, &seq, &flags)) { std::printf("  %s: %s\n", s.call, s.cl.last_error().c_str()); return; }
		s.rec.push_back(Rec{seq, flags, rx});
		if (s.conductor && s.rec.size() == 25) base = long(seq) + 10;   // ~0.5 s for every station to join
		const long b = base.load();
		tx.assign(rx.size(), 0);
		bool keyed = false;
		if (b >= 0 && long(seq) >= b + s.tx_from && long(seq) < b + s.tx_to) {
			const double amp = 5657.0 * std::sqrt(2.0);
			for (size_t i = 0; i < tx.size(); i++, phase++) tx[i] = int16_t(std::lround(amp * std::sin(2 * M_PI * s.tone * double(phase) / 9600.0)));
			keyed = true;
		}
		s.cl.send_audio(tx.data(), tx.size(), keyed);
		if (b >= 0 && long(seq) >= b + end) break;
	}
	s.status = s.cl.last_status();
}

// samples received for seq in [from, to) relative to base
static std::vector<double> window(const Station &s, long base, long from, long to)
{
	std::vector<double> x;
	for (auto &r : s.rec) if (long(r.seq) >= base + from && long(r.seq) < base + to) x.insert(x.end(), r.s.begin(), r.s.end());
	return x;
}
static double tone_power(const std::vector<double> &x, double hz)
{
	std::complex<double> acc = 0;
	for (size_t i = 0; i < x.size(); i++) acc += x[i] * std::polar(1.0, -2 * M_PI * hz * double(i) / 9600.0);
	acc *= 2.0 / double(x.size());
	return std::norm(acc) / 2;
}
static double var(const std::vector<double> &x) { double m = 0, v = 0; for (double a : x) m += a; m /= double(x.size()); for (double a : x) v += (a - m) * (a - m); return v / double(x.size()); }
static double db(double x) { return 10 * std::log10(std::max(x, 1e-30)); }
// spread (std, dB) of the tone level over 100 ms pieces
static double tone_spread_db(const std::vector<double> &x, double hz)
{
	std::vector<double> lv;
	for (size_t o = 0; o + 960 <= x.size(); o += 960) lv.push_back(db(tone_power(std::vector<double>(x.begin() + long(o), x.begin() + long(o) + 960), hz)));
	double m = 0, v = 0; for (double a : lv) m += a; m /= double(lv.size()); for (double a : lv) v += (a - m) * (a - m);
	return std::sqrt(v / double(lv.size()));
}
static double from_snr(const Station &s, const char *call)
{
	const atmos::Json &st = s.status["stations"];
	for (size_t i = 0; i < st.size(); i++) if (st.at(i)["call"].string_or("") == call) return st.at(i)["from"]["snr_db"].number_or(-999);
	return -999;
}
static std::string from_verdict(const Station &s, const char *call)
{
	const atmos::Json &st = s.status["stations"];
	for (size_t i = 0; i < st.size(); i++) if (st.at(i)["call"].string_or("") == call) return st.at(i)["from"]["verdict"].string_or("?");
	return "?";
}

static bool connect_all(Server &srv, std::vector<Station *> &sts)
{
	for (auto *s : sts) {
		atmos::Registration r;
		r.call = s->call; r.lat = s->lat; r.lon = s->lon; r.noise = s->noise; r.interference = s->interference; r.keying = "ptt";
		std::string err;
		if (!s->cl.connect("127.0.0.1", srv.port, r, err)) { std::printf("  connect %s: %s\n", s->call, err.c_str()); return false; }
	}
	return true;
}

// Plan (in 20 ms blocks after `base`): A keys 50..200 (3 s); quiet 200..275; B keys 275..325; end 360.
constexpr long kAfrom = 50, kAto = 200, kBfrom = 275, kBto = 325, kEnd = 360;

static void run_scenario(Server &srv, Station &A, Station &B, Station &C, Station &D)
{
	std::vector<Station *> sts = {&A, &B, &C, &D};
	A.conductor = true;
	A.tx_from = kAfrom; A.tx_to = kAto;
	B.tx_from = kBfrom; B.tx_to = kBto; B.tone = 1500;
	std::atomic<long> base{-1};
	if (!connect_all(srv, sts)) { check(false, "all four stations connect"); return; }
	std::vector<std::thread> th;
	for (auto *s : sts) th.emplace_back([s, &base] { run_station(*s, base, kEnd); });
	for (auto &t : th) t.join();
}

int main()
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	if (::access("../server/atmos-server", X_OK) != 0) { std::printf("server_test: ../server/atmos-server not built\n"); return 1; }
	const double n3k_expect = std::pow(32768.0 * 1e-3, 2);   // -60 dBFS in 3 kHz

	// ---------------- run 1: levels
	std::printf("server_test run 1: levels (no fading), 14300 kHz, 2026-12-06 18:00Z, SFI 120, Kp 2\n");
	{
		Server srv;
		if (!srv.start({"--utc", "2026-12-06 18:00", "--khz", "14300", "--sfi", "120", "--kp", "2", "--no-es", "--no-fading"})) { check(false, "server starts"); return 1; }
		check(true, "server starts (port %d)", srv.port);
		Station A{"W0AAA", 39.74, -104.99}, B{"K0BBB", 39.1, -94.58}, C{"K7CCC", 47.6, -122.3}, D{"R3DDD", 55.75, 37.6};
		run_scenario(srv, A, B, C, D);
		srv.stop();
		if (A.rec.empty() || B.status.is_null()) { check(false, "scenario ran and STATUS arrived"); return 1; }
		// recover base: the first block in which B's recording is muted (B keys at base + kBfrom)
		long b0 = -1;
		for (auto &r : B.rec) if (r.flags & atmos::proto::kFlagMuted) { b0 = long(r.seq) - kBfrom; break; }
		check(b0 > 0, "plan origin recovered from the mute flags (base seq %ld)", b0);

		// the model, directly
		hfsim::prop::Drivers d; d.sfi = 120; d.kp = 2; d.es_random = false;
		hfsim::prop::Model m(14300, d);
		auto mk = [](const Station &s) { hfsim::prop::Station p; p.name = s.call; p.lat = s.lat; p.lon = s.lon; p.noise = hfsim::NoiseFloor::Rural; return p; };
		const double t0 = hfsim::utc_seconds(2026, 12, 6, 18, 0);
		const double eB = m.link(mk(A), mk(B), t0).snr_db, eC = m.link(mk(A), mk(C), t0).snr_db, eD = m.link(mk(A), mk(D), t0).snr_db;
		const double sB = from_snr(B, "W0AAA"), sC = from_snr(C, "W0AAA"), sD = from_snr(D, "W0AAA");
		check(std::fabs(sB - eB) < 0.5 && std::fabs(sC - eC) < 0.5 && std::fabs(sD - eD) < 0.5,
		      "server link SNRs match hfprop: K0BBB %.2f/%.2f, K7CCC %.2f/%.2f, R3DDD %.2f/%.2f dB", sB, eB, sC, eC, sD, eD);

		const long lo = kAfrom + 1 + 10, hi = kAto + 1 - 5;   // tone window (one block of transit + lookahead)
		const long nlo = kAto + 15, nhi = kBfrom - 5;         // quiet window
		auto meas = [&](const Station &s, double hz, double &snr, double &n3k) {
			const auto t = window(s, b0, lo, hi), n = window(s, b0, nlo, nhi);
			n3k = var(n) * 3000.0 / 4800.0;
			snr = db(tone_power(t, hz) / n3k);
		};
		double mB, mC, mD, nB, nC, nD;
		meas(B, 1000, mB, nB); meas(C, 1000, mC, nC); meas(D, 1000, mD, nD);
		check(std::fabs(mB - sB) < 1.5, "K0BBB (880 km) hears W0AAA at %.1f dB, model %.1f dB", mB, sB);
		check(std::fabs(mC - sC) < 1.5, "K7CCC (1670 km) hears W0AAA at %.1f dB, model %.1f dB", mC, sC);
		check(mB > mC + 3, "the nearer station on an open band is louder (%.1f vs %.1f dB)", mB, mC);
		check(from_verdict(D, "W0AAA") == "closed" && mD < -15, "R3DDD (8820 km, above the MUF) is closed: %.1f dB measured, model %.1f dB (%s)", mD, sD, from_verdict(D, "W0AAA").c_str());
		// a path far below the measurement floor (about -35 dB with this window) can only be checked as "below it"
		check(sD < -35 ? mD < -30 : std::fabs(mD - sD) < 3.0, "R3DDD's weak residue is at the model level or below the floor (%.1f vs %.1f dB)", mD, sD);
		check(std::fabs(db(nB / n3k_expect)) < 0.5 && std::fabs(db(nC / n3k_expect)) < 0.5 && std::fabs(db(nD / n3k_expect)) < 0.5,
		      "every receiver's noise floor is -60 dBFS in 3 kHz (%+.2f %+.2f %+.2f dB)", db(nB / n3k_expect), db(nC / n3k_expect), db(nD / n3k_expect));
		// the transmitter is deaf while keyed
		long blocks = 0, nonzero = 0, unflagged = 0;
		for (auto &r : A.rec) {
			// one block of slack at key-down and key-up: each key change arrives over the network (REST) and can land
			// either side of a tick, so the edge blocks may or may not be muted
			if (long(r.seq) < b0 + kAfrom + 2 || long(r.seq) >= b0 + kAto - 1) continue;
			blocks++;
			if (!(r.flags & atmos::proto::kFlagMuted)) unflagged++;
			for (int16_t v : r.s) if (v) nonzero++;
		}
		check(blocks > 140 && nonzero == 0 && unflagged == 0, "W0AAA hears exact silence while keyed (%ld blocks, %ld nonzero samples, %ld not flagged muted)", blocks, nonzero, unflagged);
		// and hears the reply
		{
			const auto t = window(A, b0, kBfrom + 6, kBto - 2), n = window(A, b0, nlo, nhi);
			const double snr = db(tone_power(t, 1500) / (var(n) * 3000.0 / 4800.0));
			const double sBA = from_snr(A, "K0BBB");
			check(std::fabs(snr - sBA) < 1.5, "W0AAA hears K0BBB's reply at %.1f dB, model %.1f dB", snr, sBA);
		}
		const auto tB = window(B, b0, lo, hi);
		check(tone_spread_db(tB, 1000) < 0.3, "without fading the tone is steady (%.2f dB spread over 100 ms pieces)", tone_spread_db(tB, 1000));
		std::printf("  info: underruns K0BBB %g, server load %.1f %%\n", B.status["you"]["underruns"].number_or(-1), 100 * B.status["server"]["load"].number_or(0));
	}

	// ---------------- run 2: fading on
	std::printf("server_test run 2: fading on, site interference at K0BBB\n");
	{
		Server srv;
		if (!srv.start({"--utc", "2026-12-06 18:00", "--khz", "14300", "--sfi", "120", "--kp", "2", "--no-es"})) { check(false, "server starts"); return 1; }
		Station A{"W0AAA", 39.74, -104.99}, B{"K0BBB", 39.1, -94.58}, C{"K7CCC", 47.6, -122.3}, D{"R3DDD", 55.75, 37.6};
		B.noise = "residential"; B.interference = true;
		run_scenario(srv, A, B, C, D);
		srv.stop();
		long b0 = -1;
		for (auto &r : B.rec) if (r.flags & atmos::proto::kFlagMuted) { b0 = long(r.seq) - kBfrom; break; }
		if (b0 < 0) { check(false, "run 2 completed"); }
		else {
			const auto tB = window(B, b0, kAfrom + 11, kAto - 4), nB = window(B, b0, kAto + 15, kBfrom - 5);
			const auto tD = window(D, b0, kAfrom + 11, kAto - 4), nD = window(D, b0, kAto + 15, kBfrom - 5);
			const double mB = db(tone_power(tB, 1000) / (var(nB) * 3000.0 / 4800.0));
			const double mD = db(tone_power(tD, 1000) / (var(nD) * 3000.0 / 4800.0));
			check(mB > 10, "with fading K0BBB still hears the tone (%.1f dB, model mean %.1f dB)", mB, from_snr(B, "W0AAA"));
			check(tone_spread_db(tB, 1000) > 0.5, "with fading the tone level varies (%.2f dB spread over 100 ms pieces)", tone_spread_db(tB, 1000));
			check(mD < -10, "R3DDD still hears essentially nothing (%.1f dB)", mD);
			// the site interference (a 120 Hz comb at residential) shows as lines in K0BBB's quiet audio
			check(tone_power(nB, 360) > 20 * tone_power(nB, 420), "K0BBB's site interference: a power-line comb line at 360 Hz (%.1f dB above 420 Hz)",
			      db(tone_power(nB, 360) / tone_power(nB, 420)));
		}
	}

	std::printf("server_test: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
