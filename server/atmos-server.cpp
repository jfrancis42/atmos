// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos-server — atmos flavor 2, stage 2: ONE simulated 3 kHz HF segment shared by up to N networked
// stations. Each client registers a call sign, a position, its P.372 man-made noise category and
// optionally its antenna and power; the server streams back, in real time, what that station's receiver
// hears: every other KEYED station's audio passed through that ordered pair's propagation (hfprop.hpp ->
// hfsim::Channel -> hfsim::Stream), plus the listener's own fixed noise floor, static and site
// interference. Half duplex, as on one frequency: a keyed station's receiver is muted, and two stations
// keyed at once both go out (a collision is heard as a mix by everyone else).
//
// The design follows signum's tools/simplex-sim (VOX keying with a hang, exact silence while keyed, a
// FIXED noise floor that does not follow the signal or vanish between overs), generalised from two
// stations to N and from one preset channel to a per-pair propagation model.
//
// Protocol: include/atmos/proto.hpp and docs/server.md. Build: server/Makefile. Run --help for options.
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <random>
#include <set>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include "atmos/json.hpp"
#include "atmos/proto.hpp"
#include "hfsim/hfprop.hpp"
#include "hfsim/hfstream.hpp"
#include "hfsim/version.hpp"
#include "http.hpp"
#include "swpc.hpp"

using atmos::Json;
using namespace hfsim;
using namespace hfsim::prop;
namespace proto = atmos::proto;
namespace http = atmos::http;

static const char *kVersionString = "atmos-server " ATMOS_VERSION " (flavor 2 stage 2)";
static std::atomic<bool> g_stop{false};

// ---------------------------------------------------------------------------------------------------
// logging
// ---------------------------------------------------------------------------------------------------
static std::mutex g_log_mu;
static void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf(const char *fmt, ...)
{
	char buf[2048];
	va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
	const std::time_t now = std::time(nullptr);
	std::tm tm{}; gmtime_r(&now, &tm);
	char ts[32]; std::strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%SZ", &tm);
	std::lock_guard<std::mutex> lk(g_log_mu);
	std::fprintf(stderr, "%s %s\n", ts, buf);
	std::fflush(stderr);
}

static std::string utc_string(double t)
{
	const std::time_t s = std::time_t(std::floor(t));
	std::tm tm{}; gmtime_r(&s, &tm);
	char b[32]; std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
	return b;
}
static bool parse_utc(const std::string &s, double &t)
{
	int y, mo, d, h = 0, mi = 0;
	if (std::sscanf(s.c_str(), "%d-%d-%d%*[ T]%d:%d", &y, &mo, &d, &h, &mi) < 3) return false;
	t = utc_seconds(y, mo, d, h, mi);
	return true;
}
static double wall_utc() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// ---------------------------------------------------------------------------------------------------
// configuration
// ---------------------------------------------------------------------------------------------------
struct Config {
	std::string bind = "127.0.0.1";
	int port = proto::kDefaultPort;
	double khz = 14300;
	bool start_now = true;
	double start_utc = 0;
	double compress = 1.0;
	bool wx_swpc = false;              // fetch SFI / Kp / SSN from NOAA SWPC (with cache + fallback)
	Drivers drv;                       // manual values (and the fallback for anything SWPC cannot supply)
	bool sfi_set = false, kp_set = false, ssn_set = false;
	std::string cache_dir;
	int max_stations = 16;
	int block = 192;                   // samples per tick (20 ms at 9600 Hz)
	int threads = 0;                   // DSP worker threads (0 = cores - 1, at least 1)
	double noise_dbfs = -60;           // every receiver's noise floor in 3 kHz, dB re int16 full scale
	double tx_ref_rms = 5657;          // TX audio at this RMS = the station's full rated power
	double min_snr = -40;              // pairs below this link SNR (3 kHz) are not computed at all
	bool fading = true;                // false: no multipath/Doppler (levels only; for calibration tests)
	bool interference = true;          // site interference by noise category (clients may also opt out)
	double recompute_s = 60;           // per-pair propagation recompute interval, SIMULATED seconds
	int lookahead = 128;               // Stream Hilbert lookahead (samples of latency; see hfstream.hpp)
	int vox_threshold = 500;           // |sample| above which a VOX station counts as keyed (simplex-sim's)
	double vox_hang_s = 0.02;          // VOX hang (simplex-sim's)
	double status_every_s = 5;         // real seconds between unsolicited STATUS messages
	double idle_timeout_s = 30;        // a client that sends nothing for this long is dropped
	int bench = 0;                     // > 0: CPU benchmark with this many stations, then exit
	double bench_s = 10;
	bool web = true;                   // the web page + JSON API (web_* below)
	std::string web_bind = "0.0.0.0";  // all interfaces, by request: the page is meant to be reached from the LAN
	int web_port = 8080;
	std::string web_token;             // non-empty: every POST needs "Authorization: Bearer <token>"
};

// What the web page can change while the server runs (the CLI sets the starting values). Space weather and
// the ionosphere overrides go through Shared::set; the clock through Shared's clock request.
struct Settings {
	bool wx_swpc = false;                       // space weather from SWPC (else the manual values)
	double sfi = 120, kp = 2, ssn = -1;         // manual values; ssn < 0 => derived from SFI
	bool sfi_set = false, kp_set = false, ssn_set = false;   // given explicitly: wins over SWPC
	double foF2 = 0, foE = 0, hmF2 = 0, foEs = 0, muf3000 = 0;   // ionosphere overrides, <= 0 => model
	bool es_random = true;
	uint64_t es_seed = 1;
};

// Ranges accepted for the values the CLI and the web API both set (0 = "model" for the overrides).
struct Limit { const char *name; double lo, hi; const char *unit; };
static const Limit kLimSfi{"sfi", 50, 400, "sfu"}, kLimKp{"kp", 0, 9, ""}, kLimSsn{"ssn", 0, 400, ""},
    kLimFoF2{"foF2", 0.5, 30, "MHz"}, kLimFoE{"foE", 0.3, 10, "MHz"}, kLimHmF2{"hmF2", 100, 800, "km"},
    kLimFoEs{"foEs", 0.5, 30, "MHz"}, kLimMuf{"muf3000", 1, 60, "MHz"}, kLimCompress{"compress", 1e-6, 1e5, "x"};
static bool in_limit(const Limit &l, double v, std::string &err, bool zero_ok = false)
{
	if (zero_ok && v == 0) return true;
	if (std::isfinite(v) && v >= l.lo && v <= l.hi) return true;
	char b[160];
	std::snprintf(b, sizeof b, "%s must be %g-%g%s%s%s", l.name, l.lo, l.hi, *l.unit ? " " : "", l.unit, zero_ok ? " (0 or null = model)" : "");
	err = b;
	return false;
}

static double fs() { return double(proto::kRate); }

// ---------------------------------------------------------------------------------------------------
// a client connection
// ---------------------------------------------------------------------------------------------------
struct Client {
	int fd = -1;
	std::string peer;
	int id = -1;
	// set once by the I/O thread at registration, read-only afterwards
	std::string call;
	Station st;
	bool ptt_only = false;
	bool interference = true;
	std::atomic<bool> registered{false};
	std::atomic<bool> dead{false};
	std::string why_dead;
	std::atomic<long> last_heard_ms{0};
	std::atomic<bool> want_status{false};
	proto::Parser parser;               // I/O thread only

	// TX audio received, waiting for the mixer (I/O thread writes, mixer reads)
	std::mutex tx_mu;
	std::deque<int16_t> txq;
	std::deque<uint8_t> txptt;
	bool sent_audio = false;
	std::atomic<long> overruns{0};
	bool overrun_flag = false;

	// bytes waiting to be sent (both threads queue; whoever holds out_mu flushes)
	std::mutex out_mu;
	std::vector<uint8_t> out;
	size_t out_off = 0;

	// mixer thread only
	bool joined = false;
	bool keyed = false;
	long last_keyed_tick = -1;
	long hang = 0;
	long underruns = 0, clipped = 0, blocks = 0;
	bool flag_underrun = false;
	std::vector<int16_t> txblk;
	std::vector<float> onair;           // what this station put on the air this tick (zeros if unkeyed), unit = tx_ref_rms
	std::vector<float> hist;            // the last kHist on-air samples (to pre-roll a rebuilt pair stream)
	std::unique_ptr<Stream> noise;      // this receiver's noise floor + static + site interference
	double noise_built_t = -1e18;
	NoiseBudget nb;
	double next_status_real = 0;
	std::vector<float> noise_out;

	~Client() { if (fd >= 0) ::close(fd); }

	std::mutex why_mu;
	void kill(const std::string &why) { std::lock_guard<std::mutex> lk(why_mu); if (!dead) { why_dead = why; dead = true; } }
	std::string why() { std::lock_guard<std::mutex> lk(why_mu); return why_dead; }

	// append bytes and try to send; never blocks
	void send(const std::vector<uint8_t> &b, size_t cap)
	{
		std::lock_guard<std::mutex> lk(out_mu);
		if (dead) return;
		if (out.size() - out_off + b.size() > cap) { kill("too slow (send buffer full)"); return; }
		out.insert(out.end(), b.begin(), b.end());
		flush_locked();
	}
	void flush() { std::lock_guard<std::mutex> lk(out_mu); flush_locked(); }
	void flush_locked()
	{
		while (out_off < out.size() && !dead) {
			const ssize_t w = ::send(fd, out.data() + out_off, out.size() - out_off, MSG_NOSIGNAL | MSG_DONTWAIT);
			if (w > 0) { out_off += size_t(w); continue; }
			if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
			if (w < 0 && errno == EINTR) continue;
			kill(std::string("send: ") + std::strerror(errno));
			break;
		}
		if (out_off == out.size()) { out.clear(); out_off = 0; }
		else if (out_off > 65536) { out.erase(out.begin(), out.begin() + long(out_off)); out_off = 0; }
	}
	void send_error(const std::string &msg)
	{
		std::vector<uint8_t> b;
		proto::frame(b, proto::ERROR, Json::object().set("error", msg).dump());
		send(b, 1u << 22);
	}
};
using ClientP = std::shared_ptr<Client>;

static long now_ms() { return long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// ---------------------------------------------------------------------------------------------------
// shared state between the I/O thread, the space-weather thread and the mixer
// ---------------------------------------------------------------------------------------------------
// What the mixer shows the web page: copied every 10 ticks (200 ms) when the web page is on. The web
// thread never touches the mixer's own maps.
struct SnapStation {
	int id = 0;
	std::string call, keying;
	double lat = 0, lon = 0, tx_w = 0, noise_dbm = 0;
	NoiseFloor::Env noise = NoiseFloor::Residential;
	Antenna ant;
	bool keyed = false;
	double since_tx_s = -1;             // real seconds since it last transmitted, -1 = never
};
struct SnapPair {
	int tx = 0, rx = 0, taps = 0;
	double snr_db = -999, dist_km = 0;
	std::string verdict, mode;
	bool audible = false;
};
struct Snapshot {
	long tick = 0;
	double sim_t = 0, compress = 1, load = 0;
	long late = 0;
	std::vector<SnapStation> st;
	std::vector<SnapPair> pairs;
};

struct Shared {
	std::mutex reg_mu;
	std::vector<ClientP> registry;      // registered stations (the mixer removes dead ones)
	int next_id = 1;

	// propagation drivers: derived from `set` and the last SWPC load by apply_settings_locked()
	std::mutex drv_mu;                  // guards everything down to wx_cv
	Drivers drv;
	Json wx_json;                       // where each driver value came from (STATUS "wx")
	std::string wx_kind[3];             // sfi, kp, ssn: "swpc" | "cache" | "manual" | "default" | "derived"
	std::atomic<int> drv_version{0};
	Settings set;
	bool have_sw = false;               // `sw` holds a load (fresh or cached)
	atmos::swpc::SpaceWeather sw;
	double sw_wall = 0;                 // wall-clock UTC of that load
	bool sw_fetching = false;
	std::vector<std::string> sw_notes;  // what the last load logged (fetch failures, cache use)
	bool refresh_req = false, refresh_force = false;
	std::condition_variable wx_cv;

	// clock change requests (web -> mixer): fields under clk_mu, then ++clk_req; the mixer applies them at its
	// next tick and sets clk_done = the request it applied
	std::mutex clk_mu;
	bool clk_jump = false, clk_now = false, clk_set_compress = false;
	double clk_to = 0, clk_compress = 1;
	std::atomic<long> clk_req{0}, clk_done{0};

	// mixer -> web
	std::mutex snap_mu;
	Snapshot snap;
};

// ---------------------------------------------------------------------------------------------------
// registration (HELLO)
// ---------------------------------------------------------------------------------------------------
static bool parse_noise(const std::string &s, NoiseFloor::Env &e)
{
	if (s == "business" || s == "urban" || s == "industrial" || s == "city") e = NoiseFloor::Business;
	else if (s == "residential") e = NoiseFloor::Residential;
	else if (s == "rural") e = NoiseFloor::Rural;
	else if (s == "quiet" || s == "quiet_rural" || s == "quietrural") e = NoiseFloor::QuietRural;
	else return false;
	return true;
}
static const char *noise_name(NoiseFloor::Env e)
{
	switch (e) {
		case NoiseFloor::Business: return "business";
		case NoiseFloor::Residential: return "residential";
		case NoiseFloor::Rural: return "rural";
		case NoiseFloor::QuietRural: return "quiet";
		default: return "galactic";
	}
}
static bool parse_antenna(const Json &j, Antenna &a, std::string &err)
{
	if (j.is_null()) return true;
	if (!j.is_obj()) { err = "antenna must be an object"; return false; }
	const std::string t = j["type"].string_or("dipole");
	if (t == "isotropic" || t == "iso") a = Antenna::isotropic();
	else if (t == "dipole" || t == "inverted-v") a = Antenna::dipole(j["height_m"].number_or(10));
	else if (t == "vertical" || t == "ground-plane") a = Antenna::vertical(j["height_m"].number_or(0));
	else if (t == "yagi" || t == "beam") a = Antenna::yagi(j["height_m"].number_or(15), j["gain_dbi"].number_or(7));
	else if (t == "loop") a = Antenna::loop(j["height_m"].number_or(3));
	else { err = "unknown antenna type '" + t + "' (isotropic|dipole|vertical|yagi|loop)"; return false; }
	if (j.has("fb_db")) a.fb_db = j["fb_db"].number_or(a.fb_db);
	if (j.has("azimuth_deg")) a.azimuth_deg = j["azimuth_deg"].number_or(a.azimuth_deg);
	if (j.has("efficiency_db")) a.efficiency_db = j["efficiency_db"].number_or(a.efficiency_db);
	if (a.height_m < 0 || a.height_m > 300) { err = "antenna height_m out of range (0-300)"; return false; }
	return true;
}

// Validate a HELLO and fill the client. On error returns false with the message to send.
static bool do_hello(Client &c, const std::string &body, const Config &cfg, Shared &sh, std::string &err)
{
	Json j;
	try { j = Json::parse(body); } catch (const std::exception &e) { err = std::string("HELLO is not JSON: ") + e.what(); return false; }
	if (!j.is_obj()) { err = "HELLO must be a JSON object"; return false; }
	if (int(j["proto"].number_or(1)) != proto::kVersion) { err = "unsupported protocol version"; return false; }
	if (j.has("rate") && int(j["rate"].number_or(0)) != proto::kRate) { err = "only 9600 Hz audio is supported in protocol v1"; return false; }
	std::string call = j["call"].string_or("");
	if (call.empty() || call.size() > 16) { err = "call must be 1-16 characters"; return false; }
	for (char &ch : call) { if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '/' && ch != '-') { err = "call has an invalid character"; return false; } ch = char(std::toupper(static_cast<unsigned char>(ch))); }
	if (!j["lat"].is_num() || !j["lon"].is_num()) { err = "lat and lon are required (numbers, degrees)"; return false; }
	Station st;
	st.name = call;
	st.lat = j["lat"].num; st.lon = j["lon"].num;
	if (st.lat < -90 || st.lat > 90 || st.lon < -180 || st.lon > 180) { err = "lat/lon out of range"; return false; }
	if (!parse_noise(j["noise"].string_or("residential"), st.noise)) { err = "noise must be business|residential|rural|quiet"; return false; }
	if (!parse_antenna(j["antenna"], st.ant, err)) return false;
	st.tx_w = j["tx_w"].number_or(100);
	if (!(st.tx_w > 0 && st.tx_w <= 10000)) { err = "tx_w must be in (0, 10000] W"; return false; }
	const std::string keying = j["keying"].string_or("vox");
	if (keying != "vox" && keying != "ptt") { err = "keying must be vox or ptt"; return false; }

	std::lock_guard<std::mutex> lk(sh.reg_mu);
	int live = 0;
	for (auto &r : sh.registry) if (!r->dead) {
		live++;
		if (r->call == call) { err = "call sign " + call + " is already on the frequency"; return false; }
	}
	if (live >= cfg.max_stations) { err = "server full (" + std::to_string(cfg.max_stations) + " stations)"; return false; }
	c.call = call;
	c.st = st;
	c.ptt_only = keying == "ptt";
	c.interference = j["interference"].bool_or(true) && cfg.interference;
	c.id = sh.next_id++;
	return true;
}

// ---------------------------------------------------------------------------------------------------
// the I/O thread: accept, read frames, answer control messages, queue TX audio
// ---------------------------------------------------------------------------------------------------
static void io_thread(int lfd, const Config &cfg, Shared &sh)
{
	std::vector<ClientP> conns;
	const size_t max_q = size_t(cfg.block) * 10;        // TX audio more than 10 blocks ahead is dropped
	const size_t out_cap = size_t(proto::kRate) * 2 * 5; // 5 s of RX audio unsent => the client is too slow
	std::vector<pollfd> pfd;
	std::vector<uint8_t> payload;
	std::vector<int16_t> samples;
	while (!g_stop) {
		// drop dead connections (the mixer drops them from the registry)
		for (size_t i = 0; i < conns.size();) {
			Client &c = *conns[i];
			if (!c.dead && cfg.idle_timeout_s > 0 && now_ms() - c.last_heard_ms > long(cfg.idle_timeout_s * 1000)) c.kill("idle timeout");
			if (c.dead) {
				if (!c.registered) logf("connection %s closed: %s", c.peer.c_str(), c.why().c_str());
				conns.erase(conns.begin() + long(i));
			} else i++;
		}
		pfd.assign(1, pollfd{lfd, POLLIN, 0});
		for (auto &c : conns) pfd.push_back(pollfd{c->fd, POLLIN, 0});
		const int pr = ::poll(pfd.data(), nfds_t(pfd.size()), 200);
		if (pr < 0) { if (errno == EINTR) continue; logf("poll: %s", std::strerror(errno)); break; }
		if (pfd[0].revents & POLLIN) {
			sockaddr_storage ss{}; socklen_t sl = sizeof ss;
			const int fd = ::accept(lfd, reinterpret_cast<sockaddr *>(&ss), &sl);
			if (fd >= 0 && conns.size() >= size_t(4 * cfg.max_stations + 8)) { ::close(fd); logf("refused a connection: too many open connections"); }
			else if (fd >= 0) {
				auto c = std::make_shared<Client>();
				c->fd = fd;
				char host[INET6_ADDRSTRLEN] = "?"; int port = 0;
				if (ss.ss_family == AF_INET) { auto *a = reinterpret_cast<sockaddr_in *>(&ss); inet_ntop(AF_INET, &a->sin_addr, host, sizeof host); port = ntohs(a->sin_port); }
				else if (ss.ss_family == AF_INET6) { auto *a = reinterpret_cast<sockaddr_in6 *>(&ss); inet_ntop(AF_INET6, &a->sin6_addr, host, sizeof host); port = ntohs(a->sin6_port); }
				c->peer = std::string(host) + ":" + std::to_string(port);
				int one = 1; ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
				::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
				c->last_heard_ms = now_ms();
				conns.push_back(c);
			}
		}
		for (size_t k = 1; k < pfd.size(); k++) {
			if (!(pfd[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
			Client &c = *conns[k - 1];
			uint8_t buf[65536];
			const ssize_t r = ::recv(c.fd, buf, sizeof buf, MSG_DONTWAIT);
			if (r == 0) { c.kill("disconnected"); continue; }
			if (r < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.kill(std::string("recv: ") + std::strerror(errno)); continue; }
			c.last_heard_ms = now_ms();
			c.parser.feed(buf, size_t(r));
			proto::MsgType t;
			while (!c.dead && c.parser.next(t, payload)) {
				if (!c.registered && t != proto::HELLO && t != proto::PING && t != proto::BYE) { c.send_error("send HELLO first"); c.kill("no HELLO"); break; }
				switch (t) {
					case proto::HELLO: {
						if (c.registered) { c.send_error("already registered"); break; }
						std::string err;
						if (!do_hello(c, std::string(payload.begin(), payload.end()), cfg, sh, err)) {
							logf("rejected %s: %s", c.peer.c_str(), err.c_str());
							c.send_error(err); c.kill("rejected: " + err);
							break;
						}
						Json w = Json::object();
						w.set("proto", int(proto::kVersion)).set("server", kVersionString).set("id", c.id).set("call", c.call)
						 .set("rate", proto::kRate).set("block", cfg.block).set("centre_khz", cfg.khz)
						 .set("noise_dbfs", cfg.noise_dbfs).set("tx_ref_rms", cfg.tx_ref_rms)
						 .set("keying", c.ptt_only ? "ptt" : "vox").set("vox_threshold", cfg.vox_threshold)
						 .set("interference", c.interference).set("fading", cfg.fading).set("max_stations", cfg.max_stations);
						std::vector<uint8_t> b; proto::frame(b, proto::WELCOME, w.dump());
						c.send(b, out_cap);
						{
							std::lock_guard<std::mutex> lk(sh.reg_mu);
							c.registered = true;
							sh.registry.push_back(conns[k - 1]);
						}
						logf("station %d %s registered from %s: %.4f,%.4f noise %s, %.0f W, %s keying%s", c.id, c.call.c_str(), c.peer.c_str(),
						     c.st.lat, c.st.lon, noise_name(c.st.noise), c.st.tx_w, c.ptt_only ? "ptt" : "vox", c.interference ? "" : ", no site interference");
						break;
					}
					case proto::AUDIO: {
						uint64_t seq; uint32_t flags;
						if (!proto::parse_audio(payload, seq, flags, samples)) { c.send_error("malformed AUDIO frame"); c.kill("malformed AUDIO"); break; }
						std::lock_guard<std::mutex> lk(c.tx_mu);
						c.sent_audio = true;
						const uint8_t ptt = (flags & proto::kFlagPtt) ? 1 : 0;
						c.txq.insert(c.txq.end(), samples.begin(), samples.end());
						c.txptt.insert(c.txptt.end(), samples.size(), ptt);
						if (c.txq.size() > max_q) {
							const size_t drop = c.txq.size() - max_q;
							c.txq.erase(c.txq.begin(), c.txq.begin() + long(drop));
							c.txptt.erase(c.txptt.begin(), c.txptt.begin() + long(drop));
							c.overruns++; c.overrun_flag = true;
						}
						break;
					}
					case proto::PING: { std::vector<uint8_t> b; proto::frame(b, proto::PONG, payload.data(), payload.size()); c.send(b, out_cap); break; }
					case proto::STATUS_REQ: c.want_status = true; break;
					case proto::BYE: c.kill("said BYE"); break;
					default: break;   // PONG, unknown types: ignored (forward compatible)
				}
			}
			if (!c.parser.error.empty() && !c.dead) { c.send_error("protocol error: " + c.parser.error); c.kill("protocol error: " + c.parser.error); }
		}
	}
}

// ---------------------------------------------------------------------------------------------------
// DSP: a tiny worker pool (the main mixer thread works too)
// ---------------------------------------------------------------------------------------------------
class Pool {
public:
	explicit Pool(int n) { for (int i = 0; i < n; i++) th_.emplace_back([this] { loop(); }); }
	~Pool() { { std::lock_guard<std::mutex> lk(mu_); quit_ = true; gen_++; } cv_.notify_all(); for (auto &t : th_) t.join(); }
	void run(size_t njobs, const std::function<void(size_t)> &fn)
	{
		if (njobs == 0) return;
		if (th_.empty() || njobs == 1) { for (size_t i = 0; i < njobs; i++) fn(i); return; }
		{
			std::lock_guard<std::mutex> lk(mu_);
			fn_ = &fn; n_ = njobs; next_ = 0; busy_ = int(th_.size()); gen_++;
		}
		cv_.notify_all();
		work();
		std::unique_lock<std::mutex> lk(mu_);
		done_cv_.wait(lk, [this] { return busy_ == 0; });
		fn_ = nullptr;
	}
private:
	std::vector<std::thread> th_;
	std::mutex mu_;
	std::condition_variable cv_, done_cv_;
	const std::function<void(size_t)> *fn_ = nullptr;
	size_t n_ = 0;
	std::atomic<size_t> next_{0};
	int busy_ = 0;
	long gen_ = 0;
	bool quit_ = false;
	void work() { size_t i; while ((i = next_++) < n_) (*fn_)(i); }
	void loop()
	{
		long seen = 0;
		while (true) {
			{
				std::unique_lock<std::mutex> lk(mu_);
				cv_.wait(lk, [&] { return gen_ != seen; });
				seen = gen_;
				if (quit_) return;
			}
			work();
			{ std::lock_guard<std::mutex> lk(mu_); if (--busy_ == 0) done_cv_.notify_all(); }
		}
	}
};

// ---------------------------------------------------------------------------------------------------
// one ordered pair (tx -> rx): its propagation and its streaming channel
// ---------------------------------------------------------------------------------------------------
constexpr size_t kHist = 2048;          // on-air history kept per transmitter (>= guard + lookahead)
constexpr int kXfade = 480;             // 50 ms crossfade when a pair's tap structure changes

struct Pair {
	int tx = 0, rx = 0;
	double t_computed = -1e18;
	Link link;
	bool computed = false, audible = false;
	double snr_db = -99;
	Channel ch;
	std::unique_ptr<Stream> s, old;
	int xf_done = 0;
	double g = 0, g_target = 0;           // int16 amplitude per unit (tx_ref_rms) of transmitted audio
	long tail = 0;                        // samples still to process after the transmitter unkeys
	uint64_t seed = 0;
	std::vector<float> out, tmp;
	bool ran = false;                     // produced output this tick
};

static bool same_structure(const Channel &a, const Channel &b)
{
	const auto &pa = a.prop.paths, &pb = b.prop.paths;
	if (pa.size() != pb.size()) return false;
	for (size_t i = 0; i < pa.size(); i++) {
		if (pa[i].delay != pb[i].delay) return false;
		const double d = std::fabs(pa[i].doppler_hz - pb[i].doppler_hz);
		if (d > 0.05 && d > 0.25 * std::max(pa[i].doppler_hz, pb[i].doppler_hz)) return false;
	}
	return std::fabs(a.prop.doppler_shift_hz - b.prop.doppler_shift_hz) <= 0.1;
}

static Channel pair_channel(const Link &L, const Config &cfg)
{
	ChannelOpts o; o.fs = fs();
	Channel c = to_channel(L, o);
	// the pair stream carries ONLY the propagation; the noise, static and site interference belong to the
	// listener and are generated once per listener (see make_noise)
	c.snr_db = 99;
	c.impulse = ImpulsiveNoise(0.0, 0.0);
	c.cw.clear(); c.comb.clear(); c.sweep.clear();
	c.clip_lim = 0; c.intermod_k = 0;
	if (!cfg.fading) { c.prop.paths.clear(); c.prop.doppler_shift_hz = 0; }
	return c;
}

static void run_pair(Pair &p, const float *in, int B)
{
	p.out.resize(size_t(B));
	p.s->process(in, p.out.data(), size_t(B));
	if (p.old) {
		p.tmp.resize(size_t(B));
		p.old->process(in, p.tmp.data(), size_t(B));
		for (int i = 0; i < B; i++) {
			const double w = std::min(1.0, double(p.xf_done + i) / kXfade);
			p.out[size_t(i)] = float(w * p.out[size_t(i)] + (1.0 - w) * p.tmp[size_t(i)]);
		}
		p.xf_done += B;
		if (p.xf_done >= kXfade) p.old.reset();
	}
	const double g0 = p.g, g1 = p.g_target;
	for (int i = 0; i < B; i++) p.out[size_t(i)] *= float(g0 + (g1 - g0) * double(i + 1) / B);
	p.g = g1;
}

// The listener's noise generator: a Stream with no propagation fed with silence, whose fixed floor
// (noise_ref_power) is the receiver noise in 3 kHz. Impulsive static follows the noise budget the same way
// to_channel() decides it; the Gaussian background is lowered so that background + static together have
// the model's mean noise power (P.372's Fa is a mean power). Site interference by noise category.
static Channel noise_channel(const Client &c, const NoiseBudget &nb, double n3k, const Config &cfg)
{
	Channel n; n.fs = fs(); n.prop.fs = fs();
	if (nb.atmos_dominant) n.impulse = ImpulsiveNoise(0.02, 300.0);
	else if (nb.manmade_db > 45.0) n.impulse = ImpulsiveNoise(0.01, 100.0);
	else n.impulse = ImpulsiveNoise(0.0, 0.0);
	n.snr_db = 0;
	n.noise_ref_power = n3k / (1.0 + n.impulse.eps * n.impulse.gamma);
	n.interf_ref_rms = std::sqrt(n3k);
	n.clip_lim = 32767.0 / std::sqrt(n3k);   // only the int16 ceiling
	if (c.interference) {
		// amplitudes are x the 3 kHz noise RMS (a line of amp A has power A^2/2 of the 3 kHz noise power)
		if (c.st.noise == NoiseFloor::Business) {
			PowerlineComb pc; pc.amp = 1.0; n.comb.push_back(pc);
			std::mt19937_64 r(std::hash<std::string>()(c.call));
			n.cw.push_back(CwCarrier{400.0 + 2200.0 * std::uniform_real_distribution<double>(0, 1)(r), 0.7});
		} else if (c.st.noise == NoiseFloor::Residential) {
			PowerlineComb pc; pc.amp = 0.5; n.comb.push_back(pc);
		}
	}
	(void)cfg;
	return n;
}

// ---------------------------------------------------------------------------------------------------
// the mixer
// ---------------------------------------------------------------------------------------------------
struct Mixer {
	const Config &cfg;
	Shared &sh;
	Model model;
	int drv_version = -1;
	std::map<int, ClientP> st;                 // joined stations by id
	std::map<std::pair<int, int>, Pair> pairs; // (tx, rx)
	Pool pool;
	double n3k;                                // noise power in 3 kHz, int16 units^2
	long tick = 0;
	double sim_t = 0;
	// stats
	double work_s = 0, work_max_s = 0; long work_n = 0, late = 0;
	double load = 0;
	// the simulated clock: sim_t = anchor_sim + compress * (tick - anchor_tick) * block / fs. The web page
	// re-anchors it (jump, back to now, a new rate) through Shared's clock request.
	long anchor_tick = 0;
	double anchor_sim = 0, compress = 1;
	long clk_seen = 0;
	bool force_snap = false;

	Mixer(const Config &c, Shared &s, int threads)
	    : cfg(c), sh(s), model(c.khz, c.drv), pool(threads), n3k(std::pow(32768.0 * std::pow(10.0, c.noise_dbfs / 20.0), 2)),
	      anchor_sim(c.start_utc), compress(c.compress) {}

	double sim_utc_at(long k) const { return anchor_sim + compress * double(k - anchor_tick) * cfg.block / fs(); }

	void recompute_all()
	{
		for (auto &kv : pairs) kv.second.t_computed = -1e18;   // spread over the next ticks (32 pairs a tick)
		for (auto &kv : st) kv.second->noise_built_t = -1e18;
	}

	void apply_clock()
	{
		const long req = sh.clk_req.load();
		if (req == clk_seen) return;
		clk_seen = req;
		std::lock_guard<std::mutex> lk(sh.clk_mu);
		const double cur = sim_utc_at(tick);
		anchor_tick = tick;
		anchor_sim = sh.clk_now ? wall_utc() : sh.clk_jump ? sh.clk_to : cur;
		if (sh.clk_set_compress) compress = sh.clk_compress;
		sh.clk_jump = sh.clk_now = sh.clk_set_compress = false;
		recompute_all();
		force_snap = true;
		logf("clock: simulated UTC %s, x%g real time", utc_string(anchor_sim).c_str(), compress);
	}

	void publish_snapshot()
	{
		Snapshot s;
		s.tick = tick; s.sim_t = sim_t; s.compress = compress; s.load = load; s.late = late;
		const double tick_s = cfg.block / fs();
		for (auto &kv : st) {
			const Client &c = *kv.second;
			SnapStation e;
			e.id = c.id; e.call = c.call; e.keying = c.ptt_only ? "ptt" : "vox";
			e.lat = c.st.lat; e.lon = c.st.lon; e.tx_w = c.st.tx_w; e.noise_dbm = c.nb.total_dbm;
			e.noise = c.st.noise; e.ant = c.st.ant; e.keyed = c.keyed;
			e.since_tx_s = c.last_keyed_tick < 0 ? -1.0 : double(tick - c.last_keyed_tick) * tick_s;
			s.st.push_back(std::move(e));
		}
		for (auto &kv : pairs) {
			const Pair &p = kv.second;
			if (!p.computed) continue;
			SnapPair e;
			e.tx = p.tx; e.rx = p.rx; e.taps = int(p.ch.prop.paths.size());
			e.snr_db = p.link.snr_db > -900 ? p.link.snr_db : -999.0; e.dist_km = p.link.dist_km;
			e.verdict = p.link.verdict();
			e.mode = p.link.best >= 0 ? p.link.modes[size_t(p.link.best)].label() : std::string("-");
			e.audible = p.audible;
			s.pairs.push_back(std::move(e));
		}
		std::lock_guard<std::mutex> lk(sh.snap_mu);
		std::swap(sh.snap, s);   // the old snapshot is freed outside the lock
	}

	void update_drivers()
	{
		const int v = sh.drv_version.load();
		if (v == drv_version) return;
		drv_version = v;
		std::lock_guard<std::mutex> lk(sh.drv_mu);
		model = Model(cfg.khz, sh.drv);
		recompute_all();
		logf("propagation drivers: SFI %.0f, R12 %.0f, Kp %.1f%s", model.drv.sfi, model.drv.r12(), model.drv.kp, model.drv.es_random ? ", random sporadic-E on" : ", sporadic-E off");
	}

	void compute_pair(Pair &p)
	{
		const Client &a = *st[p.tx], &b = *st[p.rx];
		p.link = model.link(a.st, b.st, sim_t);
		p.t_computed = sim_t;
		p.computed = true;
		p.snr_db = std::min(60.0, p.link.snr_db);
		p.audible = p.link.snr_db >= cfg.min_snr;
		p.g_target = p.audible ? std::sqrt(n3k * std::pow(10.0, p.snr_db / 10.0)) : 0.0;
		Channel c = pair_channel(p.link, cfg);
		if (!p.audible) {   // drop the realisation: a later reopening starts clean, with no stale history
			p.s.reset(); p.old.reset(); p.tail = 0; p.g = 0;
			return;
		}
		if (!p.s) {
			p.ch = c;
			p.s.reset(new Stream(c, p.seed++));
			p.s->lookahead = size_t(cfg.lookahead);
			p.g = p.g_target;
		} else if (!same_structure(p.ch, c)) {
			p.ch = c;
			p.old = std::move(p.s);
			p.s.reset(new Stream(c, p.seed++));
			p.s->lookahead = size_t(cfg.lookahead);
			// pre-roll with the transmitter's recent on-air audio so the new realisation has the same history
			std::vector<float> scratch(kHist);
			p.s->process(a.hist.data(), scratch.data(), kHist);
			p.xf_done = 0;
		}
	}

	void build_noise(Client &c)
	{
		const IonoPoint ip = model.iono_at(c.st.lat, c.st.lon, sim_t);
		c.nb = noise_floor(c.st, cfg.khz / 1000.0, sim_t, ip.foF2);
		Channel n = noise_channel(c, c.nb, n3k, cfg);
		const bool rebuild = !c.noise || c.noise->ch.impulse.eps != n.impulse.eps || c.noise->ch.impulse.gamma != n.impulse.gamma;
		if (rebuild) c.noise.reset(new Stream(n, std::hash<std::string>()(c.call) ^ uint64_t(tick)));
		c.noise_built_t = sim_t;
	}

	void join(const ClientP &cp)
	{
		Client &c = *cp;
		c.joined = true;
		c.txblk.assign(size_t(cfg.block), 0);
		c.onair.assign(size_t(cfg.block), 0.f);
		c.hist.assign(kHist, 0.f);
		c.next_status_real = 0;   // a STATUS right away
		st[c.id] = cp;
		build_noise(c);
		for (auto &kv : st) {
			if (kv.first == c.id) continue;
			for (int dir = 0; dir < 2; dir++) {
				const int a = dir ? kv.first : c.id, b = dir ? c.id : kv.first;
				Pair &p = pairs[{a, b}];
				p.tx = a; p.rx = b;
				p.seed = std::hash<std::string>()(st[a]->call + ">" + st[b]->call);
				compute_pair(p);
				logf("  %s -> %s: %.0f km, SNR %.1f dB (%s), best mode %s%s", st[a]->call.c_str(), st[b]->call.c_str(), p.link.dist_km,
				     p.link.snr_db > -900 ? p.link.snr_db : -99.0, p.link.verdict(), p.link.best >= 0 ? p.link.modes[size_t(p.link.best)].label().c_str() : "-",
				     p.audible ? "" : " (below the cut-off: not computed)");
			}
		}
		logf("station %d %s on the air (%zu stations)", c.id, c.call.c_str(), st.size());
	}

	void leave(int id)
	{
		auto it = st.find(id);
		if (it == st.end()) return;
		logf("station %d %s left: %s", id, it->second->call.c_str(), it->second->why().c_str());
		for (auto p = pairs.begin(); p != pairs.end();) { if (p->first.first == id || p->first.second == id) p = pairs.erase(p); else ++p; }
		st.erase(it);
	}

	Json status_for(const Client &me)
	{
		Json j = Json::object();
		j.set("sim_utc", utc_string(sim_t)).set("sim_t", sim_t).set("centre_khz", cfg.khz).set("compression", compress);
		{
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			Json w = sh.wx_json.is_obj() ? sh.wx_json : Json::object();
			w.set("sfi", model.drv.sfi).set("r12", model.drv.r12()).set("kp", model.drv.kp).set("sporadic_e", model.drv.es_random);
			j.set("wx", w);
		}
		Json you = Json::object();
		you.set("id", me.id).set("call", me.call).set("keyed", me.keyed).set("noise_dbm_3k", me.nb.total_dbm).set("noise", noise_name(me.st.noise))
		   .set("underruns", me.underruns).set("overruns", me.overruns.load()).set("clipped_samples", me.clipped);
		j.set("you", you);
		Json arr = Json::array();
		for (auto &kv : st) {
			if (kv.first == me.id) continue;
			const Client &o = *kv.second;
			Json e = Json::object();
			e.set("id", o.id).set("call", o.call).set("lat", o.st.lat).set("lon", o.st.lon).set("keyed", o.keyed);
			auto side = [&](int a, int b) {
				Json s = Json::object();
				auto it = pairs.find({a, b});
				if (it == pairs.end() || !it->second.computed) return s;
				const Link &L = it->second.link;
				s.set("snr_db", L.snr_db > -900 ? L.snr_db : -999.0).set("verdict", L.verdict())
				 .set("mode", L.best >= 0 ? L.modes[size_t(L.best)].label() : std::string("-")).set("audible", it->second.audible)
				 .set("taps", int(it->second.ch.prop.paths.size()));
				e.set("dist_km", L.dist_km);
				return s;
			};
			e.set("from", side(o.id, me.id));   // what I hear from them
			e.set("to", side(me.id, o.id));     // what they hear from me
			arr.push(e);
		}
		j.set("stations", arr);
		Json sv = Json::object();
		sv.set("stations", int(st.size())).set("max_stations", cfg.max_stations).set("load", load).set("late_ticks", late);
		j.set("server", sv);
		return j;
	}

	// one tick of `block` samples
	void step()
	{
		const int B = cfg.block;
		apply_clock();
		sim_t = sim_utc_at(tick);
		update_drivers();

		// membership
		std::vector<ClientP> reg;
		{
			std::lock_guard<std::mutex> lk(sh.reg_mu);
			for (size_t i = 0; i < sh.registry.size();) {
				if (sh.registry[i]->dead) sh.registry.erase(sh.registry.begin() + long(i)); else i++;
			}
			reg = sh.registry;
		}
		std::set<int> live;
		for (auto &c : reg) live.insert(c->id);
		std::vector<int> gone;
		for (auto &kv : st) if (!live.count(kv.first)) gone.push_back(kv.first);
		for (int id : gone) leave(id);
		for (auto &c : reg) if (!c->joined) join(c);

		// propagation recompute, spread out: at most 32 pairs per tick
		int budget = 32;
		for (auto &kv : pairs) {
			if (budget <= 0) break;
			if (std::fabs(sim_t - kv.second.t_computed) >= cfg.recompute_s) { compute_pair(kv.second); budget--; }
		}
		for (auto &kv : st) if (std::fabs(sim_t - kv.second->noise_built_t) >= cfg.recompute_s) build_noise(*kv.second);

		// TX: take one block from each station, decide keying
		const long hang_samples = std::lround(cfg.vox_hang_s * fs());
		for (auto &kv : st) {
			Client &c = *kv.second;
			bool ptt = false, short_block = false;
			{
				std::lock_guard<std::mutex> lk(c.tx_mu);
				const size_t n = std::min(c.txq.size(), size_t(B));
				for (size_t i = 0; i < n; i++) { c.txblk[i] = c.txq[i]; ptt = ptt || c.txptt[i]; }
				for (size_t i = n; i < size_t(B); i++) c.txblk[i] = 0;
				c.txq.erase(c.txq.begin(), c.txq.begin() + long(n));
				c.txptt.erase(c.txptt.begin(), c.txptt.begin() + long(n));
				short_block = c.sent_audio && n < size_t(B);
			}
			if (short_block) c.underruns++;
			c.flag_underrun = short_block;
			c.blocks++;
			int peak = 0;
			for (int i = 0; i < B; i++) peak = std::max(peak, std::abs(int(c.txblk[size_t(i)])));
			const bool loud = !c.ptt_only && peak > cfg.vox_threshold;
			if (ptt || loud) c.hang = hang_samples; else if (c.hang > 0) c.hang -= B;
			c.keyed = ptt || loud || c.hang > 0;
			if (c.keyed) c.last_keyed_tick = tick;
			const float sc = float(1.0 / cfg.tx_ref_rms);
			for (int i = 0; i < B; i++) c.onair[size_t(i)] = c.keyed ? float(c.txblk[size_t(i)]) * sc : 0.f;
			std::move(c.hist.begin() + B, c.hist.end(), c.hist.begin());
			std::copy(c.onair.begin(), c.onair.end(), c.hist.end() - B);
		}

		// DSP jobs: every audible pair whose transmitter is on the air (or flushing its tail), and every
		// receiver's noise generator (skipped while that receiver is muted)
		std::vector<Pair *> pj;
		for (auto &kv : pairs) {
			Pair &p = kv.second;
			p.ran = false;
			if (!p.audible || !p.s) continue;
			const Client &a = *st[p.tx];
			if (a.keyed) p.tail = long(kHist);
			else if (p.tail > 0) p.tail -= B;
			else continue;
			pj.push_back(&p);
		}
		std::vector<Client *> nj;
		for (auto &kv : st) if (!kv.second->keyed) nj.push_back(kv.second.get());
		const std::vector<float> zeros(static_cast<size_t>(B), 0.f);
		const auto t0 = std::chrono::steady_clock::now();
		pool.run(pj.size() + nj.size(), [&](size_t i) {
			if (i < pj.size()) { Pair &p = *pj[i]; run_pair(p, st[p.tx]->onair.data(), B); p.ran = true; }
			else { Client &c = *nj[i - pj.size()]; c.noise_out.resize(size_t(B)); c.noise->process(zeros.data(), c.noise_out.data(), size_t(B)); }
		});
		const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		work_s += dt; work_max_s = std::max(work_max_s, dt); work_n++;

		// mix and send
		std::vector<double> acc(static_cast<size_t>(B));
		std::vector<int16_t> rx(static_cast<size_t>(B));
		std::vector<uint8_t> frame;
		const double now_real = double(now_ms()) / 1000.0;
		for (auto &kv : st) {
			Client &c = *kv.second;
			uint32_t flags = c.flag_underrun ? proto::kFlagUnderrun : 0u;
			if (c.keyed) { std::fill(rx.begin(), rx.end(), 0); flags |= proto::kFlagMuted; }
			else {
				for (int i = 0; i < B; i++) acc[size_t(i)] = c.noise_out[size_t(i)];
				for (auto &okv : st) {
					if (okv.first == c.id) continue;
					auto it = pairs.find({okv.first, c.id});
					if (it == pairs.end() || !it->second.ran) continue;
					const auto &o = it->second.out;
					for (int i = 0; i < B; i++) acc[size_t(i)] += o[size_t(i)];
				}
				for (int i = 0; i < B; i++) {
					double v = std::round(acc[size_t(i)]);
					if (v > 32767) { v = 32767; c.clipped++; } else if (v < -32767) { v = -32767; c.clipped++; }
					rx[size_t(i)] = int16_t(v);
				}
			}
			{
				std::lock_guard<std::mutex> lk(c.tx_mu);
				if (c.overrun_flag) { flags |= proto::kFlagOverrun; c.overrun_flag = false; }
			}
			frame.clear();
			proto::audio_frame(frame, uint64_t(tick), flags, rx.data(), rx.size());
			if (c.want_status.exchange(false) || now_real >= c.next_status_real) {
				proto::frame(frame, proto::STATUS, status_for(c).dump());
				c.next_status_real = now_real + cfg.status_every_s;
			}
			c.send(frame, size_t(proto::kRate) * 2 * 5);
		}
		if (cfg.web && (force_snap || tick % 10 == 0)) {
			publish_snapshot();
			if (force_snap) { force_snap = false; sh.clk_done = clk_seen; }
		}
		tick++;
	}
};

// ---------------------------------------------------------------------------------------------------
// space weather: manual values, or NOAA SWPC with cache and fallback
// ---------------------------------------------------------------------------------------------------
// Derive the propagation drivers from the settings and the last SWPC load, record where each value came
// from, and hand them to the mixer (drv_version). Caller holds sh.drv_mu.
static void apply_settings_locked(Shared &sh)
{
	const Settings &s = sh.set;
	const atmos::swpc::SpaceWeather *sw = s.wx_swpc && sh.have_sw ? &sh.sw : nullptr;
	Drivers d;
	d.foF2_mhz = s.foF2; d.foE_mhz = s.foE; d.hmF2_km = s.hmF2; d.foEs_mhz = s.foEs; d.muf3000_mhz = s.muf3000;
	d.es_random = s.es_random; d.es_seed = s.es_seed;
	Json w = Json::object();
	auto pick = [&](int k, const char *name, bool set, double manual, const atmos::swpc::Value *v, double &dst) {
		std::string src, kind;
		dst = manual;
		if (!s.wx_swpc) { src = kind = set ? "manual" : "default"; }
		else if (set) { src = kind = "manual"; }
		else if (v && v->v >= 0) {
			dst = v->v;
			kind = v->source == "swpc" ? "swpc" : "cache";
			src = v->source == "swpc" ? "swpc" : "swpc cache (" + std::to_string(long(v->age_s / 3600)) + " h old)";
			if (!v->time_tag.empty()) src += ", " + v->time_tag;
		} else { src = "default (no SWPC data)"; kind = "default"; }
		w.set(std::string(name) + "_source", src);
		sh.wx_kind[k] = kind;
		return src;
	};
	const std::string s1 = pick(0, "sfi", s.sfi_set, s.sfi, sw ? &sw->sfi : nullptr, d.sfi);
	const std::string s2 = pick(1, "kp", s.kp_set, s.kp, sw ? &sw->kp : nullptr, d.kp);
	std::string s3;
	if (s.ssn_set) { d.ssn = s.ssn; s3 = sh.wx_kind[2] = "manual"; }
	else if (sw && sw->ssn.v >= 0) {
		d.ssn = sw->ssn.v;
		s3 = sw->ssn.source == "swpc" ? "swpc" : "swpc cache";
		sh.wx_kind[2] = sw->ssn.source == "swpc" ? "swpc" : "cache";
		s3 += ", " + sw->ssn.time_tag;
	} else { d.ssn = -1; s3 = "derived from SFI (ITU-R P.371)"; sh.wx_kind[2] = "derived"; }
	w.set("ssn_source", s3);
	logf("space weather: SFI %.0f [%s], Kp %.2f [%s], R12 %.0f [%s]", d.sfi, s1.c_str(), d.kp, s2.c_str(), d.r12(), s3.c_str());
	sh.drv = d;
	sh.wx_json = w;
	sh.drv_version++;
}

// One SWPC load (network allowed, or the cache only), recorded in sh. Called without sh.drv_mu held.
static void load_swpc(const Config &cfg, Shared &sh, bool network, bool force)
{
	std::vector<std::string> notes;
	auto log = [&notes](const std::string &m) { logf("%s", m.c_str()); notes.push_back(m); };
	const auto sw = atmos::swpc::load(cfg.cache_dir, network, log, force);
	std::lock_guard<std::mutex> lk(sh.drv_mu);
	sh.sw = sw;
	sh.have_sw = sw.sfi.v >= 0 || sw.kp.v >= 0 || sw.ssn.v >= 0;
	sh.sw_wall = wall_utc();
	sh.sw_notes = notes;
	apply_settings_locked(sh);
}

// The space-weather thread: refreshes SWPC every 15 minutes while the source is SWPC, and at once when the
// web page asks (POST /api/swpc/refresh, or switching the source to SWPC). The fetch never runs on the
// mixer or the web thread.
static void wx_thread(const Config &cfg, Shared &sh)
{
	auto next = std::chrono::steady_clock::now() + std::chrono::minutes(15);
	std::unique_lock<std::mutex> lk(sh.drv_mu);
	while (!g_stop) {
		sh.wx_cv.wait_for(lk, std::chrono::milliseconds(500));
		if (g_stop) break;
		const bool due = sh.refresh_req || (sh.set.wx_swpc && std::chrono::steady_clock::now() >= next);
		if (!due) continue;
		const bool force = sh.refresh_force;
		sh.refresh_req = sh.refresh_force = false;
		sh.sw_fetching = true;
		lk.unlock();
		load_swpc(cfg, sh, true, force);
		lk.lock();
		sh.sw_fetching = false;
		next = std::chrono::steady_clock::now() + std::chrono::minutes(15);
	}
}

// ---------------------------------------------------------------------------------------------------
// the web page and its JSON API (docs/server.md "Web page and JSON API"). Runs on its own thread
// (http::serve); it reads the mixer's snapshot and the shared settings under short locks and never waits
// on the mixer, except up to 300 ms for a clock change to be applied so the reply can show it.
// ---------------------------------------------------------------------------------------------------
static const char kWebPage[] =
#include "web_ui.inc"
    ;

static const char *antenna_name(AntennaType t)
{
	switch (t) {
		case AntennaType::Isotropic: return "isotropic";
		case AntennaType::Dipole: return "dipole";
		case AntennaType::Vertical: return "vertical";
		case AntennaType::Yagi: return "yagi";
		case AntennaType::Loop: return "loop";
	}
	return "?";
}

struct Web {
	const Config &cfg;
	Shared &sh;
	double started_wall;
	std::chrono::steady_clock::time_point last_forced{};

	static Json opt(double v) { return v > 0 ? Json(v) : Json(); }

	Json state()
	{
		Snapshot snap;
		{ std::lock_guard<std::mutex> lk(sh.snap_mu); snap = sh.snap; }
		Settings set; Drivers drv; Json wxj; std::string kind[3]; bool have_sw, fetching; atmos::swpc::SpaceWeather sw; double sw_wall;
		std::vector<std::string> notes;
		{
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			set = sh.set; drv = sh.drv; wxj = sh.wx_json; for (int k = 0; k < 3; k++) kind[k] = sh.wx_kind[k];
			have_sw = sh.have_sw; fetching = sh.sw_fetching; sw = sh.sw; sw_wall = sh.sw_wall; notes = sh.sw_notes;
		}
		const double wall = wall_utc();
		Json j = Json::object();
		j.set("version", ATMOS_VERSION).set("server", kVersionString).set("auth_required", !cfg.web_token.empty());
		j.set("centre_khz", cfg.khz).set("centre_khz_live", false).set("segment_lo_khz", cfg.khz - 1.5).set("segment_hi_khz", cfg.khz + 1.5);

		Json clk = Json::object();
		clk.set("sim_utc", utc_string(snap.sim_t)).set("sim_t", snap.sim_t).set("compress", snap.compress)
		   .set("wall_utc", utc_string(wall)).set("wall_t", wall).set("offset_s", snap.sim_t - wall)
		   .set("live", snap.compress == 1 && std::fabs(snap.sim_t - wall) < 5);
		j.set("clock", clk);

		Json wx = Json::object();
		auto val = [](double v, const std::string &k, const std::string &text, bool is_set, double manual) {
			Json e = Json::object();
			e.set("value", v).set("source", k).set("text", text).set("manual", is_set ? Json(manual) : Json());
			return e;
		};
		wx.set("source", set.wx_swpc ? "swpc" : "manual");
		wx.set("sfi", val(drv.sfi, kind[0], wxj["sfi_source"].string_or(""), set.sfi_set, set.sfi));
		wx.set("kp", val(drv.kp, kind[1], wxj["kp_source"].string_or(""), set.kp_set, set.kp));
		wx.set("r12", val(drv.r12(), kind[2], wxj["ssn_source"].string_or(""), set.ssn_set, set.ssn));
		Json sj = Json::object();
#ifdef ATMOS_NO_CURL
		sj.set("network", false);
#else
		sj.set("network", true);
#endif
		sj.set("available", have_sw).set("fetching", fetching).set("loaded_utc", have_sw ? Json(utc_string(sw_wall)) : Json());
		auto swv = [&](const atmos::swpc::Value &v) {
			Json e = Json::object();
			e.set("value", v.v >= 0 ? Json(v.v) : Json()).set("source", v.source.empty() ? "none" : v.source)
			 .set("age_s", v.v >= 0 ? Json(v.age_s + (wall - sw_wall)) : Json()).set("time_tag", v.time_tag);
			return e;
		};
		sj.set("sfi", swv(sw.sfi)).set("kp", swv(sw.kp)).set("ssn", swv(sw.ssn));
		Json nj = Json::array();
		for (auto &n : notes) nj.push(n);
		sj.set("notes", nj);
		wx.set("swpc", sj);
		j.set("wx", wx);

		// the ionosphere at a reference point: the middle of the connected stations, or 40N 95W with none
		ParametricIono pi(drv);
		double rlat = 40, rlon = -95;
		std::string what = "default point (no stations)";
		if (!snap.st.empty()) {
			rlat = rlon = 0;
			for (auto &e : snap.st) { rlat += e.lat; rlon += e.lon; }
			rlat /= double(snap.st.size()); rlon /= double(snap.st.size());
			what = snap.st.size() == 1 ? "at " + snap.st[0].call : "midpoint of " + std::to_string(snap.st.size()) + " stations";
		}
		const IonoPoint ip = pi.at(rlat, rlon, snap.sim_t);
		Json io = Json::object();
		io.set("ref", Json::object().set("lat", rlat).set("lon", rlon).set("what", what));
		auto iv = [](double v, double ov) { return Json::object().set("value", v).set("override", ov > 0 ? Json(ov) : Json()); };
		io.set("foF2", iv(ip.foF2, set.foF2)).set("foE", iv(ip.foE, set.foE)).set("hmF2", iv(ip.hmF2, set.hmF2))
		  .set("foEs", iv(ip.foEs, set.foEs)).set("muf3000", iv(ip.foF2 * ip.m3000, set.muf3000)).set("m3000", ip.m3000);
		j.set("iono", io);
		j.set("sporadic_e", Json::object().set("random", set.es_random).set("seed", double(set.es_seed)).set("fixed_foEs", opt(set.foEs)));

		Json sa = Json::array();
		for (auto &e : snap.st) {
			const IonoPoint p = pi.at(e.lat, e.lon, snap.sim_t);
			Json a = Json::object();
			a.set("type", antenna_name(e.ant.type)).set("height_m", e.ant.height_m);
			if (e.ant.type == AntennaType::Yagi) a.set("gain_dbi", e.ant.gain_dbi).set("azimuth_deg", e.ant.azimuth_deg);
			Json o = Json::object();
			o.set("id", e.id).set("call", e.call).set("lat", e.lat).set("lon", e.lon).set("noise", noise_name(e.noise)).set("antenna", a)
			 .set("tx_w", e.tx_w).set("keying", e.keying).set("keyed", e.keyed).set("last_tx_s", e.since_tx_s >= 0 ? Json(e.since_tx_s) : Json())
			 .set("noise_dbm_3k", e.noise_dbm).set("foF2", p.foF2).set("muf3000", p.foF2 * p.m3000);
			sa.push(o);
		}
		j.set("stations", sa);
		Json pa = Json::array();
		for (auto &p : snap.pairs)
			pa.push(Json::object().set("from", p.tx).set("to", p.rx).set("snr_db", p.snr_db).set("verdict", p.verdict).set("mode", p.mode)
			            .set("audible", p.audible).set("dist_km", p.dist_km).set("taps", p.taps));
		j.set("paths", pa);
		j.set("stats", Json::object().set("stations", int(snap.st.size())).set("max_stations", cfg.max_stations).set("load", snap.load)
		                   .set("late_ticks", snap.late).set("uptime_s", wall - started_wall).set("tick", snap.tick));
		return j;
	}

	static http::Response json(int status, const Json &j) { http::Response r; r.status = status; r.body = j.dump(); return r; }
	static http::Response error(int status, const std::string &m) { return json(status, Json::object().set("error", m)); }

	bool authorized(const http::Request &rq) const
	{
		if (cfg.web_token.empty()) return true;
		const std::string want = "Bearer " + cfg.web_token, &got = rq.header("authorization");
		unsigned char diff = got.size() == want.size() ? 0 : 1;   // constant time over the expected length
		for (size_t i = 0; i < want.size(); i++) diff |= static_cast<unsigned char>(want[i] ^ (i < got.size() ? got[i] : 0));
		return diff == 0;
	}

	http::Response post_settings(const http::Request &rq)
	{
		Json j;
		try { j = Json::parse(rq.body); } catch (const std::exception &e) { return error(400, std::string("body is not JSON: ") + e.what()); }
		if (!j.is_obj()) return error(400, "body must be a JSON object of settings");
		struct Opt { bool has = false, clear = false; double v = 0; };
		Opt sfi, kp, ssn, foF2, foE, hmF2, foEs, muf;
		bool has_src = false, src_swpc = false, has_es = false, es = false, has_seed = false, has_utc = false, utc_now = false, has_comp = false;
		uint64_t seed = 0;
		double utc_t = 0, comp = 1;
		std::string e;
		for (auto &kv : j.obj) {
			const std::string &k = kv.first;
			const Json &v = kv.second;
			auto num = [&](Opt &o, const Limit &l, bool is_override) {
				if (v.is_null()) { o.has = o.clear = true; return true; }
				if (!v.is_num()) { e = k + " must be a number or null"; return false; }
				if (!in_limit(l, v.num, e, is_override)) return false;
				o.has = true; o.clear = is_override && v.num == 0; o.v = v.num;
				return true;
			};
			bool ok = true;
			if (k == "wx_source") {
				const std::string m = v.string_or("");
				if (m != "swpc" && m != "manual") { e = "wx_source must be \"swpc\" or \"manual\""; ok = false; }
				has_src = true; src_swpc = m == "swpc";
			}
			else if (k == "sfi") ok = num(sfi, kLimSfi, false);
			else if (k == "kp") ok = num(kp, kLimKp, false);
			else if (k == "ssn" || k == "r12") ok = num(ssn, kLimSsn, false);
			else if (k == "foF2") ok = num(foF2, kLimFoF2, true);
			else if (k == "foE") ok = num(foE, kLimFoE, true);
			else if (k == "hmF2") ok = num(hmF2, kLimHmF2, true);
			else if (k == "foEs") ok = num(foEs, kLimFoEs, true);
			else if (k == "muf3000") ok = num(muf, kLimMuf, true);
			else if (k == "sporadic_e") {
				if (v.type != Json::Bool) { e = "sporadic_e must be true or false"; ok = false; }
				has_es = true; es = v.b;
			}
			else if (k == "es_seed") {
				if (!v.is_num() || v.num < 0 || v.num > 9007199254740991.0 || v.num != std::floor(v.num)) { e = "es_seed must be a non-negative integer"; ok = false; }
				else { has_seed = true; seed = uint64_t(v.num); }
			}
			else if (k == "utc") {
				const std::string t = v.string_or("");
				if (t == "now") { has_utc = utc_now = true; }
				else if (!parse_utc(t, utc_t) || utc_t < utc_seconds(1950, 1, 1) || utc_t >= utc_seconds(2100, 1, 1)) {
					e = "utc must be \"now\" or \"YYYY-MM-DD HH:MM\" (UTC, 1950-2099)"; ok = false;
				} else has_utc = true;
			}
			else if (k == "compress") {
				if (!v.is_num()) { e = "compress must be a number"; ok = false; }
				else if (!(v.num > 0) || !in_limit(kLimCompress, v.num, e)) { if (e.empty()) e = "compress must be > 0"; ok = false; }
				else { has_comp = true; comp = v.num; }
			}
			else if (k == "centre_khz" || k == "khz")
				return error(409, "the centre frequency cannot be changed while the server runs: stations read it once, when they "
				                  "connect (WELCOME), and would keep showing the old one. Restart the server with --khz.");
			else return error(400, "unknown setting '" + k + "'");
			if (!ok) return error(400, e);
		}
		std::string shown = rq.body.substr(0, 300);
		for (char &c : shown) if (c == '\n' || c == '\r') c = ' ';
		logf("web: settings from %s: %s", rq.peer.c_str(), shown.c_str());

		const bool wx_change = has_src || sfi.has || kp.has || ssn.has || foF2.has || foE.has || hmF2.has || foEs.has || muf.has || has_es || has_seed;
		if (wx_change) {
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			Settings &s = sh.set;
			if (has_src && src_swpc != s.wx_swpc) {
				if (!src_swpc) {
					// to manual: start from the values in use, so the band does not jump unless told to
					s.sfi = sh.drv.sfi; s.kp = sh.drv.kp; s.sfi_set = s.kp_set = true;
					s.ssn_set = sh.drv.ssn >= 0; s.ssn = sh.drv.ssn;
				} else {
					// to SWPC: the fetched values take over (values given in this same request still win)
					s.sfi_set = s.kp_set = s.ssn_set = false;
					sh.refresh_req = true;    // fetch whatever is due (not forced)
				}
				s.wx_swpc = src_swpc;
			}
			auto setv = [](const Opt &o, double &dst, bool &flag, double dflt) {
				if (!o.has) return;
				if (o.clear) { dst = dflt; flag = false; } else { dst = o.v; flag = true; }
			};
			setv(sfi, s.sfi, s.sfi_set, 120); setv(kp, s.kp, s.kp_set, 2); setv(ssn, s.ssn, s.ssn_set, -1);
			auto seto = [](const Opt &o, double &dst) { if (o.has) dst = o.clear ? 0 : o.v; };
			seto(foF2, s.foF2); seto(foE, s.foE); seto(hmF2, s.hmF2); seto(foEs, s.foEs); seto(muf, s.muf3000);
			if (has_es) s.es_random = es;
			if (has_seed) s.es_seed = seed;
			apply_settings_locked(sh);
		}
		sh.wx_cv.notify_all();
		if (has_utc || has_comp) {
			long req;
			{
				std::lock_guard<std::mutex> lk(sh.clk_mu);
				if (has_utc) { sh.clk_now = utc_now; sh.clk_jump = !utc_now; sh.clk_to = utc_t; }
				if (has_comp) { sh.clk_set_compress = true; sh.clk_compress = comp; }
				req = ++sh.clk_req;
			}
			const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
			while (sh.clk_done.load() < req && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return json(200, state());
	}

	http::Response post_refresh(const http::Request &rq)
	{
		// forced fetches at most once a minute: the page may be public, and NOAA's servers are not ours to hammer.
		// Inside the minute the refresh still runs, but each file is fetched only when its normal interval is due.
		const auto now = std::chrono::steady_clock::now();
		const bool force = now - last_forced >= std::chrono::seconds(60);
		if (force) last_forced = now;
		logf("web: SWPC refresh from %s%s", rq.peer.c_str(), force ? "" : " (within a minute of the last: cache intervals apply)");
		{
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			Settings &s = sh.set;
			s.wx_swpc = true;
			s.sfi_set = s.kp_set = s.ssn_set = false;
			sh.refresh_req = true;
			sh.refresh_force = sh.refresh_force || force;
			sh.sw_fetching = true;
			apply_settings_locked(sh);   // the last load (if any) applies at once; the fetch result follows
		}
		sh.wx_cv.notify_all();
		Json st = state();
		st.set("forced", force);
		return json(202, st);
	}

	http::Response handle(const http::Request &rq)
	{
		const bool get = rq.method == "GET" || rq.method == "HEAD";
		auto only = [&](const char *allow) {
			http::Response r = error(405, std::string("method not allowed here; use ") + allow);
			r.headers.push_back({"Allow", allow});
			return r;
		};
		if (rq.path == "/" || rq.path == "/index.html") {
			if (!get) return only("GET, HEAD");
			http::Response r;
			r.content_type = "text/html; charset=utf-8";
			r.body = kWebPage;
			r.headers = {{"Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
			                                         "connect-src 'self'; img-src data:; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"},
			             {"Referrer-Policy", "no-referrer"}, {"X-Frame-Options", "DENY"}};
			return r;
		}
		if (rq.path == "/healthz") {
			if (!get) return only("GET, HEAD");
			http::Response r; r.content_type = "text/plain; charset=utf-8"; r.body = "ok\n";
			return r;
		}
		if (rq.path == "/api/state") {
			if (!get) return only("GET, HEAD");
			return json(200, state());
		}
		if (rq.path == "/api/settings" || rq.path == "/api/swpc/refresh") {
			if (rq.method != "POST") return only("POST");
			if (!authorized(rq)) {
				http::Response r = error(401, "changes need the server's token: send Authorization: Bearer <token>");
				r.headers.push_back({"WWW-Authenticate", "Bearer realm=\"atmos\""});
				logf("web: refused a change from %s (no or wrong token)", rq.peer.c_str());
				return r;
			}
			// JSON only: a cross-site form cannot send this type without a CORS preflight, which is never answered
			if (http::lower(rq.header("content-type")).compare(0, 16, "application/json") != 0)
				return error(415, "send the request with Content-Type: application/json");
			return rq.path == "/api/settings" ? post_settings(rq) : post_refresh(rq);
		}
		return error(404, "not found: " + rq.path.substr(0, 200));
	}
};

// ---------------------------------------------------------------------------------------------------
// CPU benchmark: N stations, all transmitting noise, every ordered pair computed, nobody muted
// ---------------------------------------------------------------------------------------------------
static int run_bench(Config cfg)
{
	const int N = cfg.bench;
	const int B = cfg.block;
	const double audio_s = cfg.bench_s;
	const long ticks = std::lround(audio_s * fs() / B);
	std::printf("%s CPU benchmark: %d stations, %d ordered pairs, %.0f s of audio, block %d, lookahead %d, fading %s, one thread\n",
	            kVersionString, N, N * (N - 1), audio_s, B, cfg.lookahead, cfg.fading ? "on" : "off");
	Model model(cfg.khz, cfg.drv);
	std::vector<Station> stn(static_cast<size_t>(N));
	std::mt19937_64 r(42);
	for (int i = 0; i < N; i++) {   // scattered over North America and Europe so many links are open
		stn[size_t(i)].name = "S" + std::to_string(i);
		const bool eu = i % 3 == 2;
		stn[size_t(i)].lat = eu ? std::uniform_real_distribution<double>(40, 58)(r) : std::uniform_real_distribution<double>(28, 50)(r);
		stn[size_t(i)].lon = eu ? std::uniform_real_distribution<double>(-8, 25)(r) : std::uniform_real_distribution<double>(-122, -72)(r);
	}
	const double t = cfg.start_utc;
	std::vector<Pair> pairs;
	std::map<size_t, int> taps_hist;
	const auto tl0 = std::chrono::steady_clock::now();
	for (int a = 0; a < N; a++) for (int b = 0; b < N; b++) {
		if (a == b) continue;
		Pair p; p.tx = a; p.rx = b;
		p.link = model.link(stn[size_t(a)], stn[size_t(b)], t);
		p.ch = pair_channel(p.link, cfg);
		// worst case: every pair carries audio whatever its SNR
		p.s.reset(new Stream(p.ch, uint64_t(a * 1000 + b)));
		p.s->lookahead = size_t(cfg.lookahead);
		p.g = p.g_target = 100.0;
		taps_hist[p.ch.prop.paths.size()]++;
		pairs.push_back(std::move(p));
	}
	const double link_us = std::chrono::duration<double>(std::chrono::steady_clock::now() - tl0).count() * 1e6 / double(pairs.size());
	std::printf("propagation: %.1f us per link (model.link + to_channel)\n", link_us);
	std::printf("taps per pair:");
	for (auto &kv : taps_hist) std::printf("  %zu taps x%d", kv.first, kv.second);
	std::printf("\n");
	// listeners' noise generators (residential: comb + light static)
	std::vector<std::unique_ptr<Stream>> noise;
	for (int i = 0; i < N; i++) {
		Client c; c.call = stn[size_t(i)].name; c.st = stn[size_t(i)]; c.interference = true;
		const NoiseBudget nb = noise_floor(c.st, cfg.khz / 1000.0, t, model.iono_at(c.st.lat, c.st.lon, t).foF2);
		noise.emplace_back(new Stream(noise_channel(c, nb, 1000.0, cfg), uint64_t(i)));
	}
	std::vector<std::vector<float>> tx(static_cast<size_t>(N), std::vector<float>(static_cast<size_t>(B)));
	std::normal_distribution<double> g(0, 1);
	std::vector<float> zeros(static_cast<size_t>(B), 0.f), nout(static_cast<size_t>(B));
	double pair_s = 0, noise_s = 0;
	std::vector<double> per_taps_s(8, 0.0); std::vector<long> per_taps_n(8, 0);
	for (long k = 0; k < ticks; k++) {
		for (auto &v : tx) for (auto &x : v) x = float(g(r));
		auto t0 = std::chrono::steady_clock::now();
		for (auto &p : pairs) {
			const auto tp = std::chrono::steady_clock::now();
			run_pair(p, tx[size_t(p.tx)].data(), B);
			const size_t nt = std::min<size_t>(7, p.ch.prop.paths.size());
			per_taps_s[nt] += std::chrono::duration<double>(std::chrono::steady_clock::now() - tp).count(); per_taps_n[nt]++;
		}
		auto t1 = std::chrono::steady_clock::now();
		for (auto &n : noise) n->process(zeros.data(), nout.data(), size_t(B));
		auto t2 = std::chrono::steady_clock::now();
		pair_s += std::chrono::duration<double>(t1 - t0).count();
		noise_s += std::chrono::duration<double>(t2 - t1).count();
	}
	const double per_pair = pair_s / double(pairs.size()) / audio_s;   // fraction of one core per pair (real time)
	const double per_listener = noise_s / double(N) / audio_s;
	std::printf("one pair direction:  %.2f %% of one core (mean over all pairs)\n", 100 * per_pair);
	for (size_t nt = 0; nt < per_taps_s.size(); nt++) if (per_taps_n[nt])
		std::printf("   with %zu taps:     %.2f %% of one core\n", nt, 100 * per_taps_s[nt] / double(per_taps_n[nt]) * double(ticks) / audio_s);
	std::printf("one listener's noise: %.2f %% of one core\n", 100 * per_listener);
	std::printf("all keyed at once (worst case), N stations need N(N-1) x pair + N x noise:\n");
	for (int n : {4, 8, 12, 16, 20, 24, 32}) {
		const double cores = n * (n - 1) * per_pair + n * per_listener;
		std::printf("   N=%2d  %.2f cores\n", n, cores);
	}
	std::printf("typical (one station keyed at a time), N stations need (N-1) x pair + (N-1) x noise:\n");
	for (int n : {16, 32, 64}) std::printf("   N=%2d  %.2f cores\n", n, (n - 1) * (per_pair + per_listener));
	return 0;
}

// ---------------------------------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------------------------------
static void usage()
{
	std::printf(
	    "usage: atmos-server [options]\n"
	    "  One simulated 3 kHz HF segment shared by networked stations (atmos flavor 2). Protocol: docs/server.md.\n"
	    "\n"
	    "  --now                 model the band as it is right now: the clock at the current UTC, space weather\n"
	    "                        from NOAA SWPC (cached; offline falls back to the cache, then to defaults)\n"
	    "  --khz F               centre frequency of the segment, 1000-30000 kHz (default 14300)\n"
	    "  --utc \"Y-M-D H:M\"     simulated UTC at start (default: now)\n"
	    "  --compress X          propagation clock runs X times real time (audio is always real time; default 1)\n"
	    "  --wx manual|swpc      space weather source (default manual; --now implies swpc)\n"
	    "  --sfi N --kp N --ssn N  manual space weather (defaults SFI 120, Kp 2, R12 from SFI); with --wx swpc a\n"
	    "                        value given here overrides the fetched one\n"
	    "  --foF2 MHz --foE MHz --hmF2 km --foEs MHz --muf3000 MHz   global ionosphere overrides (see proptable)\n"
	    "  --no-es | --es-seed N random sporadic-E patches off / their seed\n"
	    "  --cache DIR           SWPC cache directory (default $XDG_CACHE_HOME/atmos or ~/.cache/atmos)\n"
	    "\n"
	    "  --bind ADDR           listen address (default 127.0.0.1; use 0.0.0.0 for the LAN)\n"
	    "  --port N              TCP port (default 7373; 0 = any free port, printed on stdout)\n"
	    "  --max-stations N      station cap (default 16; see docs/server.md for the CPU budget)\n"
	    "  --threads N           DSP worker threads besides the mixer (default cores-1)\n"
	    "  --block N             samples per tick at 9600 Hz (default 192 = 20 ms)\n"
	    "  --noise-dbfs dB       every receiver's noise floor in 3 kHz, dBFS (default -60)\n"
	    "  --tx-ref-rms N        TX audio RMS that means full rated power (default 5657 = a sine peaking at 8000)\n"
	    "  --min-snr dB          links below this SNR (3 kHz) are not computed at all (default -40)\n"
	    "  --recompute S         per-pair propagation recompute interval, simulated seconds (default 60)\n"
	    "  --lookahead N         channel Hilbert lookahead, samples of latency (default 128)\n"
	    "  --vox-threshold N     |sample| that keys a VOX station (default 500)   --vox-hang S (default 0.02)\n"
	    "  --no-fading           levels only: no multipath, no Doppler (for calibration)\n"
	    "  --no-interference     no site interference for anybody\n"
	    "  --status-every S      seconds between unsolicited STATUS messages (default 5)\n"
	    "  --idle-timeout S      drop a station that sends nothing for this long (default 30)\n"
	    "  --bench N [--bench-seconds S]   CPU benchmark with N stations, all keyed; prints and exits\n"
	    "\n"
	    "  Web page and JSON API (docs/server.md): live state, and changes to the space weather, the ionosphere\n"
	    "  overrides, sporadic E and the simulated clock while the server runs.\n"
	    "  --web-port N          HTTP port (default 8080; 0 = any free port, printed on stdout as `web ADDR PORT`)\n"
	    "  --web-bind ADDR       HTTP listen address (default 0.0.0.0: ALL interfaces)\n"
	    "  --web-token SECRET    every change (POST) needs \"Authorization: Bearer SECRET\"; reads stay open.\n"
	    "                        Also taken from $ATMOS_WEB_TOKEN. WITHOUT A TOKEN, ANYONE WHO CAN REACH THE PORT\n"
	    "                        CAN CHANGE THE BAND. Plain HTTP: the token crosses the network in the clear.\n"
	    "  --no-web              no web page\n");
}

int main(int argc, char **argv)
{
	Config cfg;
	std::string wx_mode = "manual";
	bool now = false, utc_given = false;
	auto need = [&](int &i) -> const char * { if (i + 1 >= argc) { std::fprintf(stderr, "missing value after %s\n", argv[i]); std::exit(2); } return argv[++i]; };
	for (int i = 1; i < argc; i++) {
		const std::string a = argv[i];
		if (a == "--now") now = true;
		else if (a == "--khz") cfg.khz = std::atof(need(i));
		else if (a == "--utc") {
			const std::string v = need(i);
			if (v == "now") cfg.start_now = true;
			else if (!parse_utc(v, cfg.start_utc)) { std::fprintf(stderr, "bad --utc '%s' (YYYY-MM-DD HH:MM)\n", v.c_str()); return 2; }
			else { cfg.start_now = false; utc_given = true; }
		}
		else if (a == "--compress") cfg.compress = std::atof(need(i));
		else if (a == "--wx") wx_mode = need(i);
		else if (a == "--sfi") { cfg.drv.sfi = std::atof(need(i)); cfg.sfi_set = true; }
		else if (a == "--kp") { cfg.drv.kp = std::atof(need(i)); cfg.kp_set = true; }
		else if (a == "--ssn") { cfg.drv.ssn = std::atof(need(i)); cfg.ssn_set = true; }
		else if (a == "--foF2") cfg.drv.foF2_mhz = std::atof(need(i));
		else if (a == "--foE") cfg.drv.foE_mhz = std::atof(need(i));
		else if (a == "--hmF2") cfg.drv.hmF2_km = std::atof(need(i));
		else if (a == "--foEs") cfg.drv.foEs_mhz = std::atof(need(i));
		else if (a == "--muf3000") cfg.drv.muf3000_mhz = std::atof(need(i));
		else if (a == "--no-es") cfg.drv.es_random = false;
		else if (a == "--es-seed") cfg.drv.es_seed = std::strtoull(need(i), nullptr, 10);
		else if (a == "--cache") cfg.cache_dir = need(i);
		else if (a == "--bind") cfg.bind = need(i);
		else if (a == "--port") cfg.port = std::atoi(need(i));
		else if (a == "--max-stations") cfg.max_stations = std::atoi(need(i));
		else if (a == "--threads") cfg.threads = std::atoi(need(i));
		else if (a == "--block") cfg.block = std::atoi(need(i));
		else if (a == "--noise-dbfs") cfg.noise_dbfs = std::atof(need(i));
		else if (a == "--tx-ref-rms") cfg.tx_ref_rms = std::atof(need(i));
		else if (a == "--min-snr") cfg.min_snr = std::atof(need(i));
		else if (a == "--recompute") cfg.recompute_s = std::atof(need(i));
		else if (a == "--lookahead") cfg.lookahead = std::atoi(need(i));
		else if (a == "--vox-threshold") cfg.vox_threshold = std::atoi(need(i));
		else if (a == "--vox-hang") cfg.vox_hang_s = std::atof(need(i));
		else if (a == "--no-fading") cfg.fading = false;
		else if (a == "--no-interference") cfg.interference = false;
		else if (a == "--status-every") cfg.status_every_s = std::atof(need(i));
		else if (a == "--idle-timeout") cfg.idle_timeout_s = std::atof(need(i));
		else if (a == "--bench") cfg.bench = std::atoi(need(i));
		else if (a == "--bench-seconds") cfg.bench_s = std::atof(need(i));
		else if (a == "--web-port") cfg.web_port = std::atoi(need(i));
		else if (a == "--web-bind") cfg.web_bind = need(i);
		else if (a == "--web-token") cfg.web_token = need(i);
		else if (a == "--no-web") cfg.web = false;
		else if (a == "-h" || a == "--help") { usage(); return 0; }
		else if (a == "--version") { std::printf("%s\n", kVersionString); return 0; }
		else { std::fprintf(stderr, "atmos-server: unknown option %s (--help)\n", a.c_str()); return 2; }
	}
	if (now) { wx_mode = "swpc"; if (!utc_given) cfg.start_now = true; }
	if (wx_mode != "manual" && wx_mode != "swpc") { std::fprintf(stderr, "--wx manual|swpc\n"); return 2; }
	cfg.wx_swpc = wx_mode == "swpc";
	if (!(cfg.khz >= 1000 && cfg.khz <= 30000)) { std::fprintf(stderr, "--khz must be 1000-30000\n"); return 2; }
	if (cfg.block < 16 || cfg.block > 4800) { std::fprintf(stderr, "--block must be 16-4800\n"); return 2; }
	if (cfg.max_stations < 2) { std::fprintf(stderr, "--max-stations must be >= 2\n"); return 2; }
	if (!(cfg.compress > 0)) { std::fprintf(stderr, "--compress must be > 0\n"); return 2; }
	if (cfg.lookahead < 0 || cfg.lookahead > 1024) { std::fprintf(stderr, "--lookahead must be 0-1024\n"); return 2; }
	{
		std::string e;
		const bool ok = (!cfg.sfi_set || in_limit(kLimSfi, cfg.drv.sfi, e)) && (!cfg.kp_set || in_limit(kLimKp, cfg.drv.kp, e)) &&
		                (!cfg.ssn_set || in_limit(kLimSsn, cfg.drv.ssn, e)) && in_limit(kLimFoF2, cfg.drv.foF2_mhz, e, true) &&
		                in_limit(kLimFoE, cfg.drv.foE_mhz, e, true) && in_limit(kLimHmF2, cfg.drv.hmF2_km, e, true) &&
		                in_limit(kLimFoEs, cfg.drv.foEs_mhz, e, true) && in_limit(kLimMuf, cfg.drv.muf3000_mhz, e, true) &&
		                in_limit(kLimCompress, cfg.compress, e);
		if (!ok) { std::fprintf(stderr, "atmos-server: --%s\n", e.c_str()); return 2; }
	}
	if (cfg.web_port < 0 || cfg.web_port > 65535) { std::fprintf(stderr, "--web-port must be 0-65535\n"); return 2; }
	if (cfg.web_token.empty()) { const char *t = std::getenv("ATMOS_WEB_TOKEN"); if (t) cfg.web_token = t; }
	if (cfg.start_now) cfg.start_utc = wall_utc();
	if (cfg.cache_dir.empty()) {
		const char *x = std::getenv("XDG_CACHE_HOME"), *h = std::getenv("HOME");
		cfg.cache_dir = x && *x ? std::string(x) + "/atmos" : std::string(h ? h : "/tmp") + "/.cache/atmos";
		if (!(x && *x) && h) ::mkdir((std::string(h) + "/.cache").c_str(), 0755);
	}
	if (cfg.threads <= 0) cfg.threads = std::max(1, int(std::thread::hardware_concurrency()) - 1);
	if (cfg.bench > 0) { if (cfg.bench < 2) cfg.bench = 2; return run_bench(cfg); }

	std::signal(SIGPIPE, SIG_IGN);
	struct sigaction sa{};
	sa.sa_handler = [](int) { g_stop = true; };
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);

	Shared sh;
	{
		Settings &s = sh.set;
		s.wx_swpc = cfg.wx_swpc;
		s.sfi = cfg.drv.sfi; s.kp = cfg.drv.kp; s.ssn = cfg.drv.ssn;
		s.sfi_set = cfg.sfi_set; s.kp_set = cfg.kp_set; s.ssn_set = cfg.ssn_set;
		s.foF2 = cfg.drv.foF2_mhz; s.foE = cfg.drv.foE_mhz; s.hmF2 = cfg.drv.hmF2_km; s.foEs = cfg.drv.foEs_mhz; s.muf3000 = cfg.drv.muf3000_mhz;
		s.es_random = cfg.drv.es_random; s.es_seed = cfg.drv.es_seed;
	}
	// SWPC: fetch at startup in swpc mode; otherwise read the cache only, so the web page can show the last
	// fetched values next to the manual ones
	load_swpc(cfg, sh, cfg.wx_swpc, false);

	// listen
	addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST;
	addrinfo *res = nullptr;
	if (::getaddrinfo(cfg.bind.c_str(), std::to_string(cfg.port).c_str(), &hints, &res) != 0 || !res) { std::fprintf(stderr, "bad --bind address %s\n", cfg.bind.c_str()); return 2; }
	const int lfd = ::socket(res->ai_family, SOCK_STREAM, 0);
	int one = 1; ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (lfd < 0 || ::bind(lfd, res->ai_addr, res->ai_addrlen) != 0 || ::listen(lfd, 16) != 0) {
		std::fprintf(stderr, "listen on %s:%d: %s\n", cfg.bind.c_str(), cfg.port, std::strerror(errno)); return 1;
	}
	::freeaddrinfo(res);
	sockaddr_storage ss{}; socklen_t sl = sizeof ss;
	::getsockname(lfd, reinterpret_cast<sockaddr *>(&ss), &sl);
	const int port = ss.ss_family == AF_INET ? ntohs(reinterpret_cast<sockaddr_in *>(&ss)->sin_port) : ntohs(reinterpret_cast<sockaddr_in6 *>(&ss)->sin6_port);
	std::printf("listening %s %d\n", cfg.bind.c_str(), port);
	int wfd = -1, wport = 0;
	if (cfg.web) {
		std::string err;
		wfd = atmos::http::listen_tcp(cfg.web_bind, cfg.web_port, &wport, err);
		if (wfd < 0) {
			std::fprintf(stderr, "atmos-server: web page: cannot listen on %s:%d: %s (--web-port N, --web-bind ADDR, or --no-web)\n",
			             cfg.web_bind.c_str(), cfg.web_port, err.c_str());
			return 1;
		}
		std::printf("web %s %d\n", cfg.web_bind.c_str(), wport);
	}
	std::fflush(stdout);
	logf("%s: %.1f kHz, simulated UTC %s (x%g), %d stations max, %d DSP threads, block %d, noise %.0f dBFS, fading %s, listening on %s:%d",
	     kVersionString, cfg.khz, utc_string(cfg.start_utc).c_str(), cfg.compress, cfg.max_stations, cfg.threads + 1, cfg.block, cfg.noise_dbfs,
	     cfg.fading ? "on" : "off", cfg.bind.c_str(), port);

	if (cfg.web)
		logf("web page on http://%s:%d/ (%s)", cfg.web_bind.c_str(), wport,
		     cfg.web_token.empty() ? "NO TOKEN: anyone who can reach this port can change the band; --web-token sets one"
		                           : "changes need the --web-token");

	std::thread io([&] { io_thread(lfd, cfg, sh); });
	std::thread wx([&] { wx_thread(cfg, sh); });
	Web web{cfg, sh, wall_utc()};
	std::thread wt;
	if (cfg.web) {
		auto wlog = [](const std::string &m) { logf("%s", m.c_str()); };
		wt = std::thread([&, wlog] {
			atmos::http::serve(wfd, [&](const atmos::http::Request &rq) { return web.handle(rq); }, atmos::http::Options(), g_stop, wlog);
		});
	}

	Mixer mx(cfg, sh, cfg.threads);
	const auto period = std::chrono::nanoseconds(long(1e9 * cfg.block / fs()));
	auto deadline = std::chrono::steady_clock::now();
	double report_at = double(now_ms()) / 1000.0 + 60;
	while (!g_stop) {
		mx.step();
		deadline += period;
		const auto now_t = std::chrono::steady_clock::now();
		if (now_t > deadline + 5 * period) { mx.late++; deadline = now_t; }   // fell behind: drop the backlog, don't burst
		std::this_thread::sleep_until(deadline);
		if (mx.work_n >= 50) { mx.load = mx.work_s / (double(mx.work_n) * cfg.block / fs()); }
		const double nr = double(now_ms()) / 1000.0;
		if (nr >= report_at) {
			report_at = nr + 60;
			logf("load: DSP %.1f %% of real time (worst tick %.1f ms of %.1f), %zu stations, %zu pairs, %ld late ticks, sim UTC %s",
			     100 * mx.load, 1000 * mx.work_max_s, 1000.0 * cfg.block / fs(), mx.st.size(), mx.pairs.size(), mx.late, utc_string(mx.sim_t).c_str());
			mx.work_s = 0; mx.work_n = 0; mx.work_max_s = 0;
		}
	}
	logf("shutting down");
	{
		std::lock_guard<std::mutex> lk(sh.reg_mu);
		for (auto &c : sh.registry) { std::vector<uint8_t> b; proto::frame(b, proto::BYE, nullptr, 0); c->send(b, 1u << 22); }
	}
	io.join();
	sh.wx_cv.notify_all();
	wx.join();
	if (wt.joinable()) wt.join();
	if (wfd >= 0) ::close(wfd);
	::close(lfd);
	return 0;
}
