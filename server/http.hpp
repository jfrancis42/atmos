// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// http.hpp — a small HTTP/1.1 server for atmos-server's web page and JSON API. No dependencies beyond
// POSIX sockets. One thread runs serve(): a poll() loop over the listening socket and its connections,
// all non-blocking, so a slow or hostile client can never stall it (or anything else in the process).
//
// A handler may answer 101 with an upgrade() callback (the WebSocket handshake): once the 101 is written the
// socket is handed over and this server forgets it.
//
// What it does: GET / HEAD / POST / PATCH / DELETE (anything else is handed to the handler, which answers 405), bodies by
// Content-Length only, keep-alive and pipelining (one response at a time per connection). What it bounds:
// the request head (16 KiB, 100 header lines), the body (64 KiB), the connection count (64; more get 503), the time a
// request may take to arrive (10 s; then 408 and close) and an idle keep-alive connection (30 s). What it
// refuses: Transfer-Encoding (501), POST without Content-Length (411), malformed request lines and header
// lines (400). A handler exception becomes a 500. Responses always carry Content-Length and
// Cache-Control: no-store.
#pragma once
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace atmos {
namespace http {

struct Request {
	std::string method, target, path, query, version;   // path without the query string
	std::vector<std::pair<std::string, std::string>> headers;   // names lower-cased, values trimmed
	std::string body;
	std::string peer;     // the client: the TCP peer, or the last X-Forwarded-For hop when the peer is a trusted proxy
	std::string via;      // the trusted proxy it came through, else empty
	const std::string &header(const std::string &lower_name) const
	{
		static const std::string empty;
		for (auto &h : headers) if (h.first == lower_name) return h.second;
		return empty;
	}
};

struct Response {
	int status = 200;
	std::string content_type = "application/json";
	std::string body;
	std::vector<std::pair<std::string, std::string>> headers;   // extra headers
	// status 101 only: once the response is written, the connection leaves this server. upgrade() gets the
	// socket (non-blocking; it now owns it), any bytes that arrived after the request, and the peer address.
	std::function<void(int fd, const std::string &leftover, const std::string &peer)> upgrade;
};

using Handler = std::function<Response(const Request &)>;
using Log = std::function<void(const std::string &)>;

struct Options {
	size_t max_head = 16384;          // request line + headers
	size_t max_body = 65536;
	size_t max_conns = 64;
	size_t max_conns_per_peer = 8;    // one address cannot take every slot (trusted proxies are exempt)
	std::vector<std::string> trusted_proxies;   // their X-Forwarded-For is believed; no per-peer limit
	double request_timeout_s = 10;    // from the first byte of a request to its last
	double idle_timeout_s = 30;       // keep-alive connection with nothing pending
	double write_timeout_s = 10;      // a response that cannot be delivered in this long is abandoned
};

inline const char *reason(int s)
{
	switch (s) {
		case 101: return "Switching Protocols"; case 426: return "Upgrade Required";
		case 200: return "OK"; case 202: return "Accepted"; case 204: return "No Content";
		case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
		case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 408: return "Request Timeout";
		case 409: return "Conflict"; case 411: return "Length Required"; case 413: return "Payload Too Large";
		case 415: return "Unsupported Media Type"; case 422: return "Unprocessable Entity"; case 429: return "Too Many Requests";
		case 431: return "Request Header Fields Too Large"; case 500: return "Internal Server Error";
		case 501: return "Not Implemented"; case 503: return "Service Unavailable"; case 505: return "HTTP Version Not Supported";
		default: return "Status";
	}
}

// "::ffff:10.1.2.3" (an IPv4 peer on a dual-stack socket) and "10.1.2.3" are the same address
inline std::string norm_addr(const std::string &a) { return a.compare(0, 7, "::ffff:") == 0 && a.find('.') != std::string::npos ? a.substr(7) : a; }
inline bool trusted(const Options &o, const std::string &peer)
{
	const std::string p = norm_addr(peer);
	for (auto &t : o.trusted_proxies) if (norm_addr(t) == p) return true;
	return false;
}

inline std::string lower(std::string s) { for (char &c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
inline std::string trim(const std::string &s)
{
	size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
	return s.substr(a, b - a);
}

// Open a listening TCP socket. Returns the fd (and the bound port in *port_out), or -1 with err set.
inline int listen_tcp(const std::string &bind, int port, int *port_out, std::string &err)
{
	addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST;
	addrinfo *res = nullptr;
	if (::getaddrinfo(bind.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) { err = "bad address " + bind; return -1; }
	const int fd = ::socket(res->ai_family, SOCK_STREAM, 0);
	if (fd < 0) { err = std::strerror(errno); ::freeaddrinfo(res); return -1; }
	int one = 1; ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (::bind(fd, res->ai_addr, res->ai_addrlen) != 0 || ::listen(fd, 32) != 0) {
		err = std::strerror(errno); ::close(fd); ::freeaddrinfo(res); return -1;
	}
	::freeaddrinfo(res);
	::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
	sockaddr_storage ss{}; socklen_t sl = sizeof ss;
	::getsockname(fd, reinterpret_cast<sockaddr *>(&ss), &sl);
	if (port_out) *port_out = ss.ss_family == AF_INET ? ntohs(reinterpret_cast<sockaddr_in *>(&ss)->sin_port)
	                                                  : ntohs(reinterpret_cast<sockaddr_in6 *>(&ss)->sin6_port);
	return fd;
}

namespace detail {

inline double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct Conn {
	int fd = -1;
	std::string peer;
	std::string in;              // received, not yet consumed
	std::string out;             // response being written
	size_t out_off = 0;
	bool close_after = false;    // close once `out` is written
	double t_req = -1;           // when the first byte of the pending request arrived (-1 = none pending)
	double t_active = 0;         // last read or write
	double t_write = 0;          // when the current response was queued
	std::function<void(int, const std::string &, const std::string &)> upgrade;   // hand over after the 101
	bool linger = false;         // an error answer: after it, shut down our side and drain the input briefly,
	bool draining = false;       //   so unread request bytes do not turn the close into a reset that loses it
	double t_drain = 0;
	~Conn() { if (fd >= 0) ::close(fd); }
};

inline std::string serialize(const Response &r, bool head_only, bool close)
{
	std::string o;
	o.reserve(256 + r.body.size());
	char line[128];
	std::snprintf(line, sizeof line, "HTTP/1.1 %d %s\r\n", r.status, reason(r.status));
	o += line;
	if (r.status == 101) {   // no body, no Content-Length (RFC 9110 8.6)
		for (auto &h : r.headers) o += h.first + ": " + h.second + "\r\n";
		return o + "\r\n";
	}
	o += "Content-Type: " + r.content_type + "\r\n";
	o += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
	o += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n";
	for (auto &h : r.headers) o += h.first + ": " + h.second + "\r\n";
	if (close) o += "Connection: close\r\n";
	o += "\r\n";
	if (!head_only) o += r.body;
	return o;
}

inline Response error_response(int status, const std::string &msg)
{
	Response r; r.status = status;
	std::string esc;
	for (char c : msg) { if (c == '"' || c == '\\') esc += '\\'; if (static_cast<unsigned char>(c) >= 0x20) esc += c; }
	r.body = "{\"error\":\"" + esc + "\"}";
	return r;
}

// Try to take one complete request off c.in. Returns 1 = request ready, 0 = need more bytes,
// -1 = protocol error (err_status / err_msg set; the connection is closed after the error response).
inline int parse(Conn &c, const Options &o, Request &rq, int &err_status, std::string &err_msg)
{
	// tolerate stray CRLFs between pipelined requests (RFC 9112 2.2)
	size_t lead = 0;
	while (lead < c.in.size() && (c.in[lead] == '\r' || c.in[lead] == '\n')) lead++;
	if (lead) c.in.erase(0, lead);
	if (c.in.empty()) return 0;
	const size_t he = c.in.find("\r\n\r\n");
	if (he == std::string::npos) {
		if (c.in.size() > o.max_head) { err_status = 431; err_msg = "request head too large"; return -1; }
		return 0;
	}
	if (he + 4 > o.max_head) { err_status = 431; err_msg = "request head too large"; return -1; }
	rq = Request();
	rq.peer = c.peer;
	size_t pos = 0;
	auto next_line = [&](std::string &l) { const size_t e = c.in.find("\r\n", pos); l = c.in.substr(pos, e - pos); pos = e + 2; };
	std::string l;
	next_line(l);
	const size_t s1 = l.find(' '), s2 = s1 == std::string::npos ? s1 : l.find(' ', s1 + 1);
	if (s1 == std::string::npos || s2 == std::string::npos || l.find(' ', s2 + 1) != std::string::npos) { err_status = 400; err_msg = "malformed request line"; return -1; }
	rq.method = l.substr(0, s1); rq.target = l.substr(s1 + 1, s2 - s1 - 1); rq.version = l.substr(s2 + 1);
	if (rq.method.empty() || rq.method.size() > 16) { err_status = 400; err_msg = "bad method"; return -1; }
	for (char ch : rq.method) if (!std::isupper(static_cast<unsigned char>(ch))) { err_status = 400; err_msg = "bad method"; return -1; }
	if (rq.version != "HTTP/1.1" && rq.version != "HTTP/1.0") { err_status = rq.version.compare(0, 5, "HTTP/") == 0 ? 505 : 400; err_msg = "unsupported HTTP version"; return -1; }
	if (rq.target.empty() || rq.target[0] != '/') { err_status = 400; err_msg = "request target must be an absolute path"; return -1; }
	for (char ch : rq.target) if (static_cast<unsigned char>(ch) <= 0x20 || ch == 0x7f) { err_status = 400; err_msg = "bad request target"; return -1; }
	const size_t q = rq.target.find('?');
	rq.path = rq.target.substr(0, q);
	rq.query = q == std::string::npos ? "" : rq.target.substr(q + 1);
	while (pos < he + 2) {
		next_line(l);
		if (l.empty()) break;
		if (l[0] == ' ' || l[0] == '\t') { err_status = 400; err_msg = "folded header lines are not accepted"; return -1; }
		const size_t colon = l.find(':');
		if (colon == std::string::npos || colon == 0) { err_status = 400; err_msg = "malformed header line"; return -1; }
		std::string name = l.substr(0, colon);
		for (char ch : name) if (!(std::isalnum(static_cast<unsigned char>(ch)) || std::strchr("!#$%&'*+-.^_`|~", ch))) { err_status = 400; err_msg = "bad header name"; return -1; }
		if (rq.headers.size() >= 100) { err_status = 431; err_msg = "too many header lines"; return -1; }
		rq.headers.emplace_back(lower(name), trim(l.substr(colon + 1)));
	}
	if (!rq.header("transfer-encoding").empty()) { err_status = 501; err_msg = "Transfer-Encoding is not supported; send Content-Length"; return -1; }
	size_t clen = 0;
	int n_cl = 0;
	for (auto &h : rq.headers) if (h.first == "content-length") {
		n_cl++;
		if (h.second.empty() || h.second.size() > 9) { err_status = h.second.size() > 9 ? 413 : 400; err_msg = "bad Content-Length"; return -1; }
		for (char ch : h.second) if (!std::isdigit(static_cast<unsigned char>(ch))) { err_status = 400; err_msg = "bad Content-Length"; return -1; }
		clen = size_t(std::stoul(h.second));
	}
	if (n_cl > 1) { err_status = 400; err_msg = "more than one Content-Length"; return -1; }
	if (clen > o.max_body) { err_status = 413; err_msg = "request body too large (max " + std::to_string(o.max_body) + " bytes)"; return -1; }
	if ((rq.method == "POST" || rq.method == "PATCH") && n_cl == 0) { err_status = 411; err_msg = rq.method + " needs a Content-Length"; return -1; }
	if (c.in.size() < he + 4 + clen) return 0;
	rq.body = c.in.substr(he + 4, clen);
	c.in.erase(0, he + 4 + clen);
	return 1;
}

}  // namespace detail

// Serve until `stop` becomes true. lfd: a listening socket from listen_tcp().
inline void serve(int lfd, const Handler &handler, const Options &o, const std::atomic<bool> &stop, const Log &log)
{
	using detail::Conn;
	// the 101 is out: give the socket and whatever followed the request to the upgrade handler
	auto handover = [](Conn &c) {
		const int fd = c.fd;
		c.fd = -1;
		std::string left;
		left.swap(c.in);
		auto up = std::move(c.upgrade);
		c.upgrade = nullptr;
		up(fd, left, c.peer);
	};
	std::vector<std::unique_ptr<Conn>> conns;
	std::vector<pollfd> pfd;
	while (!stop) {
		const double now = detail::now_s();
		// timeouts
		for (size_t i = 0; i < conns.size();) {
			Conn &c = *conns[i];
			bool drop = false;
			if (c.draining) drop = now - c.t_drain > 2.0;
			else if (!c.out.empty()) drop = now - c.t_write > o.write_timeout_s;
			else if (c.t_req >= 0 && now - c.t_req > o.request_timeout_s) {
				// best effort 408, then close
				const std::string r = detail::serialize(detail::error_response(408, "request took too long"), false, true);
				(void)!::send(c.fd, r.data(), r.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
				drop = true;
			} else if (c.t_req < 0 && now - c.t_active > (conns.size() * 4 > o.max_conns * 3 ? std::min(5.0, o.idle_timeout_s) : o.idle_timeout_s))
				drop = true;   // idle keep-alive connections go sooner when the server is three quarters full
			if (drop) conns.erase(conns.begin() + long(i)); else i++;
		}
		pfd.assign(1, pollfd{lfd, POLLIN, 0});
		for (auto &c : conns) pfd.push_back(pollfd{c->fd, short(c->draining || c->out.empty() ? POLLIN : POLLOUT), 0});
		const int pr = ::poll(pfd.data(), nfds_t(pfd.size()), 200);
		if (pr < 0) { if (errno == EINTR) continue; log(std::string("web: poll: ") + std::strerror(errno)); return; }
		if (pr == 0) continue;
		if (pfd[0].revents & POLLIN) {
			for (int k = 0; k < 16; k++) {   // drain the accept queue a little at a time
				sockaddr_storage ss{}; socklen_t sl = sizeof ss;
				const int fd = ::accept(lfd, reinterpret_cast<sockaddr *>(&ss), &sl);
				if (fd < 0) break;
				char host[INET6_ADDRSTRLEN] = "?";
				if (ss.ss_family == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(&ss)->sin_addr, host, sizeof host);
				else if (ss.ss_family == AF_INET6) inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6 *>(&ss)->sin6_addr, host, sizeof host);
				size_t mine = 0;
				if (!trusted(o, host)) for (auto &c : conns) if (c->peer == host) mine++;
				if (conns.size() >= o.max_conns || mine >= o.max_conns_per_peer) {
					const std::string r = detail::serialize(detail::error_response(503, conns.size() >= o.max_conns ? "too many connections"
					                                                                                               : "too many connections from your address"), false, true);
					(void)!::send(fd, r.data(), r.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
					::close(fd);
					continue;
				}
				::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
				int one = 1; ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
				std::unique_ptr<Conn> c(new Conn);
				c->fd = fd;
				c->peer = host;
				c->t_active = now;
				conns.push_back(std::move(c));
			}
		}
		const size_t polled = pfd.size();
		std::vector<size_t> dead;
		for (size_t k = 1; k < polled; k++) {
			Conn &c = *conns[k - 1];
			const short re = pfd[k].revents;
			if (!re) continue;
			if (re & POLLNVAL) { dead.push_back(k - 1); continue; }
			if (c.draining) {
				char buf[8192];
				const ssize_t r = ::recv(c.fd, buf, sizeof buf, MSG_DONTWAIT);
				if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) dead.push_back(k - 1);
				continue;
			}
			bool closing = false;
			if (c.out.empty() && (re & (POLLIN | POLLHUP | POLLERR))) {
				char buf[8192];
				const ssize_t r = ::recv(c.fd, buf, sizeof buf, MSG_DONTWAIT);
				if (r == 0) closing = true;
				else if (r < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) closing = true; }
				else {
					if (c.t_req < 0) c.t_req = now;
					c.t_active = now;
					c.in.append(buf, size_t(r));
				}
			}
			if (!c.out.empty() && (re & (POLLOUT | POLLHUP | POLLERR))) {
				const ssize_t w = ::send(c.fd, c.out.data() + c.out_off, c.out.size() - c.out_off, MSG_NOSIGNAL | MSG_DONTWAIT);
				if (w > 0) { c.out_off += size_t(w); c.t_active = now; }
				else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) closing = true;
				if (c.out_off == c.out.size()) {
					c.out.clear(); c.out_off = 0;
					if (c.upgrade) { handover(c); closing = true; }
					else if (c.close_after) closing = true;
				}
			}
			// take the next request off the buffer (pipelining: one response in flight at a time)
			while (!closing && c.out.empty()) {
				Request rq; int es = 0; std::string em;
				const int st = detail::parse(c, o, rq, es, em);
				if (st == 0) { if (c.in.empty()) c.t_req = -1; break; }
				Response resp;
				bool close = false;
				if (st < 0) { resp = detail::error_response(es, em); close = true; c.linger = true; c.in.clear(); }
				else {
					if (trusted(o, rq.peer)) {   // behind a proxy we trust: the client is the last X-Forwarded-For hop
						std::string xff = rq.header("x-forwarded-for");
						const size_t comma = xff.rfind(',');
						if (comma != std::string::npos) xff = xff.substr(comma + 1);
						xff = trim(xff);
						if (!xff.empty() && xff.size() < 64) { rq.via = rq.peer; rq.peer = xff; }
					}
					try { resp = handler(rq); }
					catch (const std::exception &e) { log(std::string("web: internal error: ") + e.what()); resp = detail::error_response(500, "internal error"); }
					catch (...) { resp = detail::error_response(500, "internal error"); }
					const std::string conn = lower(rq.header("connection"));
					// the whole request was consumed, so even an error answer keeps the connection usable
					close = conn == "close" || (rq.version == "HTTP/1.0" && conn != "keep-alive");
					if (resp.status == 101) {
						if (resp.upgrade) { c.upgrade = resp.upgrade; close = false; }
						else resp = detail::error_response(500, "101 without an upgrade handler");
					}
				}
				c.out = detail::serialize(resp, rq.method == "HEAD", close);
				c.out_off = 0;
				c.close_after = close;
				c.t_write = now;
				c.t_req = c.in.empty() ? -1 : now;
				// write what we can right away
				const ssize_t w = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
				if (w > 0) c.out_off = size_t(w);
				else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { closing = true; break; }
				if (c.out_off == c.out.size()) {
					c.out.clear(); c.out_off = 0;
					if (c.upgrade) { handover(c); closing = true; break; }
					if (close) closing = true;
				}
			}
			if (closing && c.linger && c.out.empty()) {
				::shutdown(c.fd, SHUT_WR);
				c.draining = true; c.t_drain = now; c.in.clear();
			} else if (closing) dead.push_back(k - 1);
		}
		for (size_t i = dead.size(); i-- > 0;) conns.erase(conns.begin() + long(dead[i]));
	}
}

}  // namespace http
}  // namespace atmos
