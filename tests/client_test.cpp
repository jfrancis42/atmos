// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// client_test — the client library's server-address rules and probe order (atmos/net.hpp, atmos/client.hpp),
// without a real server: parse_server() for every address form, $ATMOS_BARE_PORTS, the transport warnings,
// and probe_server() against small fake servers on 127.0.0.1 (a plain-HTTP atmos look-alike, a port that
// accepts and says nothing, a port that answers HTTP but is not atmos, and a closed port).
// TLS itself (certificates, wss) is tested against nginx in front of a real atmos-server: see docs/api.md.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include "atmos/client.hpp"

static int g_fail = 0, g_pass = 0;
static void check(bool ok, const std::string &what)
{
	std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
	(ok ? g_pass : g_fail)++;
}
static std::string list(const std::vector<atmos::Endpoint> &v)
{
	std::string s;
	for (auto &e : v) s += (s.empty() ? "" : " ") + e.url();
	return s;
}
static void expect(const std::string &in, const std::string &want)
{
	std::vector<atmos::Endpoint> v; std::string err;
	const bool ok = atmos::parse_server(in, v, err);
	const std::string got = ok ? list(v) : "ERROR";
	check(got == want, "'" + in + "' -> " + got + (got == want ? "" : "   (want " + want + ")"));
}

// A fake server on 127.0.0.1: mode 0 = atmos over plain HTTP, 1 = accept and say nothing, 2 = HTTP but not atmos
struct Fake {
	int fd = -1, port = 0, mode = 0;
	std::atomic<bool> stop{false};
	std::thread t;
	explicit Fake(int m) : mode(m)
	{
		fd = ::socket(AF_INET, SOCK_STREAM, 0);
		int one = 1; ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a);
		socklen_t l = sizeof a; ::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &l);
		port = ntohs(a.sin_port);
		::listen(fd, 16);
		t = std::thread([this] { run(); });
	}
	void run()
	{
		std::vector<int> held;
		std::vector<std::thread> workers;   // one per connection, like the real server
		while (!stop) {
			if (atmos::sock::wait(fd, 0.05) != 1) continue;
			const int c = ::accept(fd, nullptr, nullptr);
			if (c < 0) continue;
			if (mode == 1) { held.push_back(c); continue; }
			workers.emplace_back([this, c] { serve(c); });
		}
		for (auto &w : workers) w.join();
		for (int c : held) ::close(c);
	}
	void serve(int c)
	{
		std::string in; char b[4096];
		atmos::sock::set_rcvtimeo(c, 2);
		while (in.find("\r\n\r\n") == std::string::npos) { const ssize_t n = ::recv(c, b, sizeof b, 0); if (n <= 0) break; in.append(b, size_t(n)); }
		std::string body = mode == 0 ? R"({"server": "atmos-server 2.0.0", "version": "2.0.0"})" : "<html>hello</html>";
		std::string r = std::string("HTTP/1.1 ") + (in.compare(0, 4, "GET ") == 0 ? "200 OK" : "400 Bad Request") + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
		(void)!::send(c, r.data(), r.size(), MSG_NOSIGNAL);
		::close(c);
	}
	~Fake() { stop = true; t.join(); ::close(fd); }
};
static int closed_port()
{
	const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a);
	socklen_t l = sizeof a; ::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &l);
	::close(fd);   // nothing listens there now
	return ntohs(a.sin_port);
}

int main()
{
	::unsetenv("ATMOS_BARE_PORTS");
	std::printf("parse_server: the order endpoints are tried in\n");
	expect("atmos.example.org", "https://atmos.example.org http://atmos.example.org http://atmos.example.org:8080");
	expect("atmos.example.org:8080", "https://atmos.example.org:8080 http://atmos.example.org:8080");
	expect("https://atmos.example.org", "https://atmos.example.org");
	expect("https://atmos.example.org:8443/ws", "https://atmos.example.org:8443");
	expect("wss://atmos.example.org", "https://atmos.example.org");
	expect("http://atmos.example.org", "http://atmos.example.org");
	expect("http://atmos.example.org:8080", "http://atmos.example.org:8080");
	expect("ws://127.0.0.1:8080/ws", "http://127.0.0.1:8080");
	expect("[::1]:8080", "https://[::1]:8080 http://[::1]:8080");
	expect("[::1]", "https://[::1] http://[::1] http://[::1]:8080");
	expect("::1", "https://[::1] http://[::1] http://[::1]:8080");
	expect("10.1.17.75", "https://10.1.17.75 http://10.1.17.75 http://10.1.17.75:8080");
	expect("ftp://x", "ERROR");
	expect("host:0", "ERROR");
	expect("host:99999", "ERROR");
	expect("host:80x", "ERROR");
	expect("", "ERROR");
	::setenv("ATMOS_BARE_PORTS", "https:8443,http:8081,http:8082", 1);
	expect("atmos.example.org", "https://atmos.example.org:8443 http://atmos.example.org:8081 http://atmos.example.org:8082");
	expect("atmos.example.org:9000", "https://atmos.example.org:9000 http://atmos.example.org:9000");
	::setenv("ATMOS_BARE_PORTS", "nonsense", 1);
	expect("h", "https://h http://h http://h:8080");
	::unsetenv("ATMOS_BARE_PORTS");

	std::printf("warnings\n");
	atmos::TlsOptions t;
	atmos::Endpoint pub{false, "atmos.example.org", 80}, lo{false, "127.0.0.1", 8080}, sec{true, "atmos.example.org", 443};
	check(atmos::transport_warning(pub, t, "").find("unencrypted") != std::string::npos, "plain http to another machine warns");
	check(atmos::transport_warning(pub, t, "x: refused").find("https failed (x: refused)") != std::string::npos, "the fallback warning says why https failed");
	check(atmos::transport_warning(lo, t, "x").empty(), "plain http on the loopback interface does not warn");
	check(atmos::transport_warning(sec, t, "").empty(), "verified https does not warn");
	t.insecure = true;
	check(atmos::transport_warning(sec, t, "").find("--insecure") != std::string::npos, "--insecure warns");

	std::printf("probe_server against fake servers on 127.0.0.1\n");
	atmos::TlsOptions tls;
	{
		Fake atmosd(0);
		std::vector<atmos::Endpoint> v; std::string err;
		atmos::parse_server("127.0.0.1:" + std::to_string(atmosd.port), v, err);
		const auto t0 = std::chrono::steady_clock::now();
		auto pr = atmos::probe_server(v, tls, 5);
		const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		check(pr.ok && !pr.endpoint.tls, "host:port on a plain-HTTP atmos server: https is tried, http wins (" + pr.endpoint.url() + ", " + std::to_string(dt).substr(0, 4) + " s)");
		check(dt < 2.0, "... without waiting for the HTTP server's request timeout");
		check(!pr.tls_failed.empty(), "... and says why https failed: " + pr.tls_failed);
	}
	{
		Fake silent(1), notatmos(2), atmosd(0);
		const int closed = closed_port();
		std::string ports = "https:" + std::to_string(closed) + ",http:" + std::to_string(notatmos.port) + ",http:" + std::to_string(atmosd.port);
		::setenv("ATMOS_BARE_PORTS", ports.c_str(), 1);
		std::vector<atmos::Endpoint> v; std::string err;
		atmos::parse_server("127.0.0.1", v, err);
		auto pr = atmos::probe_server(v, tls, 5);
		check(pr.ok && pr.endpoint.port == atmosd.port, "bare host: closed https port, then a web server that is not atmos, then atmos -> " + pr.endpoint.url());
		check(pr.tls_failed.find("cannot connect") != std::string::npos, "... the https failure is reported: " + pr.tls_failed);
		ports = "https:" + std::to_string(silent.port) + ",http:" + std::to_string(atmosd.port);
		::setenv("ATMOS_BARE_PORTS", ports.c_str(), 1);
		atmos::parse_server("127.0.0.1", v, err);
		const auto t0 = std::chrono::steady_clock::now();
		pr = atmos::probe_server(v, tls, 2);
		const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		check(pr.ok && pr.endpoint.port == atmosd.port, "bare host: an https port that never answers the TLS hello is given up after the timeout -> " + pr.endpoint.url() +
		                                                    " (" + std::to_string(dt).substr(0, 4) + " s)");
		::unsetenv("ATMOS_BARE_PORTS");
		atmos::parse_server("127.0.0.1:" + std::to_string(closed), v, err);
		pr = atmos::probe_server(v, tls, 2);
		check(!pr.ok && !pr.hard && pr.err.find("no atmos server found") == 0, "nothing listening: not found, not a hard error: " + pr.err);
		atmos::parse_server("https://127.0.0.1:" + std::to_string(notatmos.port), v, err);
		pr = atmos::probe_server(v, tls, 2);
		check(!pr.ok && !pr.hard, "https:// to a plain-HTTP port: refused (no fallback when the scheme is given): " + pr.err);
	}
	std::printf("client_test: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
