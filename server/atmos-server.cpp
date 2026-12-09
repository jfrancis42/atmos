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
#include <pwd.h>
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
#include <algorithm>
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
#include "atmos/ws.hpp"
#include "hfsim/hfprop.hpp"
#include "hfsim/hfstream.hpp"
#include "hfsim/version.hpp"
#include "http.hpp"
#include "swpc.hpp"
#include "kc2g.hpp"

using atmos::Json;
using namespace hfsim;
using namespace hfsim::prop;
namespace proto = atmos::proto;
namespace http = atmos::http;
namespace ws = atmos::ws;

static const char *kVersionString = "atmos-server " ATMOS_VERSION;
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
	std::string bind = "0.0.0.0";      // ONE listener: page, REST API and the stations' audio WebSockets
	int port = proto::kDefaultPort;    // 8080
	double khz = 14300;
	bool start_now = true;
	double start_utc = 0;
	double compress = 1.0;
	bool wx_swpc = false;              // fetch SFI / Kp / SSN from NOAA SWPC (with cache + fallback)
	Drivers drv;                       // manual values (and the fallback for anything SWPC cannot supply)
	bool sfi_set = false, kp_set = false, ssn_set = false;
	bool iono_live = true;             // with --now/SWPC: KC2G effective sunspot number + ionosonde corrections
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
	bool web = true;                   // the web page + admin API (false: only the station endpoints)
	std::string web_token;             // admin bearer token (changes; and reads when a login is set)
	std::string web_user, web_password;// HTTP Basic login for the page and the admin API
	bool web_public_reads = false;     // with a login: the page and GET /api/state stay open
	std::string station_password;      // non-empty: POST /api/stations needs X-Atmos-Station-Password
	std::vector<std::string> trusted_proxies;   // --trusted-proxy: their X-Forwarded-For names the client
	std::vector<std::string> allowed_hosts;     // --allowed-host: names the API may be reached by (DNS rebinding)
	int max_per_address = 4;           // live stations one client address may register (0 = no limit)
	double restart_min_s = 10;         // least time between two disruptive changes (frequency, restart)
	std::string tx_password;           // non-empty: a station transmits only if it registered with X-Atmos-TX-Password
	                                   // (or the admin credentials); without it, it is receive-only
	double station_grace_s = 30;       // a station whose audio WebSocket stays closed this long is removed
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
	double station_loss = 15;                   // dB off every received signal (--station-loss), see Drivers
	IonoModel iono_model = IonoModel::Ccir;     // ionosphere climatology (docs/propagation.md)
	bool iono_live = true;                      // with the SWPC source: KC2G eSSN and ionosonde corrections
};

static const char *iono_model_name(IonoModel m) { return m == IonoModel::Ursi ? "ursi" : m == IonoModel::Parametric ? "parametric" : "ccir"; }
static bool parse_iono_model(const std::string &v, IonoModel &m)
{
	if (v == "ccir") m = IonoModel::Ccir; else if (v == "ursi") m = IonoModel::Ursi; else if (v == "parametric") m = IonoModel::Parametric; else return false;
	return true;
}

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
static long now_ms() { return long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// One registered station. It is created by POST /api/stations (web thread), published in Shared::registry,
// and lives until it is removed (DELETE, its audio WebSocket staying closed past the grace period, or a band
// restart). Its audio connection comes and goes: the I/O thread attaches and detaches the socket.
struct Client {
	int id = -1;
	std::string token;                  // the station's session token (X-Atmos-Station-Token, ws ?token=)
	std::string reg_addr;               // the client address that registered it (per-address limit)
	std::string call;                   // fixed for the life of the registration
	// the station's settings: written by the web thread before the station is published, then mixer-only;
	// a PATCH goes through `want_*` and the mixer copies it at its next tick
	Station st;
	std::atomic<bool> ptt_only{false};      // atomic: the I/O thread reads them for the welcome event
	std::atomic<bool> interference{true};
	bool tx_ok = true;                  // may transmit (set at registration from --tx-password, then fixed)
	std::atomic<bool> dead{false};      // removed
	std::mutex why_mu;
	std::string why_dead;
	void remove(const std::string &why) { std::lock_guard<std::mutex> lk(why_mu); if (!dead) { why_dead = why; dead = true; } }
	std::string why() { std::lock_guard<std::mutex> lk(why_mu); return why_dead; }

	// PATCH: desired settings (web thread, under upd_mu); upd_pending tells the mixer to take them
	std::mutex upd_mu;
	bool upd_pending = false;
	Station want_st;
	bool want_ptt_only = false, want_interference = true;

	// the audio WebSocket. The I/O thread attaches and detaches the socket and is the only one that closes it;
	// the mixer queues frames. All under out_mu.
	std::mutex out_mu;
	int fd = -1;
	std::string peer;
	std::string out;
	size_t out_off = 0;
	bool closing = false;               // we sent a Close: drain until the client answers or 2 s pass
	long closing_since_ms = 0;
	std::string drop_req;               // the I/O thread must drop the connection (send failed, too slow)
	std::atomic<bool> connected{false};
	std::atomic<long> disconnected_ms{0};   // when the audio connection went away (or the registration time)
	ws::Parser parser{true};            // I/O thread only
	std::atomic<long> last_heard_ms{0};
	long last_ping_ms = 0;              // I/O thread only

	// TX audio received, waiting for the mixer (I/O thread writes, mixer reads)
	std::mutex tx_mu;
	std::deque<int16_t> txq;
	std::deque<uint8_t> txptt;
	bool sent_audio = false;
	std::atomic<long> overruns{0};
	bool overrun_flag = false;

	// mixer thread only
	bool joined = false, was_connected = false;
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

	// Queue one WebSocket frame and try to send it; never blocks. False if there is no usable connection.
	bool send_raw(const std::string &frame, size_t cap)
	{
		std::lock_guard<std::mutex> lk(out_mu);
		if (fd < 0 || closing || !drop_req.empty()) return false;
		if (out.size() - out_off + frame.size() > cap) { drop_req = "too slow (send buffer full)"; return false; }
		out += frame;
		flush_locked();
		return true;
	}
	bool send_text(const Json &j) { std::string f; ws::encode(f, ws::Text, j.dump()); return send_raw(f, 1u << 22); }
	void flush_locked()
	{
		while (fd >= 0 && out_off < out.size() && drop_req.empty()) {
			const ssize_t w = ::send(fd, out.data() + out_off, out.size() - out_off, MSG_NOSIGNAL | MSG_DONTWAIT);
			if (w > 0) { out_off += size_t(w); continue; }
			if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
			if (w < 0 && errno == EINTR) continue;
			drop_req = std::string("send: ") + std::strerror(errno);
			break;
		}
		if (out_off == out.size()) { out.clear(); out_off = 0; }
		else if (out_off > 65536) { out.erase(0, out_off); out_off = 0; }
	}
	bool pending_out() { std::lock_guard<std::mutex> lk(out_mu); return fd >= 0 && out_off < out.size(); }
	// Start the closing handshake from any thread: an optional JSON event saying why, then a Close frame.
	void begin_close(uint16_t code, const std::string &reason, const Json &event = Json())
	{
		std::lock_guard<std::mutex> lk(out_mu);
		if (fd < 0 || closing) return;
		if (!event.is_null()) ws::encode(out, ws::Text, event.dump());
		ws::encode_close(out, code, reason);
		closing = true;
		closing_since_ms = now_ms();
		flush_locked();
	}
};
using ClientP = std::shared_ptr<Client>;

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
	bool keyed = false, connected = false, tx_ok = true;
	double since_tx_s = -1;             // real seconds since it last transmitted, -1 = never
	long underruns = 0, overruns = 0, clipped = 0;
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
	double wall = 0;                    // wall-clock UTC when it was taken
	double khz = 0;
	long late = 0;
	std::vector<SnapStation> st;
	std::vector<SnapPair> pairs;
};

// --state FILE: what the web page / API changed, saved (atomic write) and restored at startup. Three groups,
// each written whole when anything in it changes through the API, each restored whole over the command line:
//   "frequency"   {"centre_khz": 7200}
//   "propagation" {"wx_source", "sfi", "kp", "ssn" (null = not given), "foF2", "foE", "hmF2", "foEs", "muf3000"
//                  (null = model), "sporadic_e", "es_seed"}
//   "clock"       {"live": true}  or  {"sim_t", "wall_t", "compress"}: the simulated clock keeps running while
//                  the server is down, as if it had never stopped
struct StateFile {
	std::string path;                   // empty: nothing persists
	std::mutex mu;
	Json doc = Json::object();
	std::string error;                  // the last write error, if any
	void put(const std::string &group, const Json &v)
	{
		if (path.empty()) return;
		std::lock_guard<std::mutex> lk(mu);
		doc.set("format", 1).set("saved_by", ATMOS_VERSION).set("saved_utc", utc_string(wall_utc())).set(group, v);
		if (atmos::swpc::write_file_atomic(path, doc.dump() + "\n")) { error.clear(); return; }
		error = "cannot write " + path + ": " + std::strerror(errno);
		logf("state: %s", error.c_str());
	}
};

struct Shared {
	StateFile state;
	std::mutex reg_mu;
	std::vector<ClientP> registry;      // registered stations (the mixer removes dead ones)
	int next_id = 1;
	std::atomic<double> centre_khz{14300};   // written by the mixer under reg_mu at a band restart

	// band restart requests (web -> mixer): fields under restart_mu, then ++restart_req; the mixer drops
	// every station (telling each why), rebuilds the band at restart_khz and sets restart_done
	std::mutex restart_mu;
	double restart_khz = 0;
	std::string restart_reason;         // "frequency_change" | "restart"
	std::atomic<long> restart_req{0}, restart_done{0};
	std::atomic<int> restart_dropped{0};

	// propagation drivers: derived from `set` and the last SWPC load by apply_settings_locked()
	std::mutex drv_mu;                  // guards everything down to wx_cv
	Drivers drv;
	Json wx_json;                       // where each driver value came from (STATUS "wx")
	std::string wx_kind[3];             // sfi, kp, ssn: "swpc" | "cache" | "kc2g" | "kc2g-cache" (r12 only) | "manual" | "default" | "derived"
	std::atomic<int> drv_version{0};
	Settings set;
	bool have_sw = false;               // `sw` holds a load (fresh or cached)
	atmos::swpc::SpaceWeather sw;
	double sw_wall = 0;                 // wall-clock UTC of that load
	bool sw_fetching = false;
	std::vector<std::string> sw_notes;  // what the last load logged (fetch failures, cache use)
	atmos::kc2g::Live live;             // last KC2G load: effective sunspot number + ionosonde measurements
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

	// audio WebSockets handed over by the HTTP thread after the handshake (web -> I/O thread), with a pipe
	// to wake the I/O thread's poll()
	struct Attach { int fd; ClientP c; std::string leftover, peer; };
	std::mutex att_mu;
	std::vector<Attach> attach_q;
	int wake[2] = {-1, -1};
	void wake_io() { if (wake[1] >= 0) { const char b = 1; (void)!::write(wake[1], &b, 1); } }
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
	// every number in range (a huge azimuth used to hang the mixer; a huge gain put a station at the S/N cap
	// everywhere); !(x >= lo && x <= hi) also catches NaN
	auto in = [](double x, double lo, double hi) { return x >= lo && x <= hi; };
	if (!in(a.height_m, 0, 300)) { err = "antenna height_m out of range (0-300)"; return false; }
	if (!in(a.gain_dbi, -10, 25)) { err = "antenna gain_dbi out of range (-10 to 25 dBi)"; return false; }
	if (!in(a.fb_db, 0, 60)) { err = "antenna fb_db out of range (0-60 dB)"; return false; }
	if (!in(a.azimuth_deg, -360, 360)) { err = "antenna azimuth_deg out of range (-360 to 360)"; return false; }
	if (!in(a.efficiency_db, -30, 0)) { err = "antenna efficiency_db out of range (-30 to 0 dB)"; return false; }
	return true;
}

// The station fields of POST /api/stations (all required ones) and PATCH /api/stations/{id} (partial: only
// what is present changes). On error returns false with the message.
struct StationFields {
	std::string call;
	Station st;
	bool ptt_only = false, interference = true;
};
static bool parse_station(const Json &j, StationFields &f, bool partial, std::string &err)
{
	if (!j.is_obj()) { err = "body must be a JSON object"; return false; }
	static const char *known[] = {"call", "lat", "lon", "noise", "antenna", "tx_w", "keying", "interference", "rate", "proto"};
	for (auto &kv : j.obj) {
		bool ok = false;
		for (auto *k : known) ok = ok || kv.first == k;
		if (!ok) { err = "unknown field '" + kv.first + "'"; return false; }
	}
	if (j.has("rate") && j["rate"].number_or(0) != double(proto::kRate)) { err = "rate: only 9600 Hz audio is supported"; return false; }
	if (j.has("proto") && j["proto"].number_or(0) != double(proto::kVersion)) { err = "proto: this server speaks protocol 2"; return false; }
	if (!partial || j.has("call")) {
		if (partial) { err = "call cannot be changed: delete the station and register again"; return false; }
		std::string call = j["call"].string_or("");
		if (call.empty() || call.size() > 16) { err = "call must be 1-16 characters"; return false; }
		for (char &ch : call) {
			if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '/' && ch != '-') { err = "call has an invalid character (A-Z 0-9 / -)"; return false; }
			ch = char(std::toupper(static_cast<unsigned char>(ch)));
		}
		f.call = call;
		f.st.name = call;
	}
	if (!partial || j.has("lat") || j.has("lon")) {
		if (!j["lat"].is_num() || !j["lon"].is_num()) { err = "lat and lon are required together (numbers, degrees)"; return false; }
		f.st.lat = j["lat"].num; f.st.lon = j["lon"].num;
		if (!(f.st.lat >= -90 && f.st.lat <= 90 && f.st.lon >= -180 && f.st.lon <= 180)) { err = "lat/lon out of range"; return false; }
	}
	if (!partial || j.has("noise"))
		if (!parse_noise(j["noise"].string_or(partial ? "" : "residential"), f.st.noise)) { err = "noise must be business|residential|rural|quiet"; return false; }
	if (j.has("antenna")) { if (!parse_antenna(j["antenna"], f.st.ant, err)) return false; }
	if (!partial || j.has("tx_w")) {
		if (j.has("tx_w") && !j["tx_w"].is_num()) { err = "tx_w must be a number"; return false; }
		f.st.tx_w = j["tx_w"].number_or(100);
		if (!(f.st.tx_w > 0 && f.st.tx_w <= 10000)) { err = "tx_w must be in (0, 10000] W"; return false; }
	}
	if (!partial || j.has("keying")) {
		const std::string keying = j["keying"].string_or(partial ? "" : "vox");
		if (keying != "vox" && keying != "ptt") { err = "keying must be vox or ptt"; return false; }
		f.ptt_only = keying == "ptt";
	}
	if (!partial || j.has("interference")) {
		if (j.has("interference") && j["interference"].type != Json::Bool) { err = "interference must be true or false"; return false; }
		f.interference = j["interference"].bool_or(true);
	}
	return true;
}

static std::string random_token()
{
	std::random_device rd;
	std::string t;
	char b[9];
	for (int i = 0; i < 4; i++) { std::snprintf(b, sizeof b, "%08x", unsigned(rd())); t += b; }
	return t;   // 128 bits, hex
}

static bool ct_equal(const std::string &a, const std::string &b)
{
	unsigned char d = a.size() == b.size() ? 0 : 1;
	const size_t n = std::max(a.size(), b.size());
	for (size_t i = 0; i < n; i++) d |= static_cast<unsigned char>((i < a.size() ? a[i] : 0) ^ (i < b.size() ? b[i] : 0));
	return d == 0;
}

// ---------------------------------------------------------------------------------------------------
// the I/O thread: the stations' audio WebSockets (the HTTP thread hands each over after the handshake).
// Reads binary audio into each station's TX queue, answers pings, runs the closing handshake, drops
// connections that misbehave or fall behind. Never blocks on a client.
// ---------------------------------------------------------------------------------------------------
// Public positions: other people's stations are shown to 0.1 degree (about 10 km) and distances to 10 km, so a
// listener cannot read anyone's location (nor trilaterate it from several stations' distances). The exact
// values stay inside the server for propagation, in its log, and in the station's own and the admin's views.
static double public_deg(double d) { return std::round(d * 10.0) / 10.0; }
static double public_km(double km) { return std::round(km / 10.0) * 10.0; }

static Json welcome_event(const Client &c, const Config &cfg, const Shared &sh)
{
	return Json::object().set("type", "welcome").set("proto", proto::kVersion).set("server", kVersionString).set("id", c.id).set("call", c.call)
	    .set("rate", proto::kRate).set("block", cfg.block).set("centre_khz", sh.centre_khz.load()).set("noise_dbfs", cfg.noise_dbfs)
	    .set("tx_ref_rms", cfg.tx_ref_rms).set("keying", c.ptt_only ? "ptt" : "vox").set("vox_threshold", cfg.vox_threshold)
	    .set("interference", c.interference && cfg.interference).set("fading", cfg.fading).set("max_stations", cfg.max_stations)
	    .set("tx_allowed", c.tx_ok);
}

static void detach(Client &c, const std::string &why)
{
	{
		std::lock_guard<std::mutex> lk(c.out_mu);
		if (c.fd < 0) return;
		::close(c.fd);
		c.fd = -1;
		c.out.clear(); c.out_off = 0;
		c.closing = false;
		c.drop_req.clear();
	}
	c.connected = false;
	c.disconnected_ms = now_ms();
	logf("station %d %s: audio disconnected (%s)", c.id, c.call.c_str(), why.c_str());
}

static void io_thread(const Config &cfg, Shared &sh)
{
	std::vector<ClientP> conns;                          // stations with a socket attached
	const size_t max_q = size_t(cfg.block) * 10;         // TX audio more than 10 blocks ahead is dropped
	const size_t out_cap = size_t(proto::kRate) * 2 * 5; // 5 s of RX audio unsent => the client is too slow
	std::vector<pollfd> pfd;
	std::vector<int16_t> samples;
	auto raw_close = [](int fd, uint16_t code, const std::string &why) {
		std::string f; ws::encode_close(f, code, why);
		(void)!::send(fd, f.data(), f.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
	};
	while (!g_stop) {
		const long now = now_ms();
		// new audio connections
		std::vector<Shared::Attach> q;
		{ std::lock_guard<std::mutex> lk(sh.att_mu); q.swap(sh.attach_q); }
		for (auto &a : q) {
			Client &c = *a.c;
			if (c.dead) { raw_close(a.fd, ws::kStationRemoved, "station removed"); ::close(a.fd); continue; }
			int old;
			{ std::lock_guard<std::mutex> lk(c.out_mu); old = c.fd; }
			if (old >= 0) { raw_close(old, ws::kReplaced, "replaced by a newer connection"); detach(c, "replaced by a newer connection"); }
			{
				std::lock_guard<std::mutex> lk(c.out_mu);
				c.fd = a.fd; c.peer = a.peer; c.out.clear(); c.out_off = 0; c.closing = false; c.drop_req.clear();
			}
			{ std::lock_guard<std::mutex> lk(c.tx_mu); c.txq.clear(); c.txptt.clear(); c.sent_audio = false; }
			c.parser.reset();
			c.last_heard_ms = now; c.last_ping_ms = now;
			c.connected = true;
			if (std::find(conns.begin(), conns.end(), a.c) == conns.end()) conns.push_back(a.c);
			c.send_text(welcome_event(c, cfg, sh));
			if (!a.leftover.empty()) c.parser.feed(a.leftover.data(), a.leftover.size());
			logf("station %d %s: audio connected from %s", c.id, c.call.c_str(), a.peer.c_str());
		}
		// housekeeping
		for (size_t i = 0; i < conns.size();) {
			Client &c = *conns[i];
			int fd; bool closing; long since; std::string drop;
			{ std::lock_guard<std::mutex> lk(c.out_mu); fd = c.fd; closing = c.closing; since = c.closing_since_ms; drop = c.drop_req; }
			if (fd < 0) { conns.erase(conns.begin() + long(i)); continue; }
			if (!drop.empty()) {
				if (drop.compare(0, 8, "too slow") == 0) raw_close(fd, ws::kTooSlow, "too slow");
				detach(c, drop); conns.erase(conns.begin() + long(i)); continue;
			}
			if (closing && now - since > 2000) { detach(c, "closing handshake timed out"); conns.erase(conns.begin() + long(i)); continue; }
			if (!closing && c.dead) c.begin_close(ws::kStationRemoved, "station removed", Json::object().set("type", "closing").set("code", int(ws::kStationRemoved))
			                                                                                    .set("reason", "station_removed").set("message", c.why()));
			else if (!closing && cfg.idle_timeout_s > 0 && now - c.last_heard_ms > long(cfg.idle_timeout_s * 1000)) c.begin_close(ws::kIdle, "idle timeout");
			else if (!closing && now - c.last_ping_ms > 10000) {   // keep-alive (NATs, proxies); the client's pong counts as heard
				std::string f; ws::encode(f, ws::Ping, "atmos", 5);
				c.send_raw(f, out_cap); c.last_ping_ms = now;
			}
			i++;
		}
		pfd.assign(1, pollfd{sh.wake[0], POLLIN, 0});
		for (auto &cp : conns) {
			int fd; bool out;
			{ std::lock_guard<std::mutex> lk(cp->out_mu); fd = cp->fd; out = cp->out_off < cp->out.size(); }
			pfd.push_back(pollfd{fd, short(POLLIN | (out ? POLLOUT : 0)), 0});
		}
		const int pr = ::poll(pfd.data(), nfds_t(pfd.size()), 100);
		if (pr < 0) { if (errno == EINTR) continue; logf("poll: %s", std::strerror(errno)); break; }
		if (pfd[0].revents & POLLIN) { char b[64]; while (::read(sh.wake[0], b, sizeof b) > 0) {} }
		for (size_t k = 1; k < pfd.size(); k++) {
			const short re = pfd[k].revents;
			if (!re) continue;
			ClientP cp = conns[k - 1];
			Client &c = *cp;
			if (re & POLLOUT) { std::lock_guard<std::mutex> lk(c.out_mu); c.flush_locked(); }
			if (!(re & (POLLIN | POLLHUP | POLLERR))) continue;
			uint8_t buf[65536];
			const ssize_t r = ::recv(pfd[k].fd, buf, sizeof buf, MSG_DONTWAIT);
			if (r == 0) { detach(c, "the client closed the connection"); continue; }
			if (r < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) detach(c, std::string("recv: ") + std::strerror(errno)); continue; }
			c.last_heard_ms = now_ms();
			c.parser.feed(buf, size_t(r));
			uint8_t op; std::string payload;
			bool gone = false;
			while (!gone && c.parser.next(op, payload)) {
				bool closing;
				{ std::lock_guard<std::mutex> lk(c.out_mu); closing = c.closing; }
				switch (op) {
					case ws::Binary: {
						if (closing) break;
						uint64_t seq; uint32_t flags;
						if (!proto::parse_audio(payload, seq, flags, samples)) { c.begin_close(ws::kPolicy, "malformed audio message"); break; }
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
					case ws::Text: break;   // the client sends no control over the audio socket (REST does that): ignored
					case ws::Ping: { std::string f; ws::encode(f, ws::Pong, payload); c.send_raw(f, out_cap); break; }
					case ws::Pong: break;
					case ws::Close: {
						uint16_t code; std::string why;
						ws::decode_close(payload, code, why);
						if (!closing) {   // the client started it: answer, then close
							std::string f; ws::encode_close(f, code == ws::kNoStatus ? uint16_t(ws::kNormal) : code, "");
							{ std::lock_guard<std::mutex> lk(c.out_mu); if (c.fd >= 0) (void)!::send(c.fd, f.data(), f.size(), MSG_NOSIGNAL | MSG_DONTWAIT); }
						}
						detach(c, "closed by the client (" + std::to_string(code) + (why.empty() ? "" : " " + why) + ")");
						gone = true;
						break;
					}
					default: break;
				}
			}
			if (!gone && c.parser.error_code) {
				int fd; { std::lock_guard<std::mutex> lk(c.out_mu); fd = c.fd; }
				if (fd >= 0) raw_close(fd, c.parser.error_code, c.parser.error);
				detach(c, "protocol error: " + c.parser.error);
			}
		}
	}
	// shutting down: tell everyone, then close
	for (auto &cp : conns) {
		int fd; { std::lock_guard<std::mutex> lk(cp->out_mu); fd = cp->fd; }
		if (fd >= 0) raw_close(fd, ws::kGoingAway, "server shutting down");
		detach(*cp, "server shutting down");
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

	// A band restart, from the web page or the API. Runs at the start of a tick on the mixer thread, so no DSP
	// is in flight. Every pair and noise generator is discarded and the model rebuilt at the new centre.
	//  - frequency change: registrations stay (ids, settings); every audio WebSocket is closed with 4001
	//    after a "closing" event giving the new centre; clients read it again and reconnect;
	//  - restart: every registration is removed; the WebSockets close with 4002; clients register again.
	long restart_seen = 0;
	void apply_restart()
	{
		const long req = sh.restart_req.load();
		if (req == restart_seen) return;
		restart_seen = req;
		double khz; std::string reason;
		{ std::lock_guard<std::mutex> lk(sh.restart_mu); khz = sh.restart_khz; reason = sh.restart_reason; }
		const bool freq = reason == "frequency_change";
		const double old = model.f_khz;
		std::vector<ClientP> all;
		{
			std::lock_guard<std::mutex> lk(sh.reg_mu);
			all = sh.registry;
			if (!freq) sh.registry.clear();
			sh.centre_khz = khz;
		}
		char msg[256];
		if (freq) std::snprintf(msg, sizeof msg, "the frequency changed from %.1f to %.1f kHz: reconnect (your registration is kept)", old, khz);
		else std::snprintf(msg, sizeof msg, "band restart on %.1f kHz: every registration was dropped; register again", khz);
		const uint16_t code = freq ? ws::kFrequencyChanged : ws::kBandRestart;
		const Json ev = Json::object().set("type", "closing").set("code", int(code)).set("reason", reason).set("message", msg)
		                    .set("centre_khz", khz).set("previous_khz", old).set("reconnect", true);
		int n = 0;
		for (auto &c : all) {
			if (c->dead) continue;
			if (c->connected) n++;
			c->begin_close(code, freq ? "frequency changed" : "band restart", ev);
			if (!freq) c->remove("band restart");
			c->joined = false;
		}
		st.clear();
		pairs.clear();
		model = Model(khz, model.drv);
		sh.restart_dropped = n;
		force_snap = true;
		logf("band restart (%s): %.1f -> %.1f kHz, %d audio connection%s closed%s", reason.c_str(), old, khz, n, n == 1 ? "" : "s",
		     freq ? ", registrations kept" : ", every registration removed");
	}

	// PATCH /api/stations/{id}: take the new settings at the start of a tick, recompute its paths and noise
	void apply_updates()
	{
		for (auto &kv : st) {
			Client &c = *kv.second;
			{
				std::lock_guard<std::mutex> lk(c.upd_mu);
				if (!c.upd_pending) continue;
				c.upd_pending = false;
				c.st = c.want_st; c.ptt_only = c.want_ptt_only; c.interference = c.want_interference && cfg.interference;
			}
			for (auto &p : pairs) if (p.first.first == c.id || p.first.second == c.id) p.second.t_computed = -1e18;
			c.noise.reset();          // site interference or category may have changed: rebuild it
			build_noise(c);
			logf("station %d %s: settings changed (%.4f,%.4f, %s, %.0f W, %s keying)", c.id, c.call.c_str(), c.st.lat, c.st.lon,
			     noise_name(c.st.noise), c.st.tx_w, c.ptt_only ? "ptt" : "vox");
		}
	}

	void publish_snapshot()
	{
		Snapshot s;
		s.tick = tick; s.sim_t = sim_t; s.compress = compress; s.load = load; s.late = late;
		s.wall = wall_utc(); s.khz = model.f_khz;
		const double tick_s = cfg.block / fs();
		for (auto &kv : st) {
			const Client &c = *kv.second;
			SnapStation e;
			e.id = c.id; e.call = c.call; e.keying = c.ptt_only ? "ptt" : "vox";
			e.lat = c.st.lat; e.lon = c.st.lon; e.tx_w = c.st.tx_w; e.noise_dbm = c.nb.total_dbm;
			e.noise = c.st.noise; e.ant = c.st.ant; e.keyed = c.keyed; e.tx_ok = c.tx_ok;
			e.since_tx_s = c.last_keyed_tick < 0 ? -1.0 : double(tick - c.last_keyed_tick) * tick_s;
			e.connected = c.connected; e.underruns = c.underruns; e.overruns = c.overruns.load(); e.clipped = c.clipped;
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
		model = Model(model.f_khz, sh.drv);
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
		c.nb = noise_floor(c.st, model.f_khz / 1000.0, sim_t, ip.foF2);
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
		j.set("sim_utc", utc_string(sim_t)).set("sim_t", sim_t).set("centre_khz", model.f_khz).set("compression", compress);
		{
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			Json w = sh.wx_json.is_obj() ? sh.wx_json : Json::object();
			w.set("sfi", model.drv.sfi).set("r12", model.drv.r12()).set("kp", model.drv.kp).set("sporadic_e", model.drv.es_random);
			j.set("wx", w);
		}
		Json you = Json::object();
		you.set("id", me.id).set("call", me.call).set("keyed", me.keyed).set("tx_allowed", me.tx_ok).set("noise_dbm_3k", me.nb.total_dbm).set("noise", noise_name(me.st.noise))
		   .set("underruns", me.underruns).set("overruns", me.overruns.load()).set("clipped_samples", me.clipped);
		j.set("you", you);
		Json arr = Json::array();
		for (auto &kv : st) {
			if (kv.first == me.id) continue;
			const Client &o = *kv.second;
			Json e = Json::object();
			e.set("id", o.id).set("call", o.call).set("lat", public_deg(o.st.lat)).set("lon", public_deg(o.st.lon)).set("keyed", o.keyed);
			auto side = [&](int a, int b) {
				Json s = Json::object();
				auto it = pairs.find({a, b});
				if (it == pairs.end() || !it->second.computed) return s;
				const Link &L = it->second.link;
				s.set("snr_db", L.snr_db > -900 ? L.snr_db : -999.0).set("verdict", L.verdict())
				 .set("mode", L.best >= 0 ? L.modes[size_t(L.best)].label() : std::string("-")).set("audible", it->second.audible)
				 .set("taps", int(it->second.ch.prop.paths.size()));
				e.set("dist_km", public_km(L.dist_km));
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
		apply_restart();
		apply_clock();
		sim_t = sim_utc_at(tick);
		update_drivers();

		// membership
		std::vector<ClientP> reg;
		{
			std::lock_guard<std::mutex> lk(sh.reg_mu);
			const long now = now_ms();
			for (size_t i = 0; i < sh.registry.size();) {
				Client &c = *sh.registry[i];
				// no audio connection for the grace period (a reconnecting client keeps its id meanwhile)
				if (!c.dead && !c.connected && cfg.station_grace_s >= 0 && now - c.disconnected_ms > long(cfg.station_grace_s * 1000))
					c.remove("no audio connection for " + std::to_string(int(cfg.station_grace_s)) + " s");
				if (c.dead) sh.registry.erase(sh.registry.begin() + long(i)); else i++;
			}
			reg = sh.registry;
		}
		std::set<int> live;
		for (auto &c : reg) live.insert(c->id);
		std::vector<int> gone;
		for (auto &kv : st) if (!live.count(kv.first)) gone.push_back(kv.first);
		for (int id : gone) leave(id);
		for (auto &c : reg) if (!c->joined) join(c);
		apply_updates();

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
			if (!c.tx_ok) ptt = false;   // receive-only (--tx-password): its keying and audio never reach the air
			const bool loud = c.tx_ok && !c.ptt_only && peak > cfg.vox_threshold;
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
		for (auto &kv : st) if (!kv.second->keyed && kv.second->connected) nj.push_back(kv.second.get());   // nobody hears a disconnected receiver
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
		std::string frame;
		const double now_real = double(now_ms()) / 1000.0;
		for (auto &kv : st) {
			Client &c = *kv.second;
			if (!c.connected) { c.was_connected = false; continue; }
			if (!c.was_connected) { c.was_connected = true; c.next_status_real = 0; }   // a STATUS right after (re)connecting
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
			ws::encode(frame, ws::Binary, proto::audio_payload(uint64_t(tick), flags, rx.data(), rx.size()));
			if (now_real >= c.next_status_real) {
				ws::encode(frame, ws::Text, status_for(c).set("type", "status").dump());
				c.next_status_real = now_real + cfg.status_every_s;
			}
			c.send_raw(frame, size_t(proto::kRate) * 2 * 5);
		}
		if (force_snap || tick % 10 == 0) {
			publish_snapshot();
			if (force_snap) { force_snap = false; sh.clk_done = clk_seen; sh.restart_done = restart_seen; }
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
	d.es_random = s.es_random; d.es_seed = s.es_seed; d.station_loss_db = s.station_loss;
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
	const bool live = s.wx_swpc && s.iono_live && s.iono_model != IonoModel::Parametric;
	if (s.ssn_set) { d.ssn = s.ssn; s3 = sh.wx_kind[2] = "manual"; }
	else if (live && sh.live.essn >= 0) {
		// the effective sunspot number fitted to today's ionosondes: closer to the ionosphere right now than
		// the month's sunspot count (the maps want an R12, and this is the value that makes them fit today)
		d.ssn = sh.live.essn;
		s3 = "KC2G eSSN (" + sh.live.source + ", " + utc_string(sh.live.essn_t) + ")";
		sh.wx_kind[2] = sh.live.source == "kc2g" ? "kc2g" : "kc2g-cache";
	} else if (sw && sw->ssn.v >= 0) {
		d.ssn = sw->ssn.v;
		s3 = sw->ssn.source == "swpc" ? "swpc" : "swpc cache";
		sh.wx_kind[2] = sw->ssn.source == "swpc" ? "swpc" : "cache";
		s3 += ", " + sw->ssn.time_tag;
	} else { d.ssn = -1; s3 = "derived from SFI (ITU-R P.371)"; sh.wx_kind[2] = "derived"; }
	w.set("ssn_source", s3);
	d.model = s.iono_model;
	if (live && sh.live.obs && !sh.live.obs->empty()) d.obs = sh.live.obs;
	logf("space weather: SFI %.0f [%s], Kp %.2f [%s], R12 %.0f [%s]; ionosphere %s%s", d.sfi, s1.c_str(), d.kp, s2.c_str(), d.r12(), s3.c_str(),
	     iono_model_name(d.model), d.obs ? (", " + std::to_string(d.obs->size()) + " ionosondes correcting it").c_str() : "");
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
	bool want_live;
	{ std::lock_guard<std::mutex> lk(sh.drv_mu); want_live = sh.set.wx_swpc && sh.set.iono_live; }
	atmos::kc2g::Live live;
	if (want_live) live = atmos::kc2g::load(cfg.cache_dir, network, log, wall_utc(), force);
	std::lock_guard<std::mutex> lk(sh.drv_mu);
	if (want_live) sh.live = live;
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

// The "propagation" group of the state file, from the settings.
static Json propagation_json(const Settings &s)
{
	auto o = [](double v) { return v > 0 ? Json(v) : Json(); };
	return Json::object().set("wx_source", s.wx_swpc ? "swpc" : "manual")
	    .set("sfi", s.sfi_set ? Json(s.sfi) : Json()).set("kp", s.kp_set ? Json(s.kp) : Json()).set("ssn", s.ssn_set && s.ssn >= 0 ? Json(s.ssn) : Json())
	    .set("foF2", o(s.foF2)).set("foE", o(s.foE)).set("hmF2", o(s.hmF2)).set("foEs", o(s.foEs)).set("muf3000", o(s.muf3000))
	    .set("sporadic_e", s.es_random).set("es_seed", double(s.es_seed))
	    .set("iono_model", iono_model_name(s.iono_model)).set("iono_live", s.iono_live);
}

// Read --state FILE and apply its groups over the command line's values (each group whole, after the same
// range checks as the command line; an invalid group is ignored with a log line). Logs what came from where.
static void restore_state(Config &cfg, StateFile &sf)
{
	std::string body;
	const char *path = sf.path.c_str();
	if (!atmos::swpc::read_file(sf.path, body)) {
		logf("state: %s does not exist yet: the command line applies; changes made through the web page or API will be saved there", path);
		return;
	}
	Json d;
	try { d = Json::parse(body); } catch (const std::exception &e) {
		logf("state: %s is not valid JSON (%s): IGNORED, the command line applies; the next change through the API overwrites it", path, e.what());
		return;
	}
	if (!d.is_obj()) { logf("state: %s is not a JSON object: IGNORED", path); return; }
	sf.doc = d;
	std::string e;
	bool any = false;
	const Json &f = d["frequency"];
	if (f.is_obj()) {
		const double k = f["centre_khz"].number_or(-1);
		if (k >= 1000 && k <= 30000) { logf("state: centre frequency %.1f kHz from %s (command line: %.1f kHz)", k, path, cfg.khz); cfg.khz = k; any = true; }
		else logf("state: %s: \"frequency\" is invalid (centre_khz must be 1000-30000): ignored", path);
	}
	const Json &p = d["propagation"];
	if (p.is_obj()) {
		Config c = cfg;
		bool ok = true;
		const std::string src = p["wx_source"].string_or("");
		if (src == "swpc" || src == "manual") c.wx_swpc = src == "swpc"; else { ok = false; e = "wx_source must be swpc or manual"; }
		auto num = [&](const char *k, const Limit &l, double &dst, bool *flag, double dflt, bool is_override) {
			const Json &v = p[k];
			if (v.is_null()) { if (flag) *flag = false; dst = dflt; return; }
			if (!v.is_num() || !in_limit(l, v.num, e, is_override)) { ok = false; return; }
			dst = v.num;
			if (flag) *flag = true;
		};
		num("sfi", kLimSfi, c.drv.sfi, &c.sfi_set, 120, false);
		num("kp", kLimKp, c.drv.kp, &c.kp_set, 2, false);
		num("ssn", kLimSsn, c.drv.ssn, &c.ssn_set, -1, false);
		num("foF2", kLimFoF2, c.drv.foF2_mhz, nullptr, 0, true);
		num("foE", kLimFoE, c.drv.foE_mhz, nullptr, 0, true);
		num("hmF2", kLimHmF2, c.drv.hmF2_km, nullptr, 0, true);
		num("foEs", kLimFoEs, c.drv.foEs_mhz, nullptr, 0, true);
		num("muf3000", kLimMuf, c.drv.muf3000_mhz, nullptr, 0, true);
		if (p["sporadic_e"].type == Json::Bool) c.drv.es_random = p["sporadic_e"].b;
		if (p["es_seed"].is_num() && p["es_seed"].num >= 0) c.drv.es_seed = uint64_t(p["es_seed"].num);
		if (p["iono_model"].type == Json::String && !parse_iono_model(p["iono_model"].str, c.drv.model)) { ok = false; e = "iono_model must be ccir, ursi or parametric"; }
		if (p["iono_live"].type == Json::Bool) c.iono_live = p["iono_live"].b;
		if (ok) { cfg = c; any = true; logf("state: propagation settings from %s (they replace the command line's): %s", path, p.dump().c_str()); }
		else logf("state: %s: \"propagation\" is invalid (%s): ignored", path, e.c_str());
	}
	const Json &k = d["clock"];
	if (k.is_obj()) {
		if (k["live"].bool_or(false)) { cfg.start_now = true; cfg.compress = 1; any = true; logf("state: clock from %s: real time (now, x1)", path); }
		else if (k["sim_t"].is_num() && k["wall_t"].is_num() && k["compress"].is_num() && in_limit(kLimCompress, k["compress"].num, e)) {
			cfg.compress = k["compress"].num;
			cfg.start_utc = k["sim_t"].num + cfg.compress * (wall_utc() - k["wall_t"].num);
			cfg.start_now = false;
			any = true;
			logf("state: clock from %s: x%g, continuing from %s at %s, so now %s", path, cfg.compress, utc_string(k["sim_t"].num).c_str(),
			     utc_string(k["wall_t"].num).c_str(), utc_string(cfg.start_utc).c_str());
		} else logf("state: %s: \"clock\" is invalid: ignored", path);
	}
	if (!any) logf("state: %s holds nothing to restore yet: the command line applies", path);
}

struct Web {
	const Config &cfg;
	Shared &sh;
	double started_wall;
	std::chrono::steady_clock::time_point last_forced{};
	std::chrono::steady_clock::time_point last_restart{};
	bool restarted = false;
	Json last_restart_json;              // null until a band restart
	// failed credentials per client address (HTTP thread only): 10 in 5 minutes -> 429 for 5 minutes
	struct Fails { int n = 0; double first = 0, blocked_until = 0, last_log = 0; long refused = 0; };
	std::map<std::string, Fails> fails;
	bool xff_warned = false;

	void save_propagation()
	{
		if (sh.state.path.empty()) return;
		Json j;
		{ std::lock_guard<std::mutex> lk(sh.drv_mu); j = propagation_json(sh.set); }
		sh.state.put("propagation", j);
	}
	void save_clock()
	{
		if (sh.state.path.empty()) return;
		Snapshot snap;
		{ std::lock_guard<std::mutex> lk(sh.snap_mu); snap = sh.snap; }
		if (snap.compress == 1 && std::fabs(snap.sim_t - snap.wall) < 2) sh.state.put("clock", Json::object().set("live", true));
		else sh.state.put("clock", Json::object().set("sim_t", snap.sim_t).set("wall_t", snap.wall).set("compress", snap.compress));
	}

	// live stations (calls) right now, from the registry
	std::vector<std::string> on_air()
	{
		std::vector<std::string> v;
		std::lock_guard<std::mutex> lk(sh.reg_mu);
		for (auto &c : sh.registry) if (!c->dead) v.push_back(c->call);
		return v;
	}

	static Json opt(double v) { return v > 0 ? Json(v) : Json(); }

	Json state(bool exact)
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
		j.set("version", ATMOS_VERSION).set("server", kVersionString).set("auth_required", admin_on());
		j.set("auth", Json::object().set("login", login_on()).set("token", !cfg.web_token.empty())
		                  .set("reads_need_login", login_on() && !cfg.web_public_reads).set("station_password", !cfg.station_password.empty())
		                  .set("tx_password", !cfg.tx_password.empty()));
		const double khz = sh.centre_khz.load();
		j.set("centre_khz", khz).set("centre_khz_live", true).set("segment_lo_khz", khz - 1.5).set("segment_hi_khz", khz + 1.5);
		j.set("last_restart", last_restart_json);
		{
			std::lock_guard<std::mutex> lk(sh.state.mu);
			// the path and its error name directories on the server: only for the admin (and with no credentials set)
			const bool priv = exact || !admin_on();
			j.set("state_file", sh.state.path.empty() ? Json() : Json(Json::object().set("path", priv ? Json(sh.state.path) : Json())
			                        .set("ok", sh.state.error.empty()).set("error", sh.state.error.empty() || !priv ? Json() : Json(sh.state.error))));
		}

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
		for (std::string n : notes) {   // the cache path names the server's home directory: not for anonymous readers
			if (!(exact || !admin_on()))
				for (size_t at; !cfg.cache_dir.empty() && (at = n.find(cfg.cache_dir)) != std::string::npos;) n.replace(at, cfg.cache_dir.size(), "<cache>");
			nj.push(n);
		}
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
		io.set("ref", Json::object().set("lat", exact ? rlat : public_deg(rlat)).set("lon", exact ? rlon : public_deg(rlon)).set("what", what));
		auto iv = [](double v, double ov) { return Json::object().set("value", v).set("override", ov > 0 ? Json(ov) : Json()); };
		io.set("foF2", iv(ip.foF2, set.foF2)).set("foE", iv(ip.foE, set.foE)).set("hmF2", iv(ip.hmF2, set.hmF2))
		  .set("foEs", iv(ip.foEs, set.foEs)).set("muf3000", iv(ip.foF2 * ip.m3000, set.muf3000)).set("m3000", ip.m3000);
		{
			Json lv = Json::object();
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			lv.set("model", iono_model_name(drv.model)).set("live_enabled", set.wx_swpc && set.iono_live)
			  .set("essn", sh.live.essn >= 0 ? Json(sh.live.essn) : Json()).set("essn_utc", sh.live.essn >= 0 ? Json(utc_string(sh.live.essn_t)) : Json())
			  .set("source", sh.live.source.empty() ? "none" : sh.live.source)
			  .set("ionosondes_used", drv.obs ? double(drv.obs->size()) : 0.0).set("ionosondes_listed", double(sh.live.stations_total));
			if (drv.obs) {
				const ParametricIono pc(drv);
				const auto c = pc.correction(rlat, rlon, snap.sim_t);
				lv.set("correction_here", Json::object().set("foF2_factor", c.f).set("weight", c.weight)
				                              .set("nearest", c.nearest ? Json(c.nearest->code + " " + c.nearest->name) : Json())
				                              .set("nearest_km", c.nearest ? Json(c.nearest_km) : Json()));
			}
			io.set("model", lv);
		}
		j.set("iono", io);
		j.set("sporadic_e", Json::object().set("random", set.es_random).set("seed", double(set.es_seed)).set("fixed_foEs", opt(set.foEs)));
		j.set("station_loss_db", set.station_loss);

		Json sa = Json::array();
		for (auto &e : snap.st) {
			const IonoPoint p = pi.at(e.lat, e.lon, snap.sim_t);
			Json a = Json::object();
			a.set("type", antenna_name(e.ant.type)).set("height_m", e.ant.height_m);
			if (e.ant.type == AntennaType::Yagi) a.set("gain_dbi", e.ant.gain_dbi).set("azimuth_deg", e.ant.azimuth_deg);
			Json o = Json::object();
			o.set("id", e.id).set("call", e.call).set("lat", exact ? e.lat : public_deg(e.lat)).set("lon", exact ? e.lon : public_deg(e.lon))
			 .set("noise", noise_name(e.noise)).set("antenna", a).set("tx_allowed", e.tx_ok)
			 .set("tx_w", e.tx_w).set("keying", e.keying).set("keyed", e.keyed).set("last_tx_s", e.since_tx_s >= 0 ? Json(e.since_tx_s) : Json())
			 .set("noise_dbm_3k", e.noise_dbm).set("foF2", p.foF2).set("muf3000", p.foF2 * p.m3000).set("connected", e.connected);
			sa.push(o);
		}
		j.set("stations", sa);
		j.set("positions", exact ? "exact" : "public (rounded to 0.1 degree; distances to 10 km)");
		Json pa = Json::array();
		for (auto &p : snap.pairs)
			pa.push(Json::object().set("from", p.tx).set("to", p.rx).set("snr_db", p.snr_db).set("verdict", p.verdict).set("mode", p.mode)
			            .set("audible", p.audible).set("dist_km", exact ? p.dist_km : public_km(p.dist_km)).set("taps", p.taps));
		j.set("paths", pa);
		j.set("stats", Json::object().set("stations", int(snap.st.size())).set("max_stations", cfg.max_stations).set("load", snap.load)
		                   .set("late_ticks", snap.late).set("uptime_s", wall - started_wall).set("tick", snap.tick));
		return j;
	}

	static http::Response json(int status, const Json &j) { http::Response r; r.status = status; r.body = j.dump(); return r; }
	static http::Response error(int status, const std::string &m) { return json(status, Json::object().set("error", m)); }

	// ---- authentication (docs/api.md "Authentication"). All of it is off by default.
	//  admin: an HTTP Basic login (--web-user/--web-password) and/or a bearer token (--web-token); either one
	//         authorises a change; with a login, the page and the reads need it too unless --web-public-reads
	//  stations: registration is open unless --station-password; a station's own requests use its session token
	bool login_on() const { return !cfg.web_user.empty(); }
	bool admin_on() const { return login_on() || !cfg.web_token.empty(); }
	bool basic_ok(const http::Request &rq) const
	{
		if (!login_on()) return false;
		const std::string &h = rq.header("authorization");
		if (h.size() < 7 || http::lower(h.substr(0, 6)) != "basic ") return false;
		std::string dec;
		if (!ws::unbase64(http::trim(h.substr(6)), dec)) return false;
		const size_t c = dec.find(':');
		if (c == std::string::npos) return false;
		const bool u = ct_equal(dec.substr(0, c), cfg.web_user), p = ct_equal(dec.substr(c + 1), cfg.web_password);
		return u && p;
	}
	bool bearer_ok(const http::Request &rq) const
	{
		if (cfg.web_token.empty()) return false;
		const std::string &h = rq.header("authorization");
		return h.size() > 7 && http::lower(h.substr(0, 7)) == "bearer " && ct_equal(http::trim(h.substr(7)), cfg.web_token);
	}
	// the Host a change came for: an IP literal, localhost, or a name from --allowed-host
	bool host_ok(const http::Request &rq) const
	{
		std::string h = http::lower(rq.header("host"));
		if (h.empty()) return true;   // HTTP/1.0 without Host: not a browser
		if (h[0] == '[') return true;   // IPv6 literal
		const size_t colon = h.rfind(':');
		if (colon != std::string::npos) h = h.substr(0, colon);
		in_addr a4;
		if (::inet_pton(AF_INET, h.c_str(), &a4) == 1) return true;
		if (h == "localhost" || (h.size() > 10 && h.compare(h.size() - 10, 10, ".localhost") == 0)) return true;
		for (auto &n : cfg.allowed_hosts) if (http::lower(n) == h) return true;
		return false;
	}
	bool admin_ok(const http::Request &rq) const { return !admin_on() || basic_ok(rq) || bearer_ok(rq); }
	// exact station positions: only for a request that actually presents the admin credentials (with none
	// configured nobody can, and everyone sees the public, rounded positions)
	bool exact_ok(const http::Request &rq) const { return admin_on() && (basic_ok(rq) || bearer_ok(rq)); }
	bool read_ok(const http::Request &rq) const { return !login_on() || cfg.web_public_reads || basic_ok(rq) || bearer_ok(rq); }
	http::Response unauthorized(const http::Request &rq, bool change)
	{
		http::Response r = error(401, login_on() ? "this needs the server's login (HTTP Basic) or its token"
		                                         : "changes need the server's token: send Authorization: Bearer <token>");
		// the page asks with its own dialog (it sends X-Atmos-UI): a Basic challenge would make the browser ask too
		if (login_on()) r.headers.push_back({"WWW-Authenticate", rq.header("x-atmos-ui").empty() ? "Basic realm=\"atmos\", charset=\"UTF-8\"" : "AtmosLogin realm=\"atmos\""});
		else r.headers.push_back({"WWW-Authenticate", "Bearer realm=\"atmos\""});
		if (change) {   // at most one line per address per 10 s, with a count (a guessing run must not fill the log)
			Fails &f = fails[rq.peer];
			f.refused++;
			const double now = mono_s();
			if (now - f.last_log >= 10) {
				logf("web: refused a change from %s (no or wrong credentials; %ld refused since the last line)", rq.peer.c_str(), f.refused);
				f.last_log = now; f.refused = 0;
			}
		}
		return r;
	}

	// ---- stations (docs/api.md "Stations")
	ClientP find_station(int id)
	{
		std::lock_guard<std::mutex> lk(sh.reg_mu);
		for (auto &c : sh.registry) if (c->id == id && !c->dead) return c;
		return nullptr;
	}
	static bool station_token_ok(const http::Request &rq, const Client &c, const std::string &query_token = "")
	{
		const std::string &h = rq.header("x-atmos-station-token");
		return !c.token.empty() && (ct_equal(h, c.token) || (!query_token.empty() && ct_equal(query_token, c.token)));
	}
	static std::string query_param(const std::string &q, const std::string &name)
	{
		size_t i = 0;
		while (i <= q.size()) {
			const size_t e = q.find('&', i);
			const std::string kv = q.substr(i, e == std::string::npos ? std::string::npos : e - i);
			const size_t eq = kv.find('=');
			if (kv.substr(0, eq) == name && eq != std::string::npos) {
				std::string v, raw = kv.substr(eq + 1);
				for (size_t k = 0; k < raw.size(); k++) {
					if (raw[k] == '%' && k + 2 < raw.size() && std::isxdigit(static_cast<unsigned char>(raw[k + 1])) && std::isxdigit(static_cast<unsigned char>(raw[k + 2]))) {
						v += char(std::stoi(raw.substr(k + 1, 2), nullptr, 16)); k += 2;
					} else v += raw[k] == '+' ? ' ' : raw[k];
				}
				return v;
			}
			if (e == std::string::npos) break;
			i = e + 1;
		}
		return "";
	}
	static Json antenna_json(const Antenna &a)
	{
		Json j = Json::object().set("type", antenna_name(a.type)).set("height_m", a.height_m);
		if (a.type == AntennaType::Yagi) j.set("gain_dbi", a.gain_dbi).set("azimuth_deg", a.azimuth_deg);
		return j;
	}
	Json station_json(Client &c, const Snapshot &snap, bool exact)
	{
		Station s; bool ptt, intf;
		{ std::lock_guard<std::mutex> lk(c.upd_mu); s = c.want_st; ptt = c.want_ptt_only; intf = c.want_interference; }
		Json j = Json::object();
		j.set("id", c.id).set("call", c.call).set("lat", exact ? s.lat : public_deg(s.lat)).set("lon", exact ? s.lon : public_deg(s.lon))
		 .set("noise", noise_name(s.noise)).set("antenna", antenna_json(s.ant))
		 .set("tx_w", s.tx_w).set("keying", ptt ? "ptt" : "vox").set("interference", intf).set("connected", c.connected.load()).set("tx_allowed", c.tx_ok);
		for (auto &e : snap.st) if (e.id == c.id) {
			j.set("keyed", e.keyed).set("last_tx_s", e.since_tx_s >= 0 ? Json(e.since_tx_s) : Json()).set("noise_dbm_3k", e.noise_dbm);
			break;
		}
		return j;
	}
	// The same JSON as the audio socket's "status" event, from the snapshot (the station's view of the band)
	Json status_json(const Snapshot &snap, int id)
	{
		const SnapStation *me = nullptr;
		for (auto &e : snap.st) if (e.id == id) me = &e;
		if (!me) return Json();
		Json j = Json::object();
		j.set("sim_utc", utc_string(snap.sim_t)).set("sim_t", snap.sim_t).set("centre_khz", snap.khz).set("compression", snap.compress);
		{
			std::lock_guard<std::mutex> lk(sh.drv_mu);
			Json w = sh.wx_json.is_obj() ? sh.wx_json : Json::object();
			w.set("sfi", sh.drv.sfi).set("r12", sh.drv.r12()).set("kp", sh.drv.kp).set("sporadic_e", sh.drv.es_random);
			j.set("wx", w);
		}
		j.set("you", Json::object().set("id", me->id).set("call", me->call).set("keyed", me->keyed).set("tx_allowed", me->tx_ok).set("noise_dbm_3k", me->noise_dbm)
		                 .set("noise", noise_name(me->noise)).set("underruns", me->underruns).set("overruns", me->overruns).set("clipped_samples", me->clipped));
		Json arr = Json::array();
		for (auto &o : snap.st) {
			if (o.id == id) continue;
			Json e = Json::object();
			e.set("id", o.id).set("call", o.call).set("lat", public_deg(o.lat)).set("lon", public_deg(o.lon)).set("keyed", o.keyed);
			auto side = [&](int a, int b) {
				Json sd = Json::object();
				for (auto &p : snap.pairs) if (p.tx == a && p.rx == b) {
					sd.set("snr_db", p.snr_db).set("verdict", p.verdict).set("mode", p.mode).set("audible", p.audible).set("taps", p.taps);
					e.set("dist_km", public_km(p.dist_km));
				}
				return sd;
			};
			e.set("from", side(o.id, id)).set("to", side(id, o.id));
			arr.push(e);
		}
		j.set("stations", arr);
		j.set("server", Json::object().set("stations", int(snap.st.size())).set("max_stations", cfg.max_stations).set("load", snap.load).set("late_ticks", snap.late));
		return j;
	}
	Snapshot snapshot() { std::lock_guard<std::mutex> lk(sh.snap_mu); return sh.snap; }

	http::Response post_station(const http::Request &rq)
	{
		if (!cfg.station_password.empty() && !ct_equal(rq.header("x-atmos-station-password"), cfg.station_password))
			return error(401, "this server needs a station password to register: send X-Atmos-Station-Password");
		Json j;
		try { j = Json::parse(rq.body); } catch (const std::exception &e) { return error(400, std::string("body is not JSON: ") + e.what()); }
		StationFields f;
		std::string err;
		if (!parse_station(j, f, false, err)) return error(400, err);
		// --tx-password: without it the station may listen but not transmit; a wrong one is refused outright
		bool tx_ok = true;
		if (!cfg.tx_password.empty()) {
			const std::string &tp = rq.header("x-atmos-tx-password");
			if (!tp.empty() && !ct_equal(tp, cfg.tx_password)) return error(401, "wrong transmit password (X-Atmos-TX-Password); leave it out to register receive-only");
			tx_ok = (!tp.empty() && ct_equal(tp, cfg.tx_password)) || basic_ok(rq) || bearer_ok(rq);
		}
		auto c = std::make_shared<Client>();
		c->tx_ok = tx_ok;
		c->reg_addr = rq.peer;
		c->call = f.call; c->st = f.st; c->ptt_only = f.ptt_only; c->interference = f.interference && cfg.interference;
		c->want_st = f.st; c->want_ptt_only = f.ptt_only; c->want_interference = f.interference;
		c->token = random_token();
		c->disconnected_ms = now_ms();
		{
			std::lock_guard<std::mutex> lk(sh.reg_mu);
			int live = 0;
			for (auto &r : sh.registry) if (!r->dead) {
				live++;
				if (r->call == f.call) return error(409, "call sign " + f.call + " is already on the frequency (DELETE it first, or wait for it to time out)");
			}
			if (cfg.max_per_address > 0 && !exact_ok(rq)) {
				int mine = 0;
				for (auto &r : sh.registry) if (!r->dead && r->reg_addr == rq.peer) mine++;
				if (mine >= cfg.max_per_address)
					return error(429, "this address already has " + std::to_string(mine) + " stations registered (limit " + std::to_string(cfg.max_per_address) + ")");
			}
			if (live >= cfg.max_stations) {
				http::Response r = error(503, "server full (" + std::to_string(cfg.max_stations) + " stations)");
				r.headers.push_back({"Retry-After", "10"});
				return r;
			}
			c->id = sh.next_id++;
			sh.registry.push_back(c);
		}
		logf("station %d %s registered from %s: %.4f,%.4f noise %s, %.0f W, %s keying%s%s", c->id, c->call.c_str(), rq.peer.c_str(), f.st.lat, f.st.lon,
		     noise_name(f.st.noise), f.st.tx_w, f.ptt_only ? "ptt" : "vox", c->interference ? "" : ", no site interference",
		     c->tx_ok ? "" : ", RECEIVE ONLY (no transmit password)");
		Json r = welcome_event(*c, cfg, sh);
		r.obj.erase(r.obj.begin());   // drop "type": this is the registration answer, not an event
		const std::string path = "/ws/stations/" + std::to_string(c->id);
		r.set("token", c->token).set("ws_url", path + "?token=" + c->token).set("ws_path", path).set("grace_s", cfg.station_grace_s)
		 .set("station", station_json(*c, snapshot(), true));
		http::Response resp = json(201, r);
		resp.headers.push_back({"Location", "/api/stations/" + std::to_string(c->id)});
		return resp;
	}

	http::Response station_one(const http::Request &rq, int id)
	{
		ClientP c = find_station(id);
		if (!c) return error(404, "no station " + std::to_string(id) + " (it left, timed out or the band was restarted: register again)");
		const bool own = station_token_ok(rq, *c), admin = admin_on() && (basic_ok(rq) || bearer_ok(rq));
		if (rq.method == "GET" || rq.method == "HEAD") {
			if (!own && !read_ok(rq)) return unauthorized(rq, false);
			const Snapshot snap = snapshot();
			Json j = station_json(*c, snap, own || admin);
			j.set("centre_khz", sh.centre_khz.load()).set("status", status_json(snap, id));
			return json(200, j);
		}
		if (rq.method == "PATCH") {
			if (!own && !admin) return error(401, "changing a station needs its token: send X-Atmos-Station-Token");
			if (http::lower(rq.header("content-type")).compare(0, 16, "application/json") != 0) return error(415, "send the request with Content-Type: application/json");
			Json j;
			try { j = Json::parse(rq.body); } catch (const std::exception &e) { return error(400, std::string("body is not JSON: ") + e.what()); }
			StationFields f;
			{ std::lock_guard<std::mutex> lk(c->upd_mu); f.st = c->want_st; f.ptt_only = c->want_ptt_only; f.interference = c->want_interference; }
			std::string err;
			if (!parse_station(j, f, true, err)) return error(400, err);
			{
				std::lock_guard<std::mutex> lk(c->upd_mu);
				c->want_st = f.st; c->want_ptt_only = f.ptt_only; c->want_interference = f.interference;
				c->upd_pending = true;
			}
			return json(200, station_json(*c, snapshot(), true));
		}
		if (rq.method == "DELETE") {
			if (!own && !admin) return error(401, "deleting a station needs its token (X-Atmos-Station-Token) or the server's admin credentials");
			c->remove(own ? "deleted by the station" : "deleted by an administrator");
			c->begin_close(ws::kStationRemoved, "station deleted", Json::object().set("type", "closing").set("code", int(ws::kStationRemoved))
			                                                                  .set("reason", "station_removed").set("message", c->why()));
			sh.wake_io();
			logf("station %d %s: %s (from %s)", c->id, c->call.c_str(), c->why().c_str(), rq.peer.c_str());
			return json(200, Json::object().set("deleted", id));
		}
		http::Response r = error(405, "use GET, PATCH or DELETE");
		r.headers.push_back({"Allow", "GET, HEAD, PATCH, DELETE"});
		return r;
	}

	http::Response get_stations(const http::Request &rq)
	{
		if (!read_ok(rq)) return unauthorized(rq, false);
		std::vector<ClientP> all;
		{ std::lock_guard<std::mutex> lk(sh.reg_mu); for (auto &c : sh.registry) if (!c->dead) all.push_back(c); }
		const Snapshot snap = snapshot();
		Json a = Json::array();
		const bool exact = exact_ok(rq);
		for (auto &c : all) a.push(station_json(*c, snap, exact));
		return json(200, Json::object().set("centre_khz", sh.centre_khz.load()).set("max_stations", cfg.max_stations).set("stations", a));
	}

	// GET /ws/stations/{id}?token=... with the WebSocket upgrade headers -> 101, then the socket is the I/O thread's
	http::Response ws_upgrade(const http::Request &rq, int id)
	{
		if (rq.method != "GET") { http::Response r = error(405, "a WebSocket opens with GET"); r.headers.push_back({"Allow", "GET"}); return r; }
		ClientP c = find_station(id);
		if (!c) return error(404, "no station " + std::to_string(id) + ": register with POST /api/stations first");
		if (!station_token_ok(rq, *c, query_param(rq.query, "token"))) return error(401, "wrong or missing station token (?token= or X-Atmos-Station-Token)");
		if (http::lower(rq.header("upgrade")) != "websocket") return error(400, "this is a WebSocket endpoint: send Upgrade: websocket");
		if (http::lower(rq.header("connection")).find("upgrade") == std::string::npos) return error(400, "send Connection: Upgrade");
		if (rq.header("sec-websocket-version") != "13") {
			http::Response r = error(426, "WebSocket version 13 only");
			r.headers.push_back({"Sec-WebSocket-Version", "13"});
			return r;
		}
		std::string key = rq.header("sec-websocket-key"), raw;
		if (!ws::unbase64(key, raw) || raw.size() != 16) return error(400, "bad Sec-WebSocket-Key");
		http::Response r;
		r.status = 101;
		r.headers = {{"Upgrade", "websocket"}, {"Connection", "Upgrade"}, {"Sec-WebSocket-Accept", ws::accept_key(key)}};
		Shared *shp = &sh;
		const std::string client = rq.peer;   // the X-Forwarded-For client behind a trusted proxy, not the proxy
		r.upgrade = [shp, c, client](int fd, const std::string &left, const std::string &) {
			{ std::lock_guard<std::mutex> lk(shp->att_mu); shp->attach_q.push_back(Shared::Attach{fd, c, left, client}); }
			shp->wake_io();
		};
		return r;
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
				return error(409, "the centre frequency is changed with POST /api/frequency {\"khz\": F, \"confirm\": true}: it disconnects "
				                  "every station (they must reconnect), so it is not a setting (docs/api.md)");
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
		if (wx_change) save_propagation();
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
			save_clock();
		}
		return json(200, state(exact_ok(rq)));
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
		save_propagation();
		Json st = state(exact_ok(rq));
		st.set("forced", force);
		return json(202, st);
	}

	// POST /api/frequency and POST /api/restart: a band restart (docs/api.md). Disruptive by design: every
	// station is disconnected, so it needs "confirm": true, and restarts are at most one per
	// --restart-min-interval (default 10 s: a script restarting in a loop would otherwise keep the band down).
	http::Response band_restart(const http::Request &rq, bool frequency)
	{
		Json j;
		try { j = Json::parse(rq.body.empty() ? "{}" : rq.body); } catch (const std::exception &e) { return error(400, std::string("body is not JSON: ") + e.what()); }
		if (!j.is_obj()) return error(400, "body must be a JSON object");
		const double cur = sh.centre_khz.load();
		double khz = cur;
		bool confirm = false, has_khz = false;
		for (auto &kv : j.obj) {
			if (kv.first == "confirm") {
				if (kv.second.type != Json::Bool) return error(400, "confirm must be true or false");
				confirm = kv.second.b;
			} else if (frequency && (kv.first == "khz" || kv.first == "centre_khz")) {
				if (!kv.second.is_num() || !(kv.second.num >= 1000 && kv.second.num <= 30000)) return error(400, kv.first + " must be a number, 1000-30000 kHz");
				khz = std::round(kv.second.num * 10) / 10; has_khz = true;   // 100 Hz resolution, as shown
			} else return error(400, "unknown key '" + kv.first + "'" + (frequency ? " (khz, confirm)" : " (confirm)"));
		}
		if (frequency && !has_khz) return error(400, "khz is required (1000-30000)");
		if (frequency && std::fabs(khz - cur) < 0.05) {
			Json st = state(exact_ok(rq)); st.set("changed", false).set("disconnected", 0);
			return json(200, st);   // already there: nobody is disconnected (use /api/restart to restart anyway)
		}
		const std::vector<std::string> calls = on_air();
		if (!confirm) {
			char b[512];
			if (frequency)
				std::snprintf(b, sizeof b, "changing the frequency from %.1f to %.1f kHz disconnects every station (%zu registered now) and cuts off any "
				                           "over in progress; registrations are kept and each station must reconnect (atmos 2.x clients do it by "
				                           "themselves). Send \"confirm\": true to do it.", cur, khz, calls.size());
			else
				std::snprintf(b, sizeof b, "restarting the band disconnects every station (%zu registered now), drops every registration and resets "
				                           "every path; each station must register again (atmos 2.x clients do it by themselves). "
				                           "Send \"confirm\": true to do it.", calls.size());
			Json e = Json::object().set("error", b).set("confirm_required", true).set("stations", int(calls.size()));
			Json ca = Json::array(); for (auto &c : calls) ca.push(c);
			e.set("calls", ca).set("centre_khz", cur);
			if (frequency) e.set("new_khz", khz);
			return json(409, e);
		}
		const auto now = std::chrono::steady_clock::now();
		const double since = std::chrono::duration<double>(now - last_restart).count();
		if (restarted && since < cfg.restart_min_s) {
			const int wait = int(std::ceil(cfg.restart_min_s - since));
			http::Response r = error(429, "a band restart ran " + std::to_string(int(since)) + " s ago; wait " + std::to_string(wait) + " s and try again");
			r.headers.push_back({"Retry-After", std::to_string(wait)});
			return r;
		}
		restarted = true; last_restart = now;
		const char *reason = frequency ? "frequency_change" : "restart";
		logf("web: band restart (%s, %.1f -> %.1f kHz) from %s", reason, cur, khz, rq.peer.c_str());
		long req;
		{
			std::lock_guard<std::mutex> lk(sh.restart_mu);
			sh.restart_khz = khz; sh.restart_reason = reason;
			req = ++sh.restart_req;
		}
		const auto until = now + std::chrono::milliseconds(1000);
		while (sh.restart_done.load() < req && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
		const int dropped = sh.restart_done.load() >= req ? sh.restart_dropped.load() : int(calls.size());
		if (frequency) sh.state.put("frequency", Json::object().set("centre_khz", khz));
		last_restart_json = Json::object().set("utc", utc_string(wall_utc())).set("reason", reason).set("from_khz", cur).set("centre_khz", khz)
		                        .set("disconnected", dropped);
		Json st = state(exact_ok(rq));
		st.set("changed", true).set("disconnected", dropped);
		return json(200, st);
	}

	static double mono_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
	// Every request: a client that keeps failing credentials is held off (429) for 5 minutes after 10
	// failures in 5 minutes, so passwords and tokens cannot be guessed at line rate.
	http::Response guarded(const http::Request &rq)
	{
		const double now = mono_s();
		if (rq.via.empty() && !rq.header("x-forwarded-for").empty() && !xff_warned) {   // behind a proxy we were not told about
			xff_warned = true;
			logf("web: WARNING: requests from %s carry X-Forwarded-For, but it is not a --trusted-proxy: every client behind it counts "
			     "as %s (one guesser locks everyone out, and the per-address limits apply to all of them together). Add --trusted-proxy %s.",
			     rq.peer.c_str(), rq.peer.c_str(), rq.peer.c_str());
		}
		if (fails.size() > 4096)   // forget the old ones
			for (auto it = fails.begin(); it != fails.end();) it = (it->second.blocked_until < now && now - it->second.first > 300) ? fails.erase(it) : std::next(it);
		auto it = fails.find(rq.peer);
		if (it != fails.end() && it->second.blocked_until > now) {
			http::Response r = error(429, "too many failed logins from your address; try again later");
			r.headers.push_back({"Retry-After", std::to_string(int(std::ceil(it->second.blocked_until - now)))});
			return r;
		}
		http::Response r = handle(rq);
		const bool creds = !rq.header("authorization").empty() || !rq.header("x-atmos-station-password").empty() ||
		                   !rq.header("x-atmos-tx-password").empty() || !rq.header("x-atmos-station-token").empty() ||
		                   rq.query.find("token=") != std::string::npos;
		if (r.status == 401 && creds) {
			Fails &f = fails[rq.peer];
			if (now - f.first > 300) { f.n = 0; f.first = now; }
			if (++f.n >= 10) {
				f.blocked_until = now + 300;
				logf("web: %s failed credentials %d times in 5 minutes: held off for 5 minutes", rq.peer.c_str(), f.n);
				f.n = 0; f.first = now;
			}
		}
		return r;
	}

	http::Response handle(const http::Request &rq)
	{
		const bool get = rq.method == "GET" || rq.method == "HEAD";
		auto only = [&](const char *allow) {
			http::Response r = error(405, std::string("method not allowed here; use ") + allow);
			r.headers.push_back({"Allow", allow});
			return r;
		};
		auto id_after = [&](const std::string &prefix) -> int {   // /prefix/{id}, else -1
			if (rq.path.compare(0, prefix.size(), prefix) != 0 || rq.path.size() == prefix.size() || rq.path.size() > prefix.size() + 9) return -1;
			for (size_t i = prefix.size(); i < rq.path.size(); i++) if (!std::isdigit(static_cast<unsigned char>(rq.path[i]))) return -1;
			return std::atoi(rq.path.c_str() + prefix.size());
		};
		if (rq.path == "/healthz") {   // always open: container health checks
			if (!get) return only("GET, HEAD");
			http::Response r; r.content_type = "text/plain; charset=utf-8"; r.body = "ok\n";
			return r;
		}
		// stations: always served (also with --no-web)
		if (const int id = id_after("/ws/stations/"); id >= 0) return ws_upgrade(rq, id);
		if (rq.path == "/api/stations") {
			if (get) return get_stations(rq);
			if (rq.method != "POST") return only("GET, HEAD, POST");
			if (http::lower(rq.header("content-type")).compare(0, 16, "application/json") != 0) return error(415, "send the request with Content-Type: application/json");
			return post_station(rq);
		}
		if (const int id = id_after("/api/stations/"); id >= 0) return station_one(rq, id);

		const bool admin_path = rq.path == "/" || rq.path == "/index.html" || rq.path == "/api/state" || rq.path == "/api/settings" ||
		                        rq.path == "/api/swpc/refresh" || rq.path == "/api/frequency" || rq.path == "/api/restart";
		if (admin_path && !cfg.web) return error(404, "the web page and admin API are off on this server (--no-web)");
		if (rq.path == "/" || rq.path == "/index.html") {
			if (!get) return only("GET, HEAD");
			if (!read_ok(rq)) return unauthorized(rq, false);
			http::Response r;
			r.content_type = "text/html; charset=utf-8";
			r.body = kWebPage;
			r.headers = {{"Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
			                                         "connect-src 'self'; img-src data:; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"},
			             {"Referrer-Policy", "no-referrer"}, {"X-Frame-Options", "DENY"}};
			return r;
		}
		if (rq.path == "/api/state") {
			if (!get) return only("GET, HEAD");
			if (!read_ok(rq)) return unauthorized(rq, false);
			return json(200, state(exact_ok(rq)));
		}
		if (admin_path) {
			if (rq.method != "POST") return only("POST");
			if (!admin_ok(rq)) return unauthorized(rq, true);
			if (!admin_on() && !host_ok(rq))   // DNS rebinding: a web page cannot drive an open server through a name of its own
				return error(421, "this server takes changes only through its address, localhost or a name given with --allowed-host "
				                  "(the request came for '" + rq.header("host").substr(0, 100) + "')");
			// JSON only: a cross-site form cannot send this type without a CORS preflight, which is never answered
			if (http::lower(rq.header("content-type")).compare(0, 16, "application/json") != 0)
				return error(415, "send the request with Content-Type: application/json");
			if (rq.path == "/api/frequency") return band_restart(rq, true);
			if (rq.path == "/api/restart") return band_restart(rq, false);
			return rq.path == "/api/settings" ? post_settings(rq) : post_refresh(rq);
		}
		return error(404, "not found: " + rq.path.substr(0, 200));
	}
};

static bool admin_on_cfg(const Config &c) { return !c.web_user.empty() || !c.web_token.empty(); }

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
	    "  One simulated 3 kHz HF segment shared by networked stations. REST API: docs/api.md; audio: docs/server.md.\n"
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
	    "  --iono-model M        ionosphere climatology: ccir (default; CCIR Report 340 maps), ursi (URSI-88 foF2),\n"
	    "                        parametric (atmos's old hand fit)\n"
	    "  --no-iono-live        with --now: do not fetch prop.kc2g.com (effective sunspot number and live ionosonde\n"
	    "                        measurements that correct the maps near each ionosonde)\n"
	    "  --cache DIR           SWPC cache directory (default $XDG_CACHE_HOME/atmos or ~/.cache/atmos)\n"
	    "\n"
	    "  ONE port carries everything: the web page, the REST API (docs/api.md) and the stations' audio\n"
	    "  WebSockets (docs/server.md). Stations register with POST /api/stations.\n"
	    "  --bind ADDR           listen address (default 0.0.0.0: ALL interfaces; 127.0.0.1 for this host only)\n"
	    "  --port N              TCP port (default 8080; 0 = any free port, printed on stdout as `listening ADDR PORT`)\n"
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
	    "  --status-every S      seconds between status events on each audio WebSocket (default 5)\n"
	    "  --idle-timeout S      close an audio WebSocket that sends nothing for this long (default 30)\n"
	    "  --station-grace S     remove a station whose audio WebSocket stays closed this long (default 30),\n"
	    "                        so a reconnecting client keeps its id and settings meanwhile\n"
	    "  --bench N [--bench-seconds S]   CPU benchmark with N stations, all keyed; prints and exits\n"
	    "\n"
	    "  Authentication: ALL OFF BY DEFAULT. Then anyone who can reach the port can change the band and\n"
	    "  register stations. Every credential below crosses plain HTTP readable by anyone on the path: put\n"
	    "  a TLS proxy in front before exposing the port beyond a network you trust.\n"
	    "  --web-user NAME --web-password PASS   an HTTP Basic login for the page and the admin API. With it,\n"
	    "                        the page and every read need the login too, unless --web-public-reads.\n"
	    "                        Prefer $ATMOS_WEB_USER / $ATMOS_WEB_PASSWORD or --web-password-file FILE:\n"
	    "                        a command line is visible to every user of the machine.\n"
	    "  --web-public-reads    with a login: the page and GET /api/state stay open; changes need the login\n"
	    "  --web-token SECRET    admin bearer token for scripts (\"Authorization: Bearer SECRET\"; also\n"
	    "                        $ATMOS_WEB_TOKEN). Either the login or the token authorises an admin request;\n"
	    "                        with only a token, reads stay open and changes need it.\n"
	    "  --station-password P  registering a station needs \"X-Atmos-Station-Password: P\" (also\n"
	    "                        $ATMOS_STATION_PASSWORD). A station's own requests use its session token.\n"
	    "  --trusted-proxy ADDR  a reverse proxy (nginx) at ADDR: its X-Forwarded-For names the client (for\n"
	    "                        logs and the per-address limits), and it is exempt from the per-address\n"
	    "                        connection limit. Repeatable. Without it every client behind a proxy\n"
	    "                        counts as the proxy.\n"
	    "  --allowed-host NAME   with no login or token set, changes are taken only through an IP address,\n"
	    "                        localhost or a NAME given here (stops DNS rebinding). Repeatable.\n"
	    "  --max-per-address N   live stations one client address may register (default 4; 0 = no limit;\n"
	    "                        the admin login/token is exempt)\n"
	    "  --restart-min-interval S  least seconds between two band restarts or frequency changes (default 10)\n"
	    "  --station-loss DB     taken off every received signal: real stations' feedlines, grounds and\n"
	    "                        antennas against the model's ideal ones (default 15: WSPR offset + ear;\n"
	    "                        0 = the bare propagation model)\n"
	    "  --tx-password P       anyone may register and listen, but a station transmits only if it\n"
	    "                        registered with \"X-Atmos-TX-Password: P\" (or the admin login/token);\n"
	    "                        without it, it is receive-only (also $ATMOS_TX_PASSWORD)\n"
	    "  --no-web              no web page and no admin API (the station endpoints stay)\n"
	    "  --state FILE          save what the web page / API changes (frequency, space weather, ionosphere,\n"
	    "                        sporadic E, clock) to FILE and restore it at startup, OVER the command line's\n"
	    "                        values (per group; docs/server.md). Without it nothing persists.\n");
}

int main(int argc, char **argv)
{
	Config cfg;
	cfg.drv.station_loss_db = 15;    // real stations, not ideal ones (Drivers::station_loss_db; --station-loss 0 = the bare model)
	std::string state_path, web_password_file;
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
		else if (a == "--iono-model") { if (!parse_iono_model(need(i), cfg.drv.model)) { std::fprintf(stderr, "atmos-server: --iono-model takes ccir, ursi or parametric\n"); return 2; } }
		else if (a == "--no-iono-live") cfg.iono_live = false;
		else if (a == "--es-seed") cfg.drv.es_seed = std::strtoull(need(i), nullptr, 10);
		else if (a == "--station-loss") cfg.drv.station_loss_db = std::atof(need(i));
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
		else if (a == "--web-port") { cfg.port = std::atoi(need(i)); std::fprintf(stderr, "atmos-server: --web-port is now --port (one listener since 2.0.0)\n"); }
		else if (a == "--web-bind") { cfg.bind = need(i); std::fprintf(stderr, "atmos-server: --web-bind is now --bind (one listener since 2.0.0)\n"); }
		else if (a == "--web-token") cfg.web_token = need(i);
		else if (a == "--web-user") cfg.web_user = need(i);
		else if (a == "--web-password") cfg.web_password = need(i);
		else if (a == "--web-password-file") web_password_file = need(i);
		else if (a == "--web-public-reads") cfg.web_public_reads = true;
		else if (a == "--station-password") cfg.station_password = need(i);
		else if (a == "--tx-password") cfg.tx_password = need(i);
		else if (a == "--trusted-proxy") cfg.trusted_proxies.push_back(need(i));
		else if (a == "--allowed-host") cfg.allowed_hosts.push_back(need(i));
		else if (a == "--max-per-address") cfg.max_per_address = std::atoi(need(i));
		else if (a == "--restart-min-interval") cfg.restart_min_s = std::atof(need(i));
		else if (a == "--station-grace") cfg.station_grace_s = std::atof(need(i));
		else if (a == "--no-web") cfg.web = false;
		else if (a == "--state") state_path = need(i);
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
	if (cfg.port < 0 || cfg.port > 65535) { std::fprintf(stderr, "--port must be 0-65535\n"); return 2; }
	if (!(cfg.station_grace_s >= 0 && cfg.station_grace_s <= 86400)) { std::fprintf(stderr, "--station-grace must be 0-86400 s\n"); return 2; }
	auto env = [](const char *n, std::string &v) { const char *t = std::getenv(n); if (v.empty() && t) v = t; };
	env("ATMOS_WEB_TOKEN", cfg.web_token);
	env("ATMOS_WEB_USER", cfg.web_user);
	env("ATMOS_WEB_PASSWORD", cfg.web_password);
	env("ATMOS_STATION_PASSWORD", cfg.station_password);
	env("ATMOS_TX_PASSWORD", cfg.tx_password);
	if (!web_password_file.empty()) {
		std::string pw;
		if (!atmos::swpc::read_file(web_password_file, pw)) { std::fprintf(stderr, "atmos-server: cannot read --web-password-file %s\n", web_password_file.c_str()); return 2; }
		while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r')) pw.pop_back();
		cfg.web_password = pw;
	}
	if (cfg.web_user.empty() != cfg.web_password.empty()) { std::fprintf(stderr, "atmos-server: a login needs both --web-user and --web-password (or ATMOS_WEB_USER and ATMOS_WEB_PASSWORD)\n"); return 2; }
	if (cfg.web_user.find(':') != std::string::npos) { std::fprintf(stderr, "atmos-server: --web-user cannot contain ':'\n"); return 2; }
	if (cfg.start_now) cfg.start_utc = wall_utc();
	if (cfg.cache_dir.empty()) {
		const char *x = std::getenv("XDG_CACHE_HOME"), *h = std::getenv("HOME");
		if (!h || !*h) { const passwd *pw = ::getpwuid(::getuid()); h = pw && pw->pw_dir && *pw->pw_dir ? pw->pw_dir : nullptr; }
		if (!(x && *x) && !h) { std::fprintf(stderr, "atmos-server: no home directory to cache in: give --cache DIR\n"); return 2; }
		cfg.cache_dir = x && *x ? std::string(x) + "/atmos" : std::string(h ? h : "/tmp") + "/.cache/atmos";
		if (!(x && *x) && h) ::mkdir((std::string(h) + "/.cache").c_str(), 0755);
	}
	if (cfg.threads <= 0) cfg.threads = std::max(1, int(std::thread::hardware_concurrency()) - 1);
	if (cfg.bench > 0) { if (cfg.bench < 2) cfg.bench = 2; return run_bench(cfg); }

	Shared sh;
	if (!state_path.empty()) {
		sh.state.path = state_path;
		restore_state(cfg, sh.state);
		if (cfg.start_now) cfg.start_utc = wall_utc();
	}
	sh.centre_khz = cfg.khz;

	std::signal(SIGPIPE, SIG_IGN);
	struct sigaction sa{};
	sa.sa_handler = [](int) { g_stop = true; };
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);

	{
		Settings &s = sh.set;
		s.wx_swpc = cfg.wx_swpc;
		s.sfi = cfg.drv.sfi; s.kp = cfg.drv.kp; s.ssn = cfg.drv.ssn;
		s.sfi_set = cfg.sfi_set; s.kp_set = cfg.kp_set; s.ssn_set = cfg.ssn_set;
		s.foF2 = cfg.drv.foF2_mhz; s.foE = cfg.drv.foE_mhz; s.hmF2 = cfg.drv.hmF2_km; s.foEs = cfg.drv.foEs_mhz; s.muf3000 = cfg.drv.muf3000_mhz;
		s.es_random = cfg.drv.es_random; s.es_seed = cfg.drv.es_seed; s.station_loss = cfg.drv.station_loss_db;
		s.iono_model = cfg.drv.model; s.iono_live = cfg.iono_live;
	}
	// SWPC: fetch at startup in swpc mode; otherwise read the cache only, so the web page can show the last
	// fetched values next to the manual ones
	load_swpc(cfg, sh, cfg.wx_swpc, false);

	// ONE listener: the page, the REST API and the stations' audio WebSockets
	if (::pipe(sh.wake) != 0) { std::perror("pipe"); return 1; }
	for (int fd : sh.wake) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
	int port = 0;
	std::string lerr;
	const int lfd = atmos::http::listen_tcp(cfg.bind, cfg.port, &port, lerr);
	if (lfd < 0) { std::fprintf(stderr, "atmos-server: cannot listen on %s:%d: %s (--bind ADDR, --port N)\n", cfg.bind.c_str(), cfg.port, lerr.c_str()); return 1; }
	std::printf("listening %s %d\n", cfg.bind.c_str(), port);
	std::fflush(stdout);
	logf("%s: %.1f kHz, simulated UTC %s (x%g), %d stations max, %d DSP threads, block %d, noise %.0f dBFS, fading %s, listening on %s:%d",
	     kVersionString, cfg.khz, utc_string(cfg.start_utc).c_str(), cfg.compress, cfg.max_stations, cfg.threads + 1, cfg.block, cfg.noise_dbfs,
	     cfg.fading ? "on" : "off", cfg.bind.c_str(), port);
	logf("stations: POST http://%s:%d/api/stations, audio on ws://%s:%d/ws/stations/{id} (%s; a station with no audio connection for %g s is removed)",
	     cfg.bind.c_str(), port, cfg.bind.c_str(), port, cfg.station_password.empty() ? (cfg.tx_password.empty() ? "registration open" : "registration open; transmitting needs the TX password")
	                                                          : "registration needs the station password",
	     cfg.station_grace_s);
	if (cfg.web) {
		std::string a;
		if (!cfg.web_user.empty()) a = std::string("login '") + cfg.web_user + "' (HTTP Basic)" + (cfg.web_token.empty() ? "" : " or the token") +
		                               (cfg.web_public_reads ? " for changes; the page and reads are open" : " for the page, reads and changes");
		else if (!cfg.web_token.empty()) a = "changes need the --web-token; the page and reads are open";
		else a = "NO AUTHENTICATION: anyone who can reach this port can change the band (--web-user/--web-password or --web-token)";
		logf("web page on http://%s:%d/ (%s)", cfg.bind.c_str(), port, a.c_str());
		if (admin_on_cfg(cfg)) logf("note: plain HTTP sends the password and token readable on the wire; put a TLS proxy in front before exposing this port");
	} else logf("web page and admin API off (--no-web); the station endpoints stay on");

	std::thread io([&] { io_thread(cfg, sh); });
	std::thread wx([&] { wx_thread(cfg, sh); });
	Web web{cfg, sh, wall_utc(), {}, {}, false, Json(), {}, false};
	auto wlog = [](const std::string &m) { logf("%s", m.c_str()); };
	std::thread wt([&, wlog] {
		atmos::http::Options ho;
		ho.trusted_proxies = cfg.trusted_proxies;
		atmos::http::serve(lfd, [&](const atmos::http::Request &rq) { return web.guarded(rq); }, ho, g_stop, wlog);
	});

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
	sh.wake_io();
	io.join();   // closes every audio WebSocket with 1001 "server shutting down"
	sh.wx_cv.notify_all();
	wx.join();
	wt.join();
	::close(lfd);
	return 0;
}
