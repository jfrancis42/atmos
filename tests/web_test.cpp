// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// web_test — end-to-end test of atmos-server's one port: the web page, the REST API (docs/api.md) and the
// stations' audio WebSockets (docs/server.md). Starts ../server/atmos-server on 127.0.0.1 with an ephemeral
// port and an empty SWPC cache directory, in manual space-weather mode (no network is touched), and checks:
//
//   * the page and GET /api/state; POST /api/settings and each change reflected; validation errors
//   * the station endpoints: register (validation, duplicate call 409), list, get, PATCH with the station's
//     token (applied by the mixer), DELETE; the audio WebSocket handshake (token, version, upgrade headers)
//   * hostile HTTP (garbage, oversize, chunked, cut off, pipelined, idle) and hostile WebSocket frames
//     (unmasked, bad opcode, oversize, invalid UTF-8): answered or dropped, the server keeps serving
//   * a stalled client (never reads its audio) does not stall the others
//   * a frequency change (409 without confirm; with it the clients reconnect by themselves, keep their
//     registration, and see the new centre), a band restart (clients register again; 429 when too soon)
//   * the server killed and started again: the client registers again and carries on
//   * --state: API changes survive a restart, over the command line
//   * authentication: off by default; --web-token; --web-user/--web-password (Basic: 401 + challenge without,
//     200 with, wrong password 401, malformed headers safe, reads need it unless --web-public-reads);
//     --station-password
//
// About 30 s (the server runs in real time).
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include "atmos/client.hpp"
#include "hfsim/version.hpp"
#include "atmos/ws.hpp"

using atmos::Json;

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
	int port = 0, web = 0;
	FILE *out = nullptr;
	bool start(const std::vector<std::string> &extra, const std::string &cache, int want_port = 0,
	           const std::vector<std::pair<std::string, std::string>> &env = {})
	{
		int pfd[2];
		if (::pipe(pfd) != 0) return false;
		pid = ::fork();
		if (pid == 0) {
			::dup2(pfd[1], 1);
			::close(pfd[0]); ::close(pfd[1]);
			if (!std::getenv("WEB_TEST_VERBOSE")) { const int dn = ::open("/dev/null", O_WRONLY); if (dn >= 0) ::dup2(dn, 2); }
			for (const char *v : {"ATMOS_WEB_TOKEN", "ATMOS_WEB_USER", "ATMOS_WEB_PASSWORD", "ATMOS_STATION_PASSWORD", "ATMOS_TX_PASSWORD"}) ::unsetenv(v);
			for (auto &e : env) ::setenv(e.first.c_str(), e.second.c_str(), 1);
			std::vector<std::string> args = {"../server/atmos-server", "--bind", "127.0.0.1", "--port", std::to_string(want_port), "--threads", "1",
			                                 "--cache", cache, "--restart-min-interval", "3"};
			args.insert(args.end(), extra.begin(), extra.end());
			std::vector<char *> av;
			for (auto &a : args) av.push_back(const_cast<char *>(a.c_str()));
			av.push_back(nullptr);
			::execv(av[0], av.data());
			std::perror("exec ../server/atmos-server");
			::_exit(127);
		}
		::close(pfd[1]);
		out = ::fdopen(pfd[0], "r");
		char line[256] = {0}, host[64];
		if (!out || !std::fgets(line, sizeof line, out) || std::sscanf(line, "listening %63s %d", host, &port) != 2) return false;
		web = port;   // one port since 2.0.0
		return true;
	}
	bool alive() const { return pid > 0 && ::waitpid(pid, nullptr, WNOHANG) == 0; }
	void stop()
	{
		if (pid > 0) { ::kill(pid, SIGTERM); int st; ::waitpid(pid, &st, 0); }
		pid = -1;
		if (out) { std::fclose(out); out = nullptr; }
	}
	~Server() { stop(); }
};

static int dial(int port)
{
	const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(uint16_t(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	timeval tv{5, 0};
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0) { ::close(fd); return -1; }
	return fd;
}

// Send raw bytes, read until the server closes (or 5 s pass). Returns everything received.
static std::string raw(int port, const std::string &req)
{
	const int fd = dial(port);
	if (fd < 0) return "";
	(void)!::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
	std::string got;
	char buf[65536];
	ssize_t n;
	while ((n = ::recv(fd, buf, sizeof buf, 0)) > 0) got.append(buf, size_t(n));
	::close(fd);
	return got;
}

struct Resp { int status = 0; std::string head, body; Json json; };
static Resp http(int port, const std::string &method, const std::string &path, const std::string &body = "",
                 const std::string &ctype = "application/json", const std::string &extra = "")
{
	std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n" + extra;
	if (method == "POST" || method == "PATCH") req += "Content-Type: " + ctype + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
	req += "\r\n" + body;
	Resp r;
	const std::string got = raw(port, req);
	const size_t he = got.find("\r\n\r\n");
	if (got.compare(0, 9, "HTTP/1.1 ") != 0 || he == std::string::npos) return r;
	r.status = std::atoi(got.c_str() + 9);
	r.head = got.substr(0, he);
	r.body = got.substr(he + 4);
	try { r.json = Json::parse(r.body); } catch (...) {}
	return r;
}


// A raw WebSocket for hostile-frame tests: handshake by hand, then frames from atmos::ws.
struct RawWs {
	int fd = -1;
	int status = 0;
	std::string left;
	bool open(int port, const std::string &path, int rcvbuf = 0, const std::string &version = "13")
	{
		fd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (rcvbuf) ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
		sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(uint16_t(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		timeval tv{5, 0};
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0) return false;
		const std::string q = "GET " + path + " HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
		                      "Sec-WebSocket-Version: " + version + "\r\n\r\n";
		(void)!::send(fd, q.data(), q.size(), MSG_NOSIGNAL);
		std::string in; char b[4096];
		size_t he;
		while ((he = in.find("\r\n\r\n")) == std::string::npos) { const ssize_t n = ::recv(fd, b, sizeof b, 0); if (n <= 0) return false; in.append(b, size_t(n)); }
		status = std::atoi(in.c_str() + 9);
		left = in.substr(he + 4);
		return status == 101 && in.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos;   // RFC 6455's own example
	}
	void send_raw(const std::string &s) { (void)!::send(fd, s.data(), s.size(), MSG_NOSIGNAL); }
	// read until a Close frame arrives (or the socket ends); returns its code (0: none)
	int wait_close(int max_ms = 3000)
	{
		atmos::ws::Parser p(false);
		if (!left.empty()) p.feed(left.data(), left.size());
		const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
		char b[65536];
		while (std::chrono::steady_clock::now() < end) {
			uint8_t op; std::string pl;
			while (p.next(op, pl)) if (op == atmos::ws::Close) { uint16_t c; std::string r; atmos::ws::decode_close(pl, c, r); return c; }
			const ssize_t n = ::recv(fd, b, sizeof b, 0);
			if (n <= 0) return 0;
			p.feed(b, size_t(n));
		}
		return 0;
	}
	~RawWs() { if (fd >= 0) ::close(fd); }
};

// A station streaming in the background (the real client library, reconnect on)
struct Streamer {
	atmos::Client cl;
	std::atomic<long> blocks{0};
	std::atomic<bool> quit{false};
	std::thread th;
	std::vector<std::string> events;
	std::mutex ev_mu;
	bool start(int port, const char *call, double lat, double lon, std::string &err)
	{
		atmos::Registration reg; reg.call = call; reg.lat = lat; reg.lon = lon; reg.keying = "ptt";
		cl.on_event = [this](const atmos::Client::Event &e) { std::lock_guard<std::mutex> lk(ev_mu); events.push_back(e.message); };
		if (!cl.connect("ws://127.0.0.1:" + std::to_string(port) + "/ws", reg, err)) return false;
		th = std::thread([this] {
			std::vector<int16_t> rx, tx;
			while (!quit) {
				if (!cl.recv_audio(rx)) break;
				blocks++;
				tx.assign(rx.size(), 0);
				cl.send_audio(tx.data(), tx.size(), false);
			}
		});
		return true;
	}
	long flow(int ms) { const long a = blocks; std::this_thread::sleep_for(std::chrono::milliseconds(ms)); return blocks - a; }
	bool wait_reconnects(long n, int ms)
	{
		for (int i = 0; i < ms / 50 && cl.reconnects() < n; i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
		return cl.reconnects() >= n && cl.state() == atmos::Client::State::Connected;
	}
	void stop() { quit = true; cl.abort(); if (th.joinable()) th.join(); }
	~Streamer() { stop(); }
};

static std::string basic(const std::string &u, const std::string &p) { return "Authorization: Basic " + atmos::ws::base64(u + ":" + p) + "\r\n"; }

int main()
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	if (::access("../server/atmos-server", X_OK) != 0) { std::printf("web_test: ../server/atmos-server not built\n"); return 1; }
	char tmpl[] = "/tmp/atmos-web-test-XXXXXX";
	const char *cache = ::mkdtemp(tmpl);
	if (!cache) { std::perror("mkdtemp"); return 1; }
	const std::string state_file = std::string(cache) + "/settings.json";

	std::printf("web_test run 1: no authentication (the default)\n");
	{
		Server srv;
		if (!srv.start({"--utc", "2026-12-06 18:00", "--sfi", "120", "--kp", "2", "--no-es", "--state", state_file}, cache)) { check(false, "server starts"); return 1; }
		check(true, "server starts (one port: %d)", srv.port);

		Resp r = http(srv.web, "GET", "/");
		check(r.status == 200 && r.body.find("<!DOCTYPE html>") == 0 && r.body.find("/api/state") != std::string::npos, "GET / serves the page (%d, %zu bytes)", r.status, r.body.size());
		check(r.head.find("Content-Security-Policy") != std::string::npos && r.head.find("text/html") != std::string::npos, "the page is text/html with a CSP");
		{
			std::string b = r.body;
			for (size_t p; (p = b.find("http://www.w3.org/2000/svg")) != std::string::npos;) b.erase(p, 26);
			check(b.find("http://") == std::string::npos && b.find("https://") == std::string::npos && b.find("//cdn") == std::string::npos,
			      "the page loads nothing from elsewhere (no absolute URLs besides the SVG namespace)");
		}
		r = http(srv.web, "GET", "/api/state");
		check(r.status == 200 && r.json.is_obj(), "GET /api/state is JSON (%d)", r.status);
		check(r.json["version"].string_or("") == ATMOS_VERSION, "state version %s", r.json["version"].string_or("?").c_str());
		check(r.json["centre_khz"].number_or(0) == 14300, "centre 14300 kHz");
		check(r.json["wx"]["source"].string_or("") == "manual" && r.json["wx"]["sfi"]["value"].number_or(0) == 120, "space weather manual, SFI 120");
		check(r.json["wx"]["swpc"]["available"].bool_or(true) == false, "no SWPC data (empty cache, no network)");
		check(r.json["clock"]["sim_utc"].string_or("").compare(0, 16, "2026-12-06T18:00") == 0, "clock 2026-12-06 18:00Z");
		check(r.json["auth_required"].bool_or(true) == false && r.json["auth"]["login"].bool_or(true) == false && r.json["auth"]["station_password"].bool_or(true) == false,
		      "authentication off by default (auth_required false, no login, no station password)");

		// ---- the station endpoints
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0REST","lat":39.5})");
		check(r.status == 400 && r.json["error"].string_or("").find("lat") != std::string::npos, "register without lon -> 400 (%s)", r.json["error"].string_or("").c_str());
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0REST","lat":39.5,"lon":-104,"noise":"loud"})");
		check(r.status == 400 && r.json["error"].string_or("").find("noise") != std::string::npos, "bad noise -> 400");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0 REST","lat":39.5,"lon":-104})");
		check(r.status == 400, "bad call sign -> 400");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0REST","lat":39.5,"lon":-104,"wat":1})");
		check(r.status == 400 && r.json["error"].string_or("").find("wat") != std::string::npos, "unknown field -> 400");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0REST","lat":39.5,"lon":-104})", "text/plain");
		check(r.status == 415, "register as text/plain -> 415");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"k0rest","lat":39.5,"lon":-104,"tx_w":50,"antenna":{"type":"vertical","height_m":2}})");
		const int sid = int(r.json["id"].number_or(-1));
		const std::string stok = r.json["token"].string_or("");
		check(r.status == 201 && sid > 0 && stok.size() == 32 && r.json["ws_url"].string_or("").find("/ws/stations/" + std::to_string(sid) + "?token=") == 0 &&
		      r.head.find("Location: /api/stations/") != std::string::npos && r.json["call"].string_or("") == "K0REST",
		      "register -> 201 with id %d, a 128-bit token, ws_url, Location; call upper-cased", sid);
		check(r.json["block"].number_or(0) == 192 && r.json["rate"].number_or(0) == 9600 && r.json["centre_khz"].number_or(0) == 14300, "the answer has block, rate and centre");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0REST","lat":1,"lon":2})");
		check(r.status == 409, "the same call again -> 409");
		r = http(srv.web, "GET", "/api/stations");
		check(r.status == 200 && r.json["stations"].size() == 1 && r.json["stations"].at(0)["connected"].bool_or(true) == false, "GET /api/stations lists it, not connected yet");
		const std::string tokh = "X-Atmos-Station-Token: " + stok + "\r\n";
		r = http(srv.web, "PATCH", "/api/stations/" + std::to_string(sid), R"({"tx_w":5})");
		check(r.status == 401, "PATCH without the station token -> 401");
		r = http(srv.web, "PATCH", "/api/stations/" + std::to_string(sid), R"({"tx_w":5})", "application/json", "X-Atmos-Station-Token: " + std::string(32, '0') + "\r\n");
		check(r.status == 401, "PATCH with a wrong token -> 401");
		r = http(srv.web, "PATCH", "/api/stations/" + std::to_string(sid), R"({"call":"K0NEW"})", "application/json", tokh);
		check(r.status == 400, "PATCH call -> 400 (fixed for the life of a registration)");
		r = http(srv.web, "PATCH", "/api/stations/" + std::to_string(sid), R"({"tx_w":-1})", "application/json", tokh);
		check(r.status == 400, "PATCH tx_w -1 -> 400");
		r = http(srv.web, "PATCH", "/api/stations/" + std::to_string(sid), R"({"tx_w":5,"noise":"quiet","lat":40,"lon":-105})", "application/json", tokh);
		check(r.status == 200 && r.json["tx_w"].number_or(0) == 5 && r.json["noise"].string_or("") == "quiet", "PATCH tx_w/noise/position with the token -> 200");
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		r = http(srv.web, "GET", "/api/state");
		{
			bool ok = false;
			for (size_t i = 0; i < r.json["stations"].size(); i++) {
				const Json &e = r.json["stations"].at(i);
				if (e["call"].string_or("") == "K0REST") ok = e["tx_w"].number_or(0) == 5 && e["noise"].string_or("") == "quiet" && e["lat"].number_or(0) == 40;
			}
			check(ok, "the mixer applied the PATCH (state shows 5 W, quiet, 40 N)");
		}
		r = http(srv.web, "GET", "/api/stations/999");
		check(r.status == 404, "GET an unknown station -> 404");

		// ---- the audio WebSocket handshake
		{
			RawWs w;
			w.open(srv.web, "/ws/stations/" + std::to_string(sid));
			check(w.status == 401, "WebSocket without the token -> 401 (%d)", w.status);
		}
		{
			RawWs w;
			w.open(srv.web, "/ws/stations/" + std::to_string(sid) + "?token=" + stok, 0, "8");
			check(w.status == 426, "WebSocket version 8 -> 426 (%d)", w.status);
		}
		r = http(srv.web, "GET", "/ws/stations/" + std::to_string(sid) + "?token=" + stok);
		check(r.status == 400, "a plain GET on the WebSocket path -> 400");
		{
			RawWs w;
			const bool up = w.open(srv.web, "/ws/stations/" + std::to_string(sid) + "?token=" + stok);
			check(up, "the WebSocket opens with the token (101, RFC 6455 accept key)");
			std::string f;   // an UNMASKED client frame: a protocol error
			atmos::ws::encode(f, atmos::ws::Binary, std::string(20, '\0'));
			w.send_raw(f);
			check(w.wait_close() == 1002, "an unmasked client frame -> Close 1002");
		}
		{
			RawWs w;
			w.open(srv.web, "/ws/stations/" + std::to_string(sid) + "?token=" + stok);
			std::string f; atmos::ws::encode(f, atmos::ws::Text, std::string("\xff\xfe"), 0x12345678u);
			w.send_raw(f);
			check(w.wait_close() == 1007, "invalid UTF-8 in a text frame -> Close 1007");
		}
		{
			RawWs w;
			w.open(srv.web, "/ws/stations/" + std::to_string(sid) + "?token=" + stok);
			std::string f = "\x82\xff"; f += std::string("\x00\x00\x00\x00\x40\x00\x00\x00", 8); f += "abcd";   // claims 1 GiB
			w.send_raw(f);
			check(w.wait_close() == 1009, "a frame claiming 1 GiB -> Close 1009");
		}
		{
			RawWs w;
			w.open(srv.web, "/ws/stations/" + std::to_string(sid) + "?token=" + stok);
			w.send_raw(std::string("\x83\x80\x01\x02\x03\x04", 6));   // opcode 3: reserved
			check(w.wait_close() == 1002, "a reserved opcode -> Close 1002");
		}
		{
			RawWs w;
			w.open(srv.web, "/ws/stations/" + std::to_string(sid) + "?token=" + stok);
			std::string f; atmos::ws::encode(f, atmos::ws::Binary, std::string(13, '\0'), 0x0badf00du);   // odd sample bytes
			w.send_raw(f);
			check(w.wait_close() == 1008, "a malformed audio message -> Close 1008");
		}
		r = http(srv.web, "DELETE", "/api/stations/" + std::to_string(sid), "", "application/json", tokh);
		check(r.status == 200, "DELETE with the token -> 200");
		r = http(srv.web, "GET", "/api/stations/" + std::to_string(sid));
		check(r.status == 404, "and the station is gone (404)");

		// ---- two real stations streaming, one stalled raw client
		Streamer a, b;
		std::string err;
		const bool ja = a.start(srv.port, "W0WEB", 39.74, -104.99, err);
		check(ja, "station W0WEB connects (REST + WebSocket)%s%s", ja ? "" : ": ", err.c_str());
		const bool jb = b.start(srv.port, "K0WEB", 39.1, -94.6, err);
		check(jb, "station K0WEB connects%s%s", jb ? "" : ": ", err.c_str());
		r = http(srv.web, "POST", "/api/stations", R"({"call":"N0STALL","lat":45,"lon":-100})");
		RawWs stall;
		const bool so = stall.open(srv.web, r.json["ws_url"].string_or("/"), 2048);
		check(so, "a third client opens its audio socket and then never reads");
		{
			const long fa = a.flow(2000);
			check(fa >= 90, "W0WEB still gets every block while the third client is stalled (%ld blocks in 2 s)", fa);
			r = http(srv.web, "GET", "/api/state");
			check(r.json["stats"]["late_ticks"].number_or(-1) == 0, "the mixer never fell behind (late ticks %g)", r.json["stats"]["late_ticks"].number_or(-1));
		}

		// ---- settings
		r = http(srv.web, "POST", "/api/settings",
		         R"({"sfi":150,"kp":4.33,"ssn":88,"foF2":9.5,"hmF2":300,"sporadic_e":true,"es_seed":7,"utc":"2026-06-21 12:00","compress":60})");
		check(r.status == 200 && r.json.is_obj(), "POST /api/settings accepted (%d %s)", r.status, r.json["error"].string_or("").c_str());
		std::this_thread::sleep_for(std::chrono::milliseconds(400));
		r = http(srv.web, "GET", "/api/state");
		check(r.json["wx"]["sfi"]["value"].number_or(0) == 150 && r.json["wx"]["kp"]["value"].number_or(0) == 4.33 && r.json["wx"]["r12"]["value"].number_or(0) == 88,
		      "SFI 150, Kp 4.33, R12 88 reflected");
		check(r.json["iono"]["foF2"]["override"].number_or(0) == 9.5 && r.json["iono"]["hmF2"]["value"].number_or(0) == 300, "foF2 9.5 MHz and hmF2 300 km overrides in use");
		check(r.json["sporadic_e"]["random"].bool_or(false) && r.json["sporadic_e"]["seed"].number_or(0) == 7, "sporadic E on, seed 7");
		check(r.json["clock"]["sim_utc"].string_or("").compare(0, 13, "2026-06-21T12") == 0 && r.json["clock"]["compress"].number_or(0) == 60, "clock jumped, x60");
		r = http(srv.web, "POST", "/api/settings", R"({"foF2":null})");
		check(r.status == 200 && r.json["iono"]["foF2"]["override"].is_null(), "null clears the foF2 override");
		r = http(srv.web, "POST", "/api/settings", R"({"kp":11})");
		check(r.status == 400 && r.json["error"].string_or("").find("kp") != std::string::npos, "kp 11 -> 400");
		r = http(srv.web, "POST", "/api/settings", R"({"centre_khz":7100})");
		check(r.status == 409, "centre_khz in settings -> 409 (use /api/frequency)");
		r = http(srv.web, "GET", "/api/settings");
		check(r.status == 405 && r.head.find("Allow: POST") != std::string::npos, "GET /api/settings -> 405 with Allow");
		r = http(srv.web, "GET", "/nope");
		check(r.status == 404, "unknown path -> 404");

		// ---- hostile HTTP
		const int idle = dial(srv.web);
		std::string g = raw(srv.web, "GARBAGE\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 400") == 0, "garbage request line -> 400");
		g = raw(srv.web, std::string(20000, 'A'));
		check(g.compare(0, 12, "HTTP/1.1 431") == 0, "20 kB without a header end -> 431");
		g = raw(srv.web, "POST /api/settings HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 99999999\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 413") == 0, "huge Content-Length -> 413");
		g = raw(srv.web, "POST /api/settings HTTP/1.1\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 501") == 0, "Transfer-Encoding -> 501");
		g = raw(srv.web, "PATCH /api/stations/1 HTTP/1.1\r\nContent-Type: application/json\r\n\r\n{}");
		check(g.compare(0, 12, "HTTP/1.1 411") == 0, "PATCH without Content-Length -> 411");
		g = raw(srv.web, std::string("GET / HTTP/1.1\r\nConnection: close\r\nX: \0\x01\x02\r\n\r\n", 45) + "\xff\xfe");
		check(g.compare(0, 9, "HTTP/1.1 ") == 0, "binary junk in a header gets an answer");
		{
			const int fd = dial(srv.web);
			const std::string part = "POST /api/settings HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 50\r\n\r\n{\"sfi\":";
			(void)!::send(fd, part.data(), part.size(), MSG_NOSIGNAL);
			::close(fd);
		}
		g = raw(srv.web, "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\nGET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
		size_t n200 = 0;
		for (size_t p = g.find("HTTP/1.1 200"); p != std::string::npos; p = g.find("HTTP/1.1 200", p + 1)) n200++;
		check(n200 == 2, "two pipelined requests on one connection get two answers (%zu)", n200);
		r = http(srv.web, "GET", "/api/state");
		check(r.status == 200 && srv.alive(), "after all that the server still answers, with a connection held idle");
		if (idle >= 0) ::close(idle);
		check(a.flow(500) >= 15, "and audio kept flowing");

		// ---- frequency change: clients reconnect by themselves and keep their registration
		const int id_a = a.cl.id();
		r = http(srv.web, "POST", "/api/frequency", R"({"khz":7185})");
		check(r.status == 409 && r.json["confirm_required"].bool_or(false) && r.json["stations"].number_or(0) >= 2, "frequency without confirm -> 409 naming %g stations", r.json["stations"].number_or(0));
		r = http(srv.web, "POST", "/api/frequency", R"({"khz":7185,"confirm":true})");
		check(r.status == 200 && r.json["centre_khz"].number_or(0) == 7185 && r.json["changed"].bool_or(false), "frequency 7185 kHz with confirm -> 200");
		const bool ra = a.wait_reconnects(1, 5000), rb = b.wait_reconnects(1, 5000);
		check(ra && rb, "both stations reconnected by themselves (%ld, %ld reconnects)", a.cl.reconnects(), b.cl.reconnects());
		check(a.cl.centre_khz() == 7185 && a.cl.id() == id_a, "the client sees 7185 kHz and kept its id (%d)", a.cl.id());
		{
			std::lock_guard<std::mutex> lk(a.ev_mu);
			bool said = false;
			for (auto &e : a.events) said = said || e.find("frequency changed to 7185.0 kHz") != std::string::npos;
			check(said, "the application was told why (\"frequency changed to 7185.0 kHz\")");
		}
		check(a.flow(500) >= 15, "audio flows again on the new frequency");
		r = http(srv.web, "POST", "/api/restart", R"({"confirm":true})");
		check(r.status == 429 && r.head.find("Retry-After") != std::string::npos, "a restart within 3 s -> 429 with Retry-After");
		std::this_thread::sleep_for(std::chrono::milliseconds(3100));
		r = http(srv.web, "POST", "/api/restart", R"({"confirm":true})");
		check(r.status == 200, "band restart with confirm -> 200");
		const bool ra2 = a.wait_reconnects(2, 6000);
		check(ra2 && a.cl.centre_khz() == 7185, "after a band restart the client registered again and reconnected (id %d -> %d)", id_a, a.cl.id());
		check(a.flow(500) >= 15, "audio flows after the restart");

		// ---- persistence: the frequency and settings went to --state
		std::string sf;
		{ FILE *f = std::fopen(state_file.c_str(), "r"); char buf[8192]; size_t n = f ? std::fread(buf, 1, sizeof buf, f) : 0; if (f) std::fclose(f); sf.assign(buf, n); }
		Json sj; try { sj = Json::parse(sf); } catch (...) {}
		check(sj["frequency"]["centre_khz"].number_or(0) == 7185 && sj["propagation"]["sfi"].number_or(0) == 150, "--state holds 7185 kHz and SFI 150");

		// ---- the server killed and started again on the same port: the client registers again
		const int port = srv.port;
		srv.stop();
		std::this_thread::sleep_for(std::chrono::milliseconds(700));
		Server srv2;
		const bool up2 = srv2.start({"--khz", "14300", "--state", state_file}, cache, port);
		check(up2, "the server starts again on port %d", port);
		const bool ra3 = a.wait_reconnects(3, 15000);
		check(ra3, "the client noticed, registered again and reconnected (%ld reconnects)", a.cl.reconnects());
		check(a.cl.centre_khz() == 7185, "the restarted server restored 7185 kHz from --state over --khz 14300 (client sees %.1f)", a.cl.centre_khz());
		r = http(srv2.web, "GET", "/api/state");
		check(r.json["wx"]["sfi"]["value"].number_or(0) == 150 && r.json["clock"]["compress"].number_or(0) == 60, "SFI 150 and the x60 clock came back too");
		check(a.flow(500) >= 15, "audio flows on the restarted server");
		a.stop(); b.stop();
		srv2.stop();
	}

	std::printf("web_test run 2: --web-token\n");
	{
		Server srv;
		if (!srv.start({"--utc", "2026-12-06 18:00", "--web-token", "s3cret"}, cache)) { check(false, "server starts with a token"); return 1; }
		Resp r = http(srv.web, "GET", "/api/state");
		check(r.status == 200 && r.json["auth_required"].bool_or(false), "reads stay open; auth_required true");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})");
		check(r.status == 401 && r.head.find("WWW-Authenticate: Bearer") != std::string::npos, "POST without a token -> 401 with WWW-Authenticate: Bearer");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})", "application/json", "Authorization: Bearer wrong\r\n");
		check(r.status == 401, "wrong token -> 401");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})", "application/json", "Authorization: Bearer s3cret0\r\n");
		check(r.status == 401, "token with an extra character -> 401");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})", "application/json", "Authorization: Bearer s3cret\r\n");
		check(r.status == 200 && r.json["wx"]["sfi"]["value"].number_or(0) == 200, "right token -> 200, SFI 200");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0OPEN","lat":1,"lon":2})");
		check(r.status == 201, "registering a station stays open");
		srv.stop();
	}

	std::printf("web_test run 3: --web-user/--web-password (from the environment) and a token\n");
	{
		Server srv;
		if (!srv.start({"--web-token", "tok3n"}, cache, 0, {{"ATMOS_WEB_USER", "admin"}, {"ATMOS_WEB_PASSWORD", "pa:ss w0rd"}})) { check(false, "server starts with a login"); return 1; }
		Resp r = http(srv.web, "GET", "/");
		check(r.status == 401 && r.head.find("WWW-Authenticate: Basic realm=\"atmos\"") != std::string::npos, "GET / without a login -> 401 with a Basic challenge");
		r = http(srv.web, "GET", "/api/state");
		check(r.status == 401, "GET /api/state without a login -> 401");
		r = http(srv.web, "GET", "/api/state", "", "", basic("admin", "pa:ss w0rd"));
		check(r.status == 200 && r.json["auth"]["login"].bool_or(false) && r.json["auth"]["reads_need_login"].bool_or(false), "with the login -> 200 (a password with ':' and a space)");
		r = http(srv.web, "GET", "/", "", "", basic("admin", "pa:ss w0rd"));
		check(r.status == 200, "the page with the login -> 200");
		r = http(srv.web, "GET", "/api/state", "", "", basic("admin", "wrong"));
		check(r.status == 401, "wrong password -> 401");
		r = http(srv.web, "GET", "/api/state", "", "", basic("Admin", "pa:ss w0rd"));
		check(r.status == 401, "user name is case-sensitive -> 401");
		r = http(srv.web, "GET", "/api/state", "", "", "Authorization: Basic !!!notbase64\r\n");
		check(r.status == 401, "Basic with invalid base64 -> 401");
		r = http(srv.web, "GET", "/api/state", "", "", "Authorization: Basic " + atmos::ws::base64("nocolon") + "\r\n");
		check(r.status == 401, "Basic without a colon -> 401");
		r = http(srv.web, "GET", "/api/state", "", "", "Authorization: Basic\r\n");
		check(r.status == 401, "an empty Basic -> 401");
		std::string g = raw(srv.web, "GET /api/state HTTP/1.1\r\nAuthorization: Basic " + atmos::ws::base64("admin:pa:ss w0rd") + "\rX-Evil: 1\r\nConnection: close\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 200") != 0 && srv.alive(), "a bare CR spliced into the header does not authenticate (%.12s)", g.c_str());
		r = http(srv.web, "GET", "/api/state", "", "", "Authorization: Bearer tok3n\r\n");
		check(r.status == 200, "the token also authorises reads");
		r = http(srv.web, "POST", "/api/settings", R"({"kp":5})", "application/json", "X-Atmos-UI: 1\r\n");
		check(r.status == 401 && r.head.find("WWW-Authenticate: Basic") == std::string::npos, "the page's own requests get 401 without a Basic challenge (no browser prompt)");
		r = http(srv.web, "POST", "/api/settings", R"({"kp":5})", "application/json", basic("admin", "pa:ss w0rd"));
		check(r.status == 200 && r.json["wx"]["kp"]["value"].number_or(0) == 5, "a change with the login -> 200");
		r = http(srv.web, "POST", "/api/settings", R"({"kp":6})", "application/json", "Authorization: Bearer tok3n\r\n");
		check(r.status == 200, "a change with the token -> 200");
		r = http(srv.web, "GET", "/healthz");
		check(r.status == 200, "/healthz stays open");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0LOGIN","lat":1,"lon":2})");
		const std::string t3 = r.json["token"].string_or(""), id3 = std::to_string(int(r.json["id"].number_or(0)));
		check(r.status == 201, "registering a station stays open");
		r = http(srv.web, "GET", "/api/stations/" + id3, "", "", "X-Atmos-Station-Token: " + t3 + "\r\n");
		check(r.status == 200, "a station reads itself with its own token");
		r = http(srv.web, "GET", "/api/stations/" + id3);
		check(r.status == 401, "but not anonymously when reads need the login");
		srv.stop();
	}

	std::printf("web_test run 4: --web-public-reads, --station-password\n");
	{
		Server srv;
		if (!srv.start({"--web-user", "admin", "--web-password", "pw", "--web-public-reads", "--station-password", "letmein"}, cache)) { check(false, "server starts"); return 1; }
		Resp r = http(srv.web, "GET", "/api/state");
		check(r.status == 200 && r.json["auth"]["reads_need_login"].bool_or(true) == false, "--web-public-reads: reads open");
		r = http(srv.web, "GET", "/");
		check(r.status == 200, "and the page");
		r = http(srv.web, "POST", "/api/settings", R"({"kp":3})");
		check(r.status == 401 && r.head.find("WWW-Authenticate: Basic") != std::string::npos, "changes still need the login (401 + Basic challenge)");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0PW","lat":1,"lon":2})");
		check(r.status == 401, "register without the station password -> 401");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0PW","lat":1,"lon":2})", "application/json", "X-Atmos-Station-Password: nope\r\n");
		check(r.status == 401, "wrong station password -> 401");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0PW","lat":1,"lon":2})", "application/json", "X-Atmos-Station-Password: letmein\r\n");
		check(r.status == 201, "right station password -> 201");
		srv.stop();
	}
	std::printf("web_test run 5: --tx-password, public positions, input limits, per-address limits, throttling\n");
	{
		Server srv;
		if (!srv.start({"--web-user", "admin", "--web-password", "pw", "--web-public-reads", "--tx-password", "talk"}, cache)) { check(false, "server starts"); return 1; }
		const std::string adm = basic("admin", "pw");
		Resp r = http(srv.web, "POST", "/api/stations", R"({"call":"K0RX","lat":39.3912,"lon":-104.7516})");
		check(r.status == 201 && r.json["tx_allowed"].bool_or(true) == false && r.json["station"]["tx_allowed"].bool_or(true) == false,
		      "no TX password: registered receive-only (tx_allowed false)");
		check(r.json["station"]["lat"].number_or(0) == 39.3912, "a station's own registration answer has its exact position");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0BAD","lat":1,"lon":2})", "application/json", "X-Atmos-TX-Password: nope\r\n");
		check(r.status == 401, "wrong TX password -> 401");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0TX","lat":39.7392,"lon":-104.9903})", "application/json", "X-Atmos-TX-Password: talk\r\n");
		check(r.status == 201 && r.json["tx_allowed"].bool_or(false), "right TX password: may transmit");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0ADM","lat":40,"lon":-105})", "application/json", adm);
		check(r.status == 201 && r.json["tx_allowed"].bool_or(false), "the admin login also allows transmitting");
		r = http(srv.web, "GET", "/api/stations");
		bool rounded = false, exact_hidden = true;
		for (auto &st : r.json["stations"].arr) if (st["call"].string_or("") == "K0RX") {
			rounded = st["lat"].number_or(0) == 39.4 && st["lon"].number_or(0) == -104.8;
		}
		for (auto &st : r.json["stations"].arr) exact_hidden = exact_hidden && st["lat"].number_or(0) * 10 == std::round(st["lat"].number_or(0) * 10);
		check(rounded && exact_hidden, "anonymous list: positions rounded to 0.1 degree");
		r = http(srv.web, "GET", "/api/stations", "", "application/json", adm);
		bool exact = false;
		for (auto &st : r.json["stations"].arr) if (st["call"].string_or("") == "K0RX") exact = st["lat"].number_or(0) == 39.3912;
		check(exact, "admin list: exact positions");
		r = http(srv.web, "GET", "/api/state");
		check(r.json["positions"].string_or("").compare(0, 6, "public") == 0 && r.json["auth"]["tx_password"].bool_or(false), "state says positions are public and TX needs a password");
		// input limits (a huge azimuth used to hang the mixer)
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0AZ","lat":41,"lon":-95,"antenna":{"type":"yagi","azimuth_deg":1e300}})");
		check(r.status == 400, "yagi azimuth 1e300 -> 400");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0AZ","lat":41,"lon":-95,"antenna":{"type":"yagi","gain_dbi":1e6}})");
		check(r.status == 400, "gain 1e6 dBi -> 400");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0AZ","lat":NaN,"lon":-95})");
		check(r.status == 400, "NaN is not JSON -> 400");
		r = http(srv.web, "POST", "/api/stations", R"({"call":"K0AZ","lat":1e400,"lon":-95})");
		check(r.status == 400, "1e400 (overflows to infinity) -> 400");
		const long t0 = long(http(srv.web, "GET", "/api/state").json["stats"]["tick"].number_or(0));
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		check(long(http(srv.web, "GET", "/api/state").json["stats"]["tick"].number_or(0)) > t0, "the mixer is still running");
		// per address: K0RX, K0TX, K0ADM(admin, exempt from counting? it counts as registered) -> fill to 4
		int got = 0;
		for (int n = 0; n < 6; n++) {
			r = http(srv.web, "POST", "/api/stations", "{\"call\":\"K0L" + std::to_string(n) + "\",\"lat\":1,\"lon\":2}");
			if (r.status == 429) break;
			got++;
		}
		check(r.status == 429, "per-address limit: refused after %d more (4 per address)", got);
		// throttling
		int last = 0;
		for (int i = 0; i < 11; i++) last = http(srv.web, "POST", "/api/settings", R"({"kp":3})", "application/json", basic("admin", "guess" + std::to_string(i))).status;
		check(last == 429, "10 wrong passwords -> held off (429)");
		srv.stop();
	}
	{
		Server srv;   // open server: changes only through an address, localhost or --allowed-host
		if (!srv.start({"--allowed-host", "atmos.example"}, cache)) { check(false, "server starts"); return 1; }
		auto with_host = [&](const std::string &h) {
			const std::string req = "POST /api/settings HTTP/1.1\r\nHost: " + h + "\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
			const std::string got = raw(srv.web, req);
			return got.size() > 12 ? std::atoi(got.c_str() + 9) : 0;
		};
		check(with_host("evil.example") == 421, "open server: a change for an unknown Host -> 421 (DNS rebinding)");
		check(with_host("127.0.0.1:1") == 200 && with_host("localhost") == 200 && with_host("atmos.example") == 200, "an address, localhost or --allowed-host -> 200");
		srv.stop();
	}
	std::remove(state_file.c_str());
	::rmdir(cache);
	std::printf("web_test: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
