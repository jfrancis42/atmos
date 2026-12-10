// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/net.hpp — the client library's transport: sockets (POSIX and Winsock), TLS, server addresses and the
// order in which a client tries them. Header-only. Used by atmos/client.hpp; usable on its own.
//
// TLS. On Linux (and other POSIX systems) TLS is OpenSSL (link -lssl -lcrypto); on Windows it is Schannel,
// the TLS stack built into Windows (link -lsecur32 -lcrypt32; with MSVC the #pragmas below do it), which
// checks certificates against the Windows certificate store, so nothing has to be shipped. Define
// ATMOS_NO_TLS to build without TLS: https:// addresses are then refused and a bare host is tried over
// plain http only.
//
// CERTIFICATES are always verified (chain and host name) unless TlsOptions::insecure is set. With
// TlsOptions::ca_file (or $ATMOS_CA_BUNDLE when ca_file is empty) only the certificates in that PEM file are
// trusted; otherwise the system's trust store is. A certificate that fails verification is a hard error:
// the client never falls back to plain http after it, because anyone on the path could cause that failure.
//
// SERVER ADDRESSES (parse_server()):
//   host                  https://host:443, then http://host:80, then http://host:8080 (the first that
//                         answers GET /api/state as an atmos server wins)
//   host:port             https://host:port, then http://host:port
//   https://host[:port]   only that (port 443 by default); wss:// is the same
//   http://host[:port]    only that (port 80 by default); ws:// is the same
// A path after the address is ignored. IPv6 literals go in brackets: [::1]:8080.
// $ATMOS_BARE_PORTS replaces the list tried for a bare host, e.g. "https:8443,http:8081,http:8082" (for
// tests: the real ports 443 and 80 need root to listen on).
#pragma once
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#ifndef ATMOS_NO_TLS
#define ATMOS_TLS_SCHANNEL 1
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif
#include <windows.h>
#include <wincrypt.h>
#include <security.h>
#include <schannel.h>
#if defined(_MSC_VER)
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "crypt32.lib")
#endif
#ifndef SECURITY_FLAG_IGNORE_UNKNOWN_CA
#define SECURITY_FLAG_IGNORE_UNKNOWN_CA 0x00000100   // wininet.h's value, for SSL_EXTRA_CERT_CHAIN_POLICY_PARA
#endif
#endif
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifndef ATMOS_NO_TLS
#define ATMOS_TLS_OPENSSL 1
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif
#endif

namespace atmos {

// Socket portability. On POSIX these are the plain calls; on Windows the Winsock equivalents.
namespace sock {
#ifdef _WIN32
using handle = SOCKET;
using ssize = int;
constexpr handle kInvalid = INVALID_SOCKET;
constexpr int kNoSignal = 0;   // Winsock never raises SIGPIPE
// WSAStartup once per process (a function-local static: one instance across translation units).
inline bool startup()
{
	struct Wsa {
		bool ok;
		Wsa() { WSADATA d; ok = ::WSAStartup(MAKEWORD(2, 2), &d) == 0; }
		~Wsa() { if (ok) ::WSACleanup(); }
	};
	static Wsa w;
	return w.ok;
}
inline int close(handle h) { return ::closesocket(h); }
inline bool interrupted() { return false; }   // no EINTR from Winsock's blocking calls
inline std::string error_text(int e)
{
	char buf[256] = {0};
	if (!::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(e), 0, buf, sizeof buf, nullptr))
		return "Winsock error " + std::to_string(e);
	std::string s(buf);
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
	return s + " (" + std::to_string(e) + ")";
}
inline std::string last_error() { return error_text(::WSAGetLastError()); }
inline int set_nodelay(handle h) { int one = 1; return ::setsockopt(h, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof one); }
inline int set_rcvtimeo(handle h, int seconds) { DWORD ms = DWORD(seconds) * 1000; return ::setsockopt(h, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ms), sizeof ms); }
inline ssize send(handle h, const uint8_t *p, size_t n, int flags) { return ::send(h, reinterpret_cast<const char *>(p), int(n), flags); }
inline ssize recv(handle h, uint8_t *p, size_t n) { return ::recv(h, reinterpret_cast<char *>(p), int(n), 0); }
inline int shutdown_both(handle h) { return ::shutdown(h, SD_BOTH); }
inline void set_blocking(handle h, bool on) { u_long nb = on ? 0 : 1; ::ioctlsocket(h, FIONBIO, &nb); }
inline bool connect_in_progress() { return ::WSAGetLastError() == WSAEWOULDBLOCK; }
#else
using handle = int;
using ssize = ssize_t;
constexpr handle kInvalid = -1;
constexpr int kNoSignal = MSG_NOSIGNAL;
inline bool startup() { return true; }
inline int close(handle h) { return ::close(h); }
inline bool interrupted() { return errno == EINTR; }
inline std::string error_text(int e) { return std::strerror(e); }
inline std::string last_error() { return std::strerror(errno); }
inline int set_nodelay(handle h) { int one = 1; return ::setsockopt(h, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
inline int set_rcvtimeo(handle h, int seconds) { timeval tv{}; tv.tv_sec = seconds; return ::setsockopt(h, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); }
inline ssize send(handle h, const uint8_t *p, size_t n, int flags) { return ::send(h, p, n, flags); }
inline ssize recv(handle h, uint8_t *p, size_t n) { return ::recv(h, p, n, 0); }
inline int shutdown_both(handle h) { return ::shutdown(h, SHUT_RDWR); }
inline void set_blocking(handle h, bool on) { const int f = ::fcntl(h, F_GETFL, 0); ::fcntl(h, F_SETFL, on ? (f & ~O_NONBLOCK) : (f | O_NONBLOCK)); }
inline bool connect_in_progress() { return errno == EINPROGRESS; }
#endif
// Wait until h is readable (or, for_write, writable or failed: a connect() in progress), at most `seconds`.
// 1 ready, 0 timeout, -1 error. (Windows reports a refused connect() in the exception set, not as writable.)
inline int wait(handle h, double seconds, bool for_write = false)
{
	for (;;) {
		fd_set s, x; FD_ZERO(&s); FD_SET(h, &s); FD_ZERO(&x); FD_SET(h, &x);
		timeval tv{}; tv.tv_sec = long(seconds); tv.tv_usec = long((seconds - double(tv.tv_sec)) * 1e6);
		const int r = ::select(int(h) + 1, for_write ? nullptr : &s, for_write ? &s : nullptr, for_write ? &x : nullptr, &tv);
		if (r < 0 && interrupted()) continue;
		return r > 0 ? 1 : r;
	}
}
}  // namespace sock

// Transport security settings, shared by every connection a client makes.
struct TlsOptions {
	std::string ca_file;    // trust only the certificates in this PEM file (empty: $ATMOS_CA_BUNDLE, else the system's store)
	bool insecure = false;  // do not verify the certificate at all (a warning is the caller's job)
	std::string effective_ca_file() const
	{
		if (!ca_file.empty()) return ca_file;
		const char *e = std::getenv("ATMOS_CA_BUNDLE");
		return e ? std::string(e) : std::string();
	}
};

// One place a server may be: scheme, host, port.
struct Endpoint {
	bool tls = false;
	std::string host;
	int port = 0;
	std::string authority() const   // host:port, IPv6 in brackets, the scheme's default port left out
	{
		const std::string h = host.find(':') != std::string::npos ? "[" + host + "]" : host;
		return (tls && port == 443) || (!tls && port == 80) ? h : h + ":" + std::to_string(port);
	}
	std::string url() const { return std::string(tls ? "https://" : "http://") + authority(); }
	bool operator==(const Endpoint &o) const { return tls == o.tls && host == o.host && port == o.port; }
};

// True for addresses that never leave this machine (127.0.0.0/8, ::1, localhost): plain http there is not a
// risk worth a warning.
inline bool is_loopback(const std::string &host)
{
	return host == "localhost" || host == "::1" || host.compare(0, 4, "127.") == 0;
}

namespace detail {
inline bool parse_port(const std::string &s, int &port)
{
	if (s.empty() || s.size() > 5) return false;
	for (char c : s) if (c < '0' || c > '9') return false;
	port = std::atoi(s.c_str());
	return port > 0 && port <= 65535;
}
// The ports tried for a bare host: $ATMOS_BARE_PORTS ("https:8443,http:8081") or https 443, http 80, http 8080.
inline std::vector<std::pair<bool, int>> bare_ports()
{
	std::vector<std::pair<bool, int>> out;
	if (const char *e = std::getenv("ATMOS_BARE_PORTS")) {
		std::string s = e;
		size_t a = 0;
		while (a <= s.size()) {
			size_t b = s.find(',', a);
			if (b == std::string::npos) b = s.size();
			const std::string item = s.substr(a, b - a);
			const size_t c = item.find(':');
			int p = 0;
			if (c != std::string::npos && parse_port(item.substr(c + 1), p) && (item.compare(0, c, "https") == 0 || item.compare(0, c, "http") == 0))
				out.push_back({item.compare(0, c, "https") == 0, p});
			a = b + 1;
		}
		if (!out.empty()) return out;
	}
	return {{true, 443}, {false, 80}, {false, 8080}};
}
}  // namespace detail

// A server address -> the endpoints to try, in order (see the top of this file). False (err) if malformed.
inline bool parse_server(const std::string &in, std::vector<Endpoint> &out, std::string &err)
{
	out.clear();
	std::string s = in;
	int scheme = -1;   // -1 none, 0 plain, 1 tls
	for (const char *pre : {"https://", "wss://"}) if (s.compare(0, std::strlen(pre), pre) == 0) { s = s.substr(std::strlen(pre)); scheme = 1; }
	for (const char *pre : {"http://", "ws://"}) if (scheme < 0 && s.compare(0, std::strlen(pre), pre) == 0) { s = s.substr(std::strlen(pre)); scheme = 0; }
	if (scheme < 0 && s.find("://") != std::string::npos) { err = "unknown scheme in '" + in + "' (https://, http://, wss:// or ws://)"; return false; }
	const size_t slash = s.find('/');
	if (slash != std::string::npos) s = s.substr(0, slash);
	std::string host, port_s;
	bool has_port = false;
	if (!s.empty() && s[0] == '[') {
		const size_t e = s.find(']');
		if (e == std::string::npos) { err = "bad address '" + in + "' (no closing ])"; return false; }
		host = s.substr(1, e - 1);
		if (e + 1 < s.size()) {
			if (s[e + 1] != ':') { err = "bad address '" + in + "'"; return false; }
			port_s = s.substr(e + 2); has_port = true;
		}
	} else {
		const size_t c = s.find(':');
		if (c != std::string::npos && s.find(':', c + 1) != std::string::npos) { host = s; }   // a bare IPv6 literal
		else {
			host = s.substr(0, c);
			if (c != std::string::npos) { port_s = s.substr(c + 1); has_port = true; }
		}
	}
	int port = 0;
	if (host.empty() || (has_port && !detail::parse_port(port_s, port))) {
		err = "bad server address '" + in + "' (host, host:port, https://host[:port] or http://host[:port])";
		return false;
	}
	if (scheme >= 0) { out.push_back({scheme == 1, host, has_port ? port : (scheme == 1 ? 443 : 80)}); return true; }
	if (has_port) { out.push_back({true, host, port}); out.push_back({false, host, port}); return true; }
	for (auto &bp : detail::bare_ports()) out.push_back({bp.first, host, bp.second});
	return true;
}

// Why a connection could not be made. Next: nothing there, or not TLS (the next endpoint may be tried).
// Hard: a TLS server that failed verification or the handshake (never fall back from this). Stalled: the
// port accepted the connection but sent nothing back to the TLS hello within the short wait.
enum class ConnFail { None, Next, Stalled, Hard };

#if defined(ATMOS_TLS_OPENSSL) || defined(ATMOS_TLS_SCHANNEL)
constexpr bool kHaveTls = true;
#else
constexpr bool kHaveTls = false;
#endif

namespace detail {
inline bool tls_record_start(const std::string &first)
{
	// a TLS record: content type 21 (alert) or 22 (handshake), then major version 3
	return first.size() >= 1 && (uint8_t(first[0]) == 0x15 || uint8_t(first[0]) == 0x16) && (first.size() < 2 || uint8_t(first[1]) == 0x03);
}
inline std::string verify_advice()
{
	return " Not falling back to plain http: anyone on the path could cause this failure. If the server uses a private CA, "
	       "give its certificate with --ca-file FILE (or $ATMOS_CA_BUNDLE); --insecure skips the check (unsafe).";
}
}  // namespace detail

// One TCP connection, plain or TLS. Not thread-safe, except shutdown() (callable from any thread to make a
// blocked recv() return).
class Conn {
public:
	Conn() = default;
	Conn(const Conn &) = delete;
	Conn &operator=(const Conn &) = delete;
	~Conn() { close(); }

	// Connect (and handshake). first_byte_s > 0: give up with ConnFail::Stalled if the server says nothing
	// to the TLS hello within that time (a plain-HTTP server waits for a request that never comes).
	bool open(const Endpoint &ep, const TlsOptions &tls, int timeout_s, std::string &err, ConnFail *why = nullptr, double first_byte_s = 0)
	{
		close();
		ConnFail dummy; ConnFail &w = why ? *why : dummy;
		w = ConnFail::Next;
		if (!sock::startup()) { err = "Winsock startup failed"; return false; }
		if (ep.tls && !kHaveTls) { err = ep.url() + ": this client was built without TLS support"; return false; }
		addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
		addrinfo *res = nullptr;
		const int gai = ::getaddrinfo(ep.host.c_str(), std::to_string(ep.port).c_str(), &hints, &res);
		if (gai != 0 || !res) { err = "cannot resolve " + ep.host; return false; }
		std::string why_s;
		for (addrinfo *a = res; a && fd_ == sock::kInvalid; a = a->ai_next) {
			sock::handle fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
			if (fd == sock::kInvalid) continue;
			// non-blocking connect, so a filtered port (no answer at all) costs timeout_s, not minutes
			sock::set_blocking(fd, false);
			int rc = ::connect(fd, a->ai_addr, int(a->ai_addrlen));
			if (rc != 0 && sock::connect_in_progress()) {
				const int r = sock::wait(fd, double(timeout_s), true);
				if (r == 1) {
					int e = 0; socklen_t len = sizeof e;
					::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&e), &len);
					if (e == 0) rc = 0; else why_s = sock::error_text(e);
				} else why_s = r == 0 ? "timed out" : sock::last_error();
			} else if (rc != 0) why_s = sock::last_error();
			if (rc == 0) { sock::set_blocking(fd, true); fd_ = fd; }
			else sock::close(fd);
		}
		::freeaddrinfo(res);
		if (fd_ == sock::kInvalid) { err = "cannot connect to " + ep.url() + (why_s.empty() ? "" : ": " + why_s); return false; }
		sock::set_nodelay(fd_);
		sock::set_rcvtimeo(fd_, timeout_s);
		ep_ = ep;
		if (!ep.tls) { w = ConnFail::None; return true; }
		if (!tls_handshake(tls, timeout_s, first_byte_s, err, w)) { close(); return false; }
		w = ConnFail::None;
		return true;
	}

	bool send_all(const uint8_t *p, size_t n)
	{
		if (fd_ == sock::kInvalid) return false;
		if (!ep_.tls) return raw_send(p, n);
		return tls_send(p, n);
	}
	bool send_all(const std::string &s) { return send_all(reinterpret_cast<const uint8_t *>(s.data()), s.size()); }
	// >0 bytes, 0 the peer closed, <0 an error (error() says which)
	sock::ssize recv(uint8_t *p, size_t n)
	{
		if (fd_ == sock::kInvalid) { err_ = "not connected"; return -1; }
		if (!ep_.tls) {
			for (;;) {
				const sock::ssize r = sock::recv(fd_, p, n);
				if (r < 0 && sock::interrupted()) continue;
				if (r < 0) err_ = sock::last_error();
				return r;
			}
		}
		return tls_recv(p, n);
	}
	void shutdown() { const sock::handle h = fd_; if (h != sock::kInvalid) sock::shutdown_both(h); }
	void set_recv_timeout(int seconds) { if (fd_ != sock::kInvalid) sock::set_rcvtimeo(fd_, seconds); }
	void close()
	{
		tls_free();
		if (fd_ != sock::kInvalid) { sock::close(fd_); fd_ = sock::kInvalid; }
	}
	bool is_open() const { return fd_ != sock::kInvalid; }
	const std::string &error() const { return err_; }
	const Endpoint &endpoint() const { return ep_; }

private:
	sock::handle fd_ = sock::kInvalid;
	Endpoint ep_;
	std::string err_;
	std::string first_;   // the first bytes the server sent during the TLS handshake (is it TLS at all?)

	bool raw_send(const uint8_t *p, size_t n)
	{
		size_t o = 0;
		while (o < n) {
			const sock::ssize w = sock::send(fd_, p + o, n - o, sock::kNoSignal);
			if (w < 0 && sock::interrupted()) continue;
			if (w <= 0) { err_ = "send: " + sock::last_error(); return false; }
			o += size_t(w);
		}
		return true;
	}
	// Read some raw bytes, waiting at most `wait_s` (<= 0: the socket's receive timeout). >0, 0 EOF, -1 error,
	// -2 the wait ran out.
	sock::ssize raw_recv(uint8_t *p, size_t n, double wait_s)
	{
		if (wait_s > 0) {
			const int r = sock::wait(fd_, wait_s);
			if (r == 0) return -2;
			if (r < 0) { err_ = sock::last_error(); return -1; }
		}
		for (;;) {
			const sock::ssize r = sock::recv(fd_, p, n);
			if (r < 0 && sock::interrupted()) continue;
			if (r < 0) err_ = sock::last_error();
			if (r > 0 && first_.size() < 2) first_.append(reinterpret_cast<const char *>(p), std::min<size_t>(size_t(r), 2 - first_.size()));
			return r;
		}
	}
	static double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
	// The handshake failed before it completed: classify it. got_tls: the server answered in TLS.
	void classify(sock::ssize last_read, double first_byte_s, ConnFail &w, std::string &err, const std::string &tls_err)
	{
		const std::string u = ep_.url();
		if (first_.empty()) {
			if (last_read == -2 && first_byte_s > 0) { w = ConnFail::Stalled; err = u + ": no answer to the TLS hello within " + std::to_string(int(first_byte_s * 1000)) + " ms"; }
			else if (last_read == -2 || (last_read < 0 && err_.find("time") != std::string::npos)) { w = ConnFail::Next; err = u + ": no answer to the TLS hello (timed out)"; }
			else { w = ConnFail::Next; err = u + ": the server closed the connection without answering the TLS hello (not a TLS port?)"; }
		} else if (!detail::tls_record_start(first_)) {
			w = ConnFail::Next; err = u + ": the server does not speak TLS on this port";
		} else { w = ConnFail::Hard; err = u + ": TLS handshake failed: " + tls_err; }
	}

#if defined(ATMOS_TLS_OPENSSL)
	SSL_CTX *ctx_ = nullptr;
	SSL *ssl_ = nullptr;
	BIO *rb_ = nullptr, *wb_ = nullptr;   // memory BIOs: OpenSSL never touches the socket (no SIGPIPE, our own timeouts)

	void tls_free()
	{
		if (ssl_) SSL_free(ssl_);   // frees rb_ and wb_ too
		if (ctx_) SSL_CTX_free(ctx_);
		ssl_ = nullptr; ctx_ = nullptr; rb_ = wb_ = nullptr;
	}
	static std::string ssl_errors()
	{
		std::string s;
		unsigned long e;
		while ((e = ERR_get_error()) != 0) {
			char b[256]; ERR_error_string_n(e, b, sizeof b);
			if (!s.empty()) s += "; ";
			s += b;
		}
		return s.empty() ? "unknown error" : s;
	}
	bool flush_out()
	{
		uint8_t buf[16384];
		while (BIO_ctrl_pending(wb_) > 0) {
			const int n = BIO_read(wb_, buf, sizeof buf);
			if (n <= 0) break;
			if (!raw_send(buf, size_t(n))) return false;
		}
		return true;
	}
	bool tls_handshake(const TlsOptions &opt, int timeout_s, double first_byte_s, std::string &err, ConnFail &w)
	{
		ERR_clear_error();
		ctx_ = SSL_CTX_new(TLS_client_method());
		if (!ctx_) { w = ConnFail::Hard; err = "TLS: cannot create a context: " + ssl_errors(); return false; }
		SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION);
		const std::string ca = opt.effective_ca_file();
		if (!opt.insecure) {
			SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
			if (!ca.empty()) {
				if (SSL_CTX_load_verify_locations(ctx_, ca.c_str(), nullptr) != 1) { w = ConnFail::Hard; err = "cannot load CA certificates from " + ca + ": " + ssl_errors(); return false; }
			} else {
				SSL_CTX_set_default_verify_paths(ctx_);
				// a bundled libcrypto (an AppImage) looks in its build machine's directory; add the usual system bundles
				for (const char *f : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem",
				                      "/etc/pki/tls/cacert.pem", "/etc/ssl/cert.pem"}) {
					if (FILE *t = std::fopen(f, "r")) { std::fclose(t); SSL_CTX_load_verify_locations(ctx_, f, nullptr); break; }
				}
				ERR_clear_error();
			}
		} else SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
		ssl_ = SSL_new(ctx_);
		rb_ = BIO_new(BIO_s_mem()); wb_ = BIO_new(BIO_s_mem());
		if (!ssl_ || !rb_ || !wb_) { w = ConnFail::Hard; err = "TLS: out of memory"; if (rb_ && !ssl_) BIO_free(rb_); if (wb_ && !ssl_) BIO_free(wb_); rb_ = wb_ = nullptr; return false; }
		SSL_set_bio(ssl_, rb_, wb_);
		const bool ip = !ep_.host.empty() && (ep_.host.find(':') != std::string::npos || ep_.host.find_first_not_of("0123456789.") == std::string::npos);
		if (!ip) SSL_set_tlsext_host_name(ssl_, ep_.host.c_str());
		if (!opt.insecure) {
			if (ip) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_), ep_.host.c_str());
			else SSL_set1_host(ssl_, ep_.host.c_str());
		}
		SSL_set_connect_state(ssl_);
		const double deadline = now_s() + timeout_s;
		sock::ssize last = 1;
		for (;;) {
			const int r = SSL_do_handshake(ssl_);
			if (!flush_out()) { w = first_.empty() ? ConnFail::Next : ConnFail::Hard; err = ep_.url() + ": " + err_; return false; }
			if (r == 1) break;
			const int e = SSL_get_error(ssl_, r);
			if (e == SSL_ERROR_WANT_READ) {
				const double left = deadline - now_s();
				const double wait_s = first_.empty() && first_byte_s > 0 ? std::min(first_byte_s, left) : left;
				uint8_t buf[16384];
				last = wait_s > 0 ? raw_recv(buf, sizeof buf, wait_s) : -2;
				if (last > 0) { BIO_write(rb_, buf, int(last)); continue; }
				classify(last, first_byte_s, w, err, last == 0 ? "the server closed the connection" : "no answer (timed out)");
				return false;
			}
			const long vr = SSL_get_verify_result(ssl_);
			if (!opt.insecure && vr != X509_V_OK) {
				w = ConnFail::Hard;
				err = "certificate verification failed for " + ep_.url() + ": " + X509_verify_cert_error_string(vr) +
				      (ca.empty() ? "" : " (trusting only " + ca + ")") + "." + detail::verify_advice();
				return false;
			}
			classify(last, first_byte_s, w, err, ssl_errors());
			return false;
		}
		return true;
	}
	bool tls_send(const uint8_t *p, size_t n)
	{
		size_t o = 0;
		while (o < n) {
			const int k = SSL_write(ssl_, p + o, int(std::min<size_t>(n - o, 1u << 20)));
			if (k <= 0) { err_ = "TLS write: " + ssl_errors(); return false; }
			o += size_t(k);
			if (!flush_out()) return false;
		}
		return true;
	}
	sock::ssize tls_recv(uint8_t *p, size_t n)
	{
		for (;;) {
			const int k = SSL_read(ssl_, p, int(std::min<size_t>(n, 1u << 20)));
			flush_out();   // a key update or a ticket may want an answer
			if (k > 0) return k;
			const int e = SSL_get_error(ssl_, k);
			if (e == SSL_ERROR_ZERO_RETURN) return 0;   // close_notify
			if (e != SSL_ERROR_WANT_READ) { err_ = "TLS: " + ssl_errors(); return -1; }
			uint8_t buf[16384];
			const sock::ssize r = raw_recv(buf, sizeof buf, 0);
			if (r <= 0) return r;   // EOF (also without close_notify: the HTTP layer knows its lengths) or an error
			BIO_write(rb_, buf, int(r));
		}
	}
#elif defined(ATMOS_TLS_SCHANNEL)
	CredHandle cred_{};
	CtxtHandle ctx_{};
	bool have_cred_ = false, have_ctx_ = false;
	SecPkgContext_StreamSizes sizes_{};
	std::string in_;      // received, not yet decrypted
	std::string plain_;   // decrypted, not yet returned
	size_t plain_off_ = 0;
	std::string host_w_;  // the host name as Schannel's target name

	void tls_free()
	{
		if (have_ctx_) ::DeleteSecurityContext(&ctx_);
		if (have_cred_) ::FreeCredentialsHandle(&cred_);
		have_ctx_ = have_cred_ = false;
		in_.clear(); plain_.clear(); plain_off_ = 0;
	}
	static std::string sec_text(long st)
	{
		char buf[256] = {0};
		std::string s;
		if (::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(st), 0, buf, sizeof buf, nullptr)) s = buf;
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
		char hex[16]; std::snprintf(hex, sizeof hex, "0x%08lX", static_cast<unsigned long>(st));
		return s.empty() ? std::string("error ") + hex : s + " (" + hex + ")";
	}
	// Feed `in_` to InitializeSecurityContext until the handshake is done, reading more as needed.
	// first: the first call (no input). Returns SEC_E_OK or the failing status; `last` the last raw read.
	long handshake_loop(bool first, double deadline, double first_byte_s, sock::ssize &last)
	{
		const DWORD req = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_EXTENDED_ERROR |
		                  ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION;
		bool need_read = !first && in_.empty();
		for (;;) {
			if (need_read) {
				const double left = deadline - now_s();
				const double wait_s = first_.empty() && first_byte_s > 0 ? std::min(first_byte_s, left) : left;
				uint8_t buf[16384];
				last = wait_s > 0 ? raw_recv(buf, sizeof buf, wait_s) : -2;
				if (last <= 0) return SEC_E_INTERNAL_ERROR;
				in_.append(reinterpret_cast<char *>(buf), size_t(last));
			}
			SecBuffer ib[2], ob[1];
			ib[0].BufferType = SECBUFFER_TOKEN; ib[0].pvBuffer = in_.empty() ? nullptr : &in_[0]; ib[0].cbBuffer = ULONG(in_.size());
			ib[1].BufferType = SECBUFFER_EMPTY; ib[1].pvBuffer = nullptr; ib[1].cbBuffer = 0;
			ob[0].BufferType = SECBUFFER_TOKEN; ob[0].pvBuffer = nullptr; ob[0].cbBuffer = 0;
			SecBufferDesc id{SECBUFFER_VERSION, 2, ib}, od{SECBUFFER_VERSION, 1, ob};
			ULONG attrs = 0;
			SECURITY_STATUS st = ::InitializeSecurityContextA(&cred_, first ? nullptr : &ctx_, const_cast<SEC_CHAR *>(host_w_.c_str()), req, 0, 0,
			                                                  first ? nullptr : &id, 0, first ? &ctx_ : nullptr, &od, &attrs, nullptr);
			if (first) { have_ctx_ = st == SEC_I_CONTINUE_NEEDED || st == SEC_E_OK; first = false; }
			if (ob[0].pvBuffer && ob[0].cbBuffer) {   // also on errors: an alert for the server
				const bool ok = raw_send(static_cast<const uint8_t *>(ob[0].pvBuffer), ob[0].cbBuffer);
				::FreeContextBuffer(ob[0].pvBuffer);
				if (!ok) return SEC_E_INTERNAL_ERROR;
			}
			if (st == SEC_E_INCOMPLETE_MESSAGE) { need_read = true; continue; }
			if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED || st == SEC_I_INCOMPLETE_CREDENTIALS) {
				if (ib[1].BufferType == SECBUFFER_EXTRA && ib[1].cbBuffer > 0) in_ = in_.substr(in_.size() - ib[1].cbBuffer);
				else if (st != SEC_I_INCOMPLETE_CREDENTIALS) in_.clear();
				if (st == SEC_E_OK) return SEC_E_OK;
				need_read = in_.empty();
				continue;
			}
			return st;
		}
	}
	static std::string chain_text(DWORD f)
	{
		std::string s;
		auto add = [&](DWORD bit, const char *t) { if (f & bit) s += (s.empty() ? "" : ", ") + std::string(t); };
		add(CERT_TRUST_IS_UNTRUSTED_ROOT, "issued by a CA this machine does not trust");
		add(CERT_TRUST_IS_PARTIAL_CHAIN, "cannot find the certificate's issuer among the trusted CAs");
		add(CERT_TRUST_IS_NOT_TIME_VALID, "expired or not yet valid");
		add(CERT_TRUST_IS_REVOKED, "revoked");
		add(CERT_TRUST_IS_NOT_SIGNATURE_VALID, "bad signature");
		add(CERT_TRUST_IS_NOT_VALID_FOR_USAGE, "not valid for a TLS server");
		add(CERT_TRUST_IS_CYCLIC, "cyclic chain");
		if (s.empty()) { char b[48]; std::snprintf(b, sizeof b, "chain status 0x%lx", static_cast<unsigned long>(f)); s = b; }
		return s;
	}
	static std::string policy_text(long e)
	{
		switch (static_cast<unsigned long>(e)) {
			case 0x800B010FUL: return "the host name does not match the certificate (CERT_E_CN_NO_MATCH)";
			case 0x800B0109UL: return "issued by a CA this machine does not trust (CERT_E_UNTRUSTEDROOT)";
			case 0x800B010AUL: return "cannot build a chain to a trusted CA (CERT_E_CHAINING)";
			case 0x800B0101UL: return "expired or not yet valid (CERT_E_EXPIRED)";
			case 0x800B010CUL: return "revoked (CERT_E_REVOKED)";
			case 0x800B0110UL: return "not valid for a TLS server (CERT_E_WRONG_USAGE)";
			default: return sec_text(e);
		}
	}
	// Chain + host name check of the server's certificate (Schannel was told to leave it to us).
	bool verify_cert(const TlsOptions &opt, std::string &err)
	{
		PCCERT_CONTEXT rc = nullptr;
		if (::QueryContextAttributesA(&ctx_, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &rc) != SEC_E_OK || !rc) { err = "the server sent no certificate"; return false; }
		const std::string ca = opt.effective_ca_file();
		HCERTSTORE ca_store = nullptr, extra = rc->hCertStore;
		if (!ca.empty()) {
			std::string pem;
			if (FILE *f = std::fopen(ca.c_str(), "rb")) { char b[8192]; size_t k; while ((k = std::fread(b, 1, sizeof b, f)) > 0) pem.append(b, k); std::fclose(f); }
			else { ::CertFreeCertificateContext(rc); err = "cannot read CA certificates from " + ca; return false; }
			ca_store = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
			int added = 0;
			for (size_t a = pem.find("-----BEGIN CERTIFICATE-----"); a != std::string::npos; a = pem.find("-----BEGIN CERTIFICATE-----", a + 1)) {
				const size_t e = pem.find("-----END CERTIFICATE-----", a);
				if (e == std::string::npos) break;
				const std::string block = pem.substr(a, e + 25 - a);
				DWORD n = 0;
				if (!::CryptStringToBinaryA(block.c_str(), DWORD(block.size()), CRYPT_STRING_BASE64HEADER, nullptr, &n, nullptr, nullptr)) continue;
				std::vector<BYTE> der(n);
				if (!::CryptStringToBinaryA(block.c_str(), DWORD(block.size()), CRYPT_STRING_BASE64HEADER, der.data(), &n, nullptr, nullptr)) continue;
				if (::CertAddEncodedCertificateToStore(ca_store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der.data(), n, CERT_STORE_ADD_ALWAYS, nullptr)) added++;
			}
			if (!added) { ::CertCloseStore(ca_store, 0); ::CertFreeCertificateContext(rc); err = "no certificates found in " + ca; return false; }
			// the chain may use the server's intermediates and the CA file
			extra = ::CertOpenStore(CERT_STORE_PROV_COLLECTION, 0, 0, 0, nullptr);
			::CertAddStoreToCollection(extra, rc->hCertStore, 0, 0);
			::CertAddStoreToCollection(extra, ca_store, 0, 0);
		}
		LPSTR usage[] = {const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH)};
		CERT_CHAIN_PARA cp{}; cp.cbSize = sizeof cp;
		cp.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND; cp.RequestedUsage.Usage.cUsageIdentifier = 1; cp.RequestedUsage.Usage.rgpszUsageIdentifier = usage;
		PCCERT_CHAIN_CONTEXT chain = nullptr;
		bool ok = false;
		if (!::CertGetCertificateChain(nullptr, rc, nullptr, extra, &cp, 0, nullptr, &chain) || !chain) err = "cannot build the certificate chain: " + sec_text(long(::GetLastError()));
		else {
			std::wstring wname(ep_.host.begin(), ep_.host.end());
			SSL_EXTRA_CERT_CHAIN_POLICY_PARA sp{}; sp.cbSize = sizeof sp; sp.dwAuthType = AUTHTYPE_SERVER; sp.pwszServerName = &wname[0];
			sp.fdwChecks = ca_store ? SECURITY_FLAG_IGNORE_UNKNOWN_CA : 0;   // the root is checked against the CA file below
			CERT_CHAIN_POLICY_PARA pp{}; pp.cbSize = sizeof pp; pp.pvExtraPolicyPara = &sp;
			CERT_CHAIN_POLICY_STATUS ps{}; ps.cbSize = sizeof ps;
			// the chain's own status first: Wine's policy check, for one, lets an incomplete chain through.
			// Unknown revocation status is accepted (no revocation checking is asked for); an untrusted root
			// only with a CA file (the root is then checked against the file below).
			const DWORD bad = chain->TrustStatus.dwErrorStatus & ~DWORD(CERT_TRUST_REVOCATION_STATUS_UNKNOWN | CERT_TRUST_IS_OFFLINE_REVOCATION |
			                                                            (ca_store ? CERT_TRUST_IS_UNTRUSTED_ROOT : 0));
			if (bad) err = chain_text(bad);
			else if (!::CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &pp, &ps)) err = "certificate policy check failed: " + sec_text(long(::GetLastError()));
			else if (ps.dwError) err = policy_text(long(ps.dwError));
			else if (ca_store) {
				const CERT_SIMPLE_CHAIN *sc = chain->cChain ? chain->rgpChain[0] : nullptr;
				PCCERT_CONTEXT top = sc && sc->cElement ? sc->rgpElement[sc->cElement - 1]->pCertContext : nullptr;
				PCCERT_CONTEXT found = top ? ::CertFindCertificateInStore(ca_store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_EXISTING, top, nullptr) : nullptr;
				if (found) { ::CertFreeCertificateContext(found); ok = true; }
				else err = "the certificate does not chain to a certificate in " + ca;
			} else ok = true;
			::CertFreeCertificateChain(chain);
		}
		if (ca_store) { ::CertCloseStore(extra, 0); ::CertCloseStore(ca_store, 0); }
		::CertFreeCertificateContext(rc);
		return ok;
	}
	bool tls_handshake(const TlsOptions &opt, int timeout_s, double first_byte_s, std::string &err, ConnFail &w)
	{
		host_w_ = ep_.host;
		SCHANNEL_CRED sc{};
		sc.dwVersion = SCHANNEL_CRED_VERSION;
		sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
		sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS;
		TimeStamp exp;
		SECURITY_STATUS st = ::AcquireCredentialsHandleA(nullptr, const_cast<SEC_CHAR *>(UNISP_NAME_A), SECPKG_CRED_OUTBOUND, nullptr, &sc, nullptr, nullptr, &cred_, &exp);
		if (st != SEC_E_OK) { w = ConnFail::Hard; err = "TLS (Schannel): cannot get credentials: " + sec_text(st); return false; }
		have_cred_ = true;
		sock::ssize last = 1;
		st = handshake_loop(true, now_s() + timeout_s, first_byte_s, last);
		if (st != SEC_E_OK) { classify(last, first_byte_s, w, err, last <= 0 ? (last == 0 ? "the server closed the connection" : "no answer (timed out)") : sec_text(st)); return false; }
		if (!opt.insecure) {
			std::string why;
			if (!verify_cert(opt, why)) {
				w = ConnFail::Hard;
				err = "certificate verification failed for " + ep_.url() + ": " + why + "." + detail::verify_advice();
				return false;
			}
		}
		::QueryContextAttributesA(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_);
		if (sizes_.cbMaximumMessage == 0) { w = ConnFail::Hard; err = ep_.url() + ": TLS: no stream sizes"; return false; }
		return true;
	}
	bool tls_send(const uint8_t *p, size_t n)
	{
		std::string rec;
		size_t o = 0;
		while (o < n) {
			const size_t k = std::min<size_t>(n - o, sizes_.cbMaximumMessage);
			rec.assign(sizes_.cbHeader + k + sizes_.cbTrailer, '\0');
			std::memcpy(&rec[sizes_.cbHeader], p + o, k);
			SecBuffer b[4];
			b[0].BufferType = SECBUFFER_STREAM_HEADER; b[0].pvBuffer = &rec[0]; b[0].cbBuffer = sizes_.cbHeader;
			b[1].BufferType = SECBUFFER_DATA; b[1].pvBuffer = &rec[sizes_.cbHeader]; b[1].cbBuffer = ULONG(k);
			b[2].BufferType = SECBUFFER_STREAM_TRAILER; b[2].pvBuffer = &rec[sizes_.cbHeader + k]; b[2].cbBuffer = sizes_.cbTrailer;
			b[3].BufferType = SECBUFFER_EMPTY; b[3].pvBuffer = nullptr; b[3].cbBuffer = 0;
			SecBufferDesc d{SECBUFFER_VERSION, 4, b};
			const SECURITY_STATUS st = ::EncryptMessage(&ctx_, 0, &d, 0);
			if (st != SEC_E_OK) { err_ = "TLS encrypt: " + sec_text(st); return false; }
			if (!raw_send(reinterpret_cast<const uint8_t *>(rec.data()), b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer)) return false;
			o += k;
		}
		return true;
	}
	sock::ssize tls_recv(uint8_t *p, size_t n)
	{
		for (;;) {
			if (plain_off_ < plain_.size()) {
				const size_t k = std::min(n, plain_.size() - plain_off_);
				std::memcpy(p, plain_.data() + plain_off_, k);
				plain_off_ += k;
				if (plain_off_ == plain_.size()) { plain_.clear(); plain_off_ = 0; }
				return sock::ssize(k);
			}
			if (!in_.empty()) {
				SecBuffer b[4];
				b[0].BufferType = SECBUFFER_DATA; b[0].pvBuffer = &in_[0]; b[0].cbBuffer = ULONG(in_.size());
				for (int i = 1; i < 4; i++) { b[i].BufferType = SECBUFFER_EMPTY; b[i].pvBuffer = nullptr; b[i].cbBuffer = 0; }
				SecBufferDesc d{SECBUFFER_VERSION, 4, b};
				const SECURITY_STATUS st = ::DecryptMessage(&ctx_, &d, 0, nullptr);
				if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE || st == SEC_I_CONTEXT_EXPIRED) {
					std::string extra;
					for (int i = 1; i < 4; i++) {
						if (b[i].BufferType == SECBUFFER_DATA && b[i].cbBuffer) plain_.append(static_cast<const char *>(b[i].pvBuffer), b[i].cbBuffer);
						if (b[i].BufferType == SECBUFFER_EXTRA && b[i].cbBuffer) extra = in_.substr(in_.size() - b[i].cbBuffer);
					}
					in_ = extra;
					if (st == SEC_I_CONTEXT_EXPIRED) { if (plain_.empty()) return 0; continue; }
					if (st == SEC_I_RENEGOTIATE) {   // TLS 1.3 tickets / a renegotiation: back into the handshake with what is left
						sock::ssize last = 1;
						const SECURITY_STATUS hs = handshake_loop(false, now_s() + 10, 0, last);
						if (hs != SEC_E_OK) { err_ = "TLS renegotiation: " + sec_text(hs); return -1; }
					}
					continue;
				}
				if (st != SEC_E_INCOMPLETE_MESSAGE) { err_ = "TLS decrypt: " + sec_text(st); return -1; }
			}
			uint8_t buf[16384];
			const sock::ssize r = raw_recv(buf, sizeof buf, 0);
			if (r <= 0) return r;
			in_.append(reinterpret_cast<char *>(buf), size_t(r));
		}
	}
#else
	void tls_free() {}
	bool tls_handshake(const TlsOptions &, int, double, std::string &err, ConnFail &w) { w = ConnFail::Next; err = "no TLS support"; return false; }
	bool tls_send(const uint8_t *, size_t) { err_ = "no TLS support"; return false; }
	sock::ssize tls_recv(uint8_t *, size_t) { err_ = "no TLS support"; return -1; }
#endif
};

}  // namespace atmos
