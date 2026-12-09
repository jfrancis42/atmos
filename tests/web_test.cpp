// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// web_test — end-to-end test of atmos-server's web page and JSON API (docs/server.md "Web page and JSON
// API"). Starts ../server/atmos-server on 127.0.0.1 with ephemeral audio and web ports and an empty
// SWPC cache directory, in manual space-weather mode (no network is touched), and checks:
//
//   * GET / serves the page; GET /api/state returns the version, the settings and the clock
//   * POST /api/settings changes space weather, an ionosphere override, sporadic E and the clock, and
//     GET /api/state shows each change; null clears an override
//   * bad settings get 400 with a message, the centre frequency 409, a non-JSON content type 415,
//     a wrong method 405, an unknown path 404
//   * malformed and hostile requests (garbage request line, oversize head, oversize body, a request cut
//     off mid-way, an idle connection holding a slot) get an error or are dropped, and the server keeps
//     serving both the web page and the audio stations
//   * a station connected over the audio protocol appears in /api/state while audio keeps flowing
//   * with --web-token, a POST without or with a wrong token gets 401 (with WWW-Authenticate), the right
//     token works, and reads stay open
//
// About 5 s (the server runs in real time).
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
	bool start(const std::vector<std::string> &extra, const std::string &cache)
	{
		int pfd[2];
		if (::pipe(pfd) != 0) return false;
		pid = ::fork();
		if (pid == 0) {
			::dup2(pfd[1], 1);
			::close(pfd[0]); ::close(pfd[1]);
			if (!std::getenv("WEB_TEST_VERBOSE")) { const int dn = ::open("/dev/null", O_WRONLY); if (dn >= 0) ::dup2(dn, 2); }
			::unsetenv("ATMOS_WEB_TOKEN");
			std::vector<std::string> args = {"../server/atmos-server", "--bind", "127.0.0.1", "--port", "0", "--threads", "1",
			                                 "--web-bind", "127.0.0.1", "--web-port", "0", "--cache", cache};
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
		if (!std::fgets(line, sizeof line, out) || std::sscanf(line, "web %63s %d", host, &web) != 2) return false;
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
	std::string req = method + " " + path + " HTTP/1.1\r\nHost: test\r\nConnection: close\r\n" + extra;
	if (method == "POST") req += "Content-Type: " + ctype + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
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

int main()
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	if (::access("../server/atmos-server", X_OK) != 0) { std::printf("web_test: ../server/atmos-server not built\n"); return 1; }
	char tmpl[] = "/tmp/atmos-web-test-XXXXXX";
	const char *cache = ::mkdtemp(tmpl);
	if (!cache) { std::perror("mkdtemp"); return 1; }

	std::printf("web_test run 1: no token\n");
	{
		Server srv;
		if (!srv.start({"--utc", "2026-12-06 18:00", "--sfi", "120", "--kp", "2", "--no-es"}, cache)) { check(false, "server starts and prints both ports"); return 1; }
		check(true, "server starts (audio port %d, web port %d)", srv.port, srv.web);

		Resp r = http(srv.web, "GET", "/");
		check(r.status == 200 && r.body.find("<!DOCTYPE html>") == 0 && r.body.find("/api/state") != std::string::npos, "GET / serves the page (%d, %zu bytes)", r.status, r.body.size());
		check(r.head.find("Content-Security-Policy") != std::string::npos && r.head.find("text/html") != std::string::npos, "the page is text/html with a CSP");
		{
			// the only absolute URLs allowed are SVG namespace names (xmlns), which load nothing
			std::string b = r.body;
			for (size_t p; (p = b.find("http://www.w3.org/2000/svg")) != std::string::npos;) b.erase(p, 26);
			check(b.find("http://") == std::string::npos && b.find("https://") == std::string::npos && b.find("//cdn") == std::string::npos,
			      "the page loads nothing from elsewhere (no absolute URLs besides the SVG namespace)");
		}

		r = http(srv.web, "GET", "/api/state");
		check(r.status == 200 && r.json.is_obj(), "GET /api/state is JSON (%d)", r.status);
		check(r.json["version"].string_or("") == ATMOS_VERSION, "state version %s", r.json["version"].string_or("?").c_str());
		check(r.json["centre_khz"].number_or(0) == 14300 && r.json["centre_khz_live"].bool_or(true) == false, "centre 14300 kHz, read-only");
		check(r.json["wx"]["source"].string_or("") == "manual" && r.json["wx"]["sfi"]["value"].number_or(0) == 120 &&
		      r.json["wx"]["sfi"]["source"].string_or("") == "manual", "space weather manual, SFI 120 (manual)");
		check(r.json["wx"]["swpc"]["available"].bool_or(true) == false, "no SWPC data (empty cache, no network)");
		check(r.json["sporadic_e"]["random"].bool_or(true) == false, "sporadic E off (--no-es)");
		check(r.json["clock"]["sim_utc"].string_or("").compare(0, 16, "2026-12-06T18:00") == 0 && r.json["clock"]["compress"].number_or(0) == 1,
		      "clock 2026-12-06 18:00Z x1 (%s)", r.json["clock"]["sim_utc"].string_or("?").c_str());
		check(r.json["auth_required"].bool_or(true) == false, "no token: auth_required false");

		// a station on the audio protocol, streaming in the background
		atmos::Client cl;
		atmos::Registration reg; reg.call = "W0WEB"; reg.lat = 39.74; reg.lon = -104.99; reg.keying = "ptt";
		std::string err;
		const bool joined = cl.connect("127.0.0.1", srv.port, reg, err);
		check(joined, "a station connects over the audio protocol%s%s", joined ? "" : ": ", err.c_str());
		std::atomic<long> blocks{0};
		std::atomic<bool> quit{false};
		std::thread audio([&] {
			std::vector<int16_t> rx, tx;
			while (joined && !quit) {
				if (!cl.recv_audio(rx)) break;
				blocks++;
				tx.assign(rx.size(), 0);
				if (!cl.send_audio(tx.data(), tx.size(), false)) break;
			}
		});

		// a change of everything the page can change
		r = http(srv.web, "POST", "/api/settings",
		         R"({"sfi":150,"kp":4.33,"ssn":88,"foF2":9.5,"hmF2":300,"sporadic_e":true,"es_seed":7,"utc":"2026-06-21 12:00","compress":60})");
		check(r.status == 200 && r.json.is_obj(), "POST /api/settings accepted (%d %s)", r.status, r.json["error"].string_or("").c_str());
		std::this_thread::sleep_for(std::chrono::milliseconds(400));
		r = http(srv.web, "GET", "/api/state");
		const Json &w = r.json["wx"], &io = r.json["iono"];
		check(w["sfi"]["value"].number_or(0) == 150 && w["kp"]["value"].number_or(0) == 4.33 && w["r12"]["value"].number_or(0) == 88 &&
		      w["r12"]["source"].string_or("") == "manual", "SFI 150, Kp 4.33, R12 88 (manual) reflected");
		check(io["foF2"]["override"].number_or(0) == 9.5 && io["foF2"]["value"].number_or(0) == 9.5 && io["muf3000"]["value"].number_or(0) == 28.5,
		      "foF2 override 9.5 MHz in use (MUF(3000) %.1f)", io["muf3000"]["value"].number_or(0));
		check(io["hmF2"]["value"].number_or(0) == 300, "hmF2 override 300 km in use");
		check(r.json["sporadic_e"]["random"].bool_or(false) && r.json["sporadic_e"]["seed"].number_or(0) == 7, "sporadic E on, seed 7");
		const std::string su = r.json["clock"]["sim_utc"].string_or("");
		check(su.compare(0, 13, "2026-06-21T12") == 0 && r.json["clock"]["compress"].number_or(0) == 60, "clock jumped to %s, x60", su.c_str());
		bool seen = false;
		for (size_t i = 0; i < r.json["stations"].size(); i++) seen = seen || r.json["stations"].at(i)["call"].string_or("") == "W0WEB";
		check(seen, "the station W0WEB is listed");

		r = http(srv.web, "POST", "/api/settings", R"({"foF2":null,"utc":"now","compress":1})");
		check(r.status == 200 && r.json["iono"]["foF2"]["override"].is_null(), "null clears the foF2 override");
		check(r.json["clock"]["live"].bool_or(false), "utc now + compress 1: the clock is live (offset %.1f s)", r.json["clock"]["offset_s"].number_or(99));

		r = http(srv.web, "POST", "/api/settings", R"({"wx_source":"swpc"})");
		check(r.status == 200 && r.json["wx"]["source"].string_or("") == "swpc" && r.json["wx"]["sfi"]["source"].string_or("") == "default",
		      "switch to SWPC with no data: SFI falls back to the default (%s)", r.json["wx"]["sfi"]["text"].string_or("?").c_str());
		r = http(srv.web, "POST", "/api/settings", R"({"wx_source":"manual"})");
		check(r.status == 200 && r.json["wx"]["source"].string_or("") == "manual" && r.json["wx"]["sfi"]["manual"].number_or(0) == r.json["wx"]["sfi"]["value"].number_or(-1),
		      "switch back to manual keeps the values in use");

		// validation and error codes
		r = http(srv.web, "POST", "/api/settings", R"({"kp":11})");
		check(r.status == 400 && r.json["error"].string_or("").find("kp") != std::string::npos, "kp 11 -> 400 (%s)", r.json["error"].string_or("").c_str());
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":333,"bogus":1})");
		check(r.status == 400 && r.json["error"].string_or("").find("bogus") != std::string::npos, "unknown key -> 400");
		r = http(srv.web, "GET", "/api/state");
		check(r.json["wx"]["sfi"]["value"].number_or(0) != 333, "a rejected request changes nothing (not even its valid keys)");
		r = http(srv.web, "POST", "/api/settings", R"({"utc":"yesterday"})");
		check(r.status == 400, "bad utc -> 400");
		r = http(srv.web, "POST", "/api/settings", R"({"centre_khz":7100})");
		check(r.status == 409, "centre_khz -> 409 (%d)", r.status);
		r = http(srv.web, "POST", "/api/settings", "{not json");
		check(r.status == 400, "body not JSON -> 400");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":130})", "text/plain");
		check(r.status == 415, "text/plain -> 415 (cross-site forms cannot send JSON without a preflight)");
		r = http(srv.web, "GET", "/api/settings");
		check(r.status == 405 && r.head.find("Allow: POST") != std::string::npos, "GET /api/settings -> 405 with Allow");
		r = http(srv.web, "GET", "/nope");
		check(r.status == 404, "unknown path -> 404");

		// malformed and hostile requests
		const int idle = dial(srv.web);   // holds a connection open, sends nothing
		std::string g = raw(srv.web, "GARBAGE\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 400") == 0, "garbage request line -> 400");
		g = raw(srv.web, std::string(20000, 'A'));
		check(g.compare(0, 12, "HTTP/1.1 431") == 0, "20 kB without a header end -> 431");
		g = raw(srv.web, "POST /api/settings HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 99999999\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 413") == 0, "huge Content-Length -> 413");
		g = raw(srv.web, "POST /api/settings HTTP/1.1\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
		check(g.compare(0, 12, "HTTP/1.1 501") == 0, "Transfer-Encoding -> 501");
		g = raw(srv.web, "POST /api/settings HTTP/1.1\r\nContent-Type: application/json\r\n\r\n{}");
		check(g.compare(0, 12, "HTTP/1.1 411") == 0, "POST without Content-Length -> 411");
		g = raw(srv.web, std::string("GET / HTTP/1.1\r\nConnection: close\r\nX: \0\x01\x02\r\n\r\n", 45) + "\xff\xfe");
		check(g.compare(0, 9, "HTTP/1.1 ") == 0, "binary junk in a header gets an answer");
		{
			const int fd = dial(srv.web);   // a request cut off mid-way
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
		const long b0 = blocks.load();
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		const long b1 = blocks.load();
		check(joined && b1 - b0 >= 15, "audio kept flowing to the station (%ld blocks in 0.5 s)", b1 - b0);
		quit = true;
		cl.close();
		audio.join();
		srv.stop();
	}

	std::printf("web_test run 2: --web-token\n");
	{
		Server srv;
		if (!srv.start({"--utc", "2026-12-06 18:00", "--web-token", "s3cret"}, cache)) { check(false, "server starts with a token"); return 1; }
		Resp r = http(srv.web, "GET", "/api/state");
		check(r.status == 200 && r.json["auth_required"].bool_or(false), "reads stay open; auth_required true");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})");
		check(r.status == 401 && r.head.find("WWW-Authenticate: Bearer") != std::string::npos, "POST without a token -> 401 with WWW-Authenticate");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})", "application/json", "Authorization: Bearer wrong\r\n");
		check(r.status == 401, "wrong token -> 401");
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})", "application/json", "Authorization: Bearer s3cret0\r\n");
		check(r.status == 401, "token with an extra character -> 401");
		r = http(srv.web, "POST", "/api/swpc/refresh", "{}");
		check(r.status == 401, "SWPC refresh without a token -> 401");
		r = http(srv.web, "GET", "/api/state");
		check(r.json["wx"]["sfi"]["value"].number_or(0) == 120, "refused changes changed nothing (SFI %.0f)", r.json["wx"]["sfi"]["value"].number_or(0));
		r = http(srv.web, "POST", "/api/settings", R"({"sfi":200})", "application/json", "Authorization: Bearer s3cret\r\n");
		check(r.status == 200 && r.json["wx"]["sfi"]["value"].number_or(0) == 200, "right token -> 200, SFI 200");
		srv.stop();
	}
	::rmdir(cache);
	std::printf("web_test: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
