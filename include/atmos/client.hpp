// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/client.hpp — a small blocking client for atmos-server (flavor 2). POSIX sockets, std-only,
// header-only. One Client = one station on the simulated frequency. Also builds on Windows (Winsock 2;
// MinGW-w64 or MSVC): link with ws2_32 (-lws2_32). There it defines NOMINMAX and WIN32_LEAN_AND_MEAN
// before <winsock2.h> unless already defined, and #undefs wingdi.h's ERROR macro (it would clash with
// proto::ERROR): include this header before anything that needs ERROR, or define NOGDI.
//
//   atmos::Client c;
//   atmos::Registration r; r.call = "W0AAA"; r.lat = 39.74; r.lon = -104.99;
//   std::string err;
//   if (!c.connect("127.0.0.1", 7373, r, err)) { ... }
//   std::vector<int16_t> rx, tx(c.block());
//   while (c.recv_audio(rx)) {              // one block of what this station hears, every block period
//       fill tx (zeros when not transmitting);
//       c.send_audio(tx.data(), tx.size(), keyed);   // answer every received block with one TX block
//   }
//
// LOCKSTEP. The server owns the clock: it sends one RX block every block period (block / 9600 s). A client
// that answers every RX block with exactly one TX block is locked to that clock and never drifts. A client
// driven by its own sound card instead should send a couple of blocks ahead and keep its rate matched; the
// server pads underruns with silence and drops overruns, and says so in the AUDIO flags.
//
// STATUS and other control messages arrive in-band and are handled inside recv_audio(); the latest STATUS
// is in last_status() (and status_count() counts them).
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstring>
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
#ifdef ERROR
#undef ERROR      // wingdi.h's ERROR (0) would clash with proto::ERROR
#endif
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include "atmos/json.hpp"
#include "atmos/proto.hpp"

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
inline std::string last_error()
{
	const int e = ::WSAGetLastError();
	char buf[256] = {0};
	if (!::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(e), 0, buf, sizeof buf, nullptr))
		return "Winsock error " + std::to_string(e);
	std::string s(buf);
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
	return s + " (" + std::to_string(e) + ")";
}
inline int set_nodelay(handle h) { int one = 1; return ::setsockopt(h, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof one); }
inline int set_rcvtimeo(handle h, int seconds) { DWORD ms = DWORD(seconds) * 1000; return ::setsockopt(h, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ms), sizeof ms); }
inline ssize send(handle h, const uint8_t *p, size_t n, int flags) { return ::send(h, reinterpret_cast<const char *>(p), int(n), flags); }
inline ssize recv(handle h, uint8_t *p, size_t n) { return ::recv(h, reinterpret_cast<char *>(p), int(n), 0); }
inline int connect(handle h, const addrinfo *a) { return ::connect(h, a->ai_addr, int(a->ai_addrlen)); }
#else
using handle = int;
using ssize = ssize_t;
constexpr handle kInvalid = -1;
constexpr int kNoSignal = MSG_NOSIGNAL;
inline bool startup() { return true; }
inline int close(handle h) { return ::close(h); }
inline bool interrupted() { return errno == EINTR; }
inline std::string last_error() { return std::strerror(errno); }
inline int set_nodelay(handle h) { int one = 1; return ::setsockopt(h, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
inline int set_rcvtimeo(handle h, int seconds) { timeval tv{}; tv.tv_sec = seconds; return ::setsockopt(h, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); }
inline ssize send(handle h, const uint8_t *p, size_t n, int flags) { return ::send(h, p, n, flags); }
inline ssize recv(handle h, uint8_t *p, size_t n) { return ::recv(h, p, n, 0); }
inline int connect(handle h, const addrinfo *a) { return ::connect(h, a->ai_addr, a->ai_addrlen); }
#endif
}  // namespace sock

struct Registration {
	std::string call = "N0CALL";
	double lat = 0, lon = 0;
	std::string noise = "residential";     // business | residential | rural | quiet
	std::string keying = "vox";             // vox: PTT flag OR audio above the threshold; ptt: the flag only
	double tx_w = 100;                      // < 0 => server default (100 W)
	Json antenna;                           // null => server default (dipole at 10 m); else {"type":"dipole","height_m":10,...}
	bool interference = true;               // site interference (PLC comb, carriers) from the noise category
	Json to_json() const {
		Json j = Json::object();
		j.set("proto", int(proto::kVersion)).set("call", call).set("lat", lat).set("lon", lon).set("noise", noise)
		 .set("rate", proto::kRate).set("keying", keying).set("interference", interference);
		if (tx_w >= 0) j.set("tx_w", tx_w);
		if (!antenna.is_null()) j.set("antenna", antenna);
		return j;
	}
};

class Client {
public:
	Client() = default;
	Client(const Client &) = delete;
	Client &operator=(const Client &) = delete;
	~Client() { close(); }

	// Connect and register. On failure returns false with a reason in err (a server ERROR is reported verbatim).
	bool connect(const std::string &host, int port, const Registration &reg, std::string &err, int timeout_s = 10)
	{
		close();
		if (!sock::startup()) { err = "Winsock initialisation (WSAStartup) failed"; return false; }
		addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
		addrinfo *res = nullptr;
		const int gai = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
		if (gai != 0) { err = std::string("resolve ") + host + ": " + gai_strerror(gai); return false; }
		std::string why;
		for (addrinfo *a = res; a; a = a->ai_next) {
			fd_ = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
			if (fd_ == sock::kInvalid) { why = sock::last_error(); continue; }
			if (sock::connect(fd_, a) == 0) break;
			why = sock::last_error();   // before close() can change errno
			sock::close(fd_); fd_ = sock::kInvalid;
		}
		::freeaddrinfo(res);
		if (fd_ == sock::kInvalid) { err = "connect " + host + ":" + std::to_string(port) + ": " + why; return false; }
		sock::set_nodelay(fd_);
		sock::set_rcvtimeo(fd_, timeout_s);
		std::vector<uint8_t> out;
		proto::frame(out, proto::HELLO, reg.to_json().dump());
		if (!write_all(out.data(), out.size())) { err = "send HELLO failed"; close(); return false; }
		proto::MsgType t; std::vector<uint8_t> p;
		while (read_frame(t, p)) {
			if (t == proto::WELCOME) {
				try { welcome_ = Json::parse(std::string(p.begin(), p.end())); } catch (const std::exception &e) { err = e.what(); close(); return false; }
				block_ = int(welcome_["block"].number_or(192));
				id_ = int(welcome_["id"].number_or(-1));
				sock::set_rcvtimeo(fd_, 30);
				return true;
			}
			if (t == proto::ERROR) { err = "server: " + std::string(p.begin(), p.end()); close(); return false; }
		}
		err = "no WELCOME from server (" + last_err_ + ")";
		close();
		return false;
	}

	// Block until the next AUDIO block arrives (control messages are processed on the way). false on disconnect.
	bool recv_audio(std::vector<int16_t> &rx, uint64_t *seq = nullptr, uint32_t *flags = nullptr)
	{
		proto::MsgType t; std::vector<uint8_t> p;
		while (read_frame(t, p)) {
			switch (t) {
				case proto::AUDIO: {
					uint64_t s; uint32_t f;
					if (!proto::parse_audio(p, s, f, rx)) { last_err_ = "malformed AUDIO"; return false; }
					last_seq_ = s;
					if (seq) *seq = s;
					if (flags) *flags = f;
					return true;
				}
				case proto::STATUS:
					try { status_ = Json::parse(std::string(p.begin(), p.end())); status_count_++; } catch (...) {}
					break;
				case proto::PING: { std::vector<uint8_t> o; proto::frame(o, proto::PONG, p.data(), p.size()); write_all(o.data(), o.size()); break; }
				case proto::ERROR: last_err_ = "server: " + std::string(p.begin(), p.end()); return false;
				case proto::BYE: last_err_ = "server said BYE"; return false;
				default: break;   // PONG, unknown: ignore
			}
		}
		return false;
	}

	// Send one TX block (normally exactly block() samples, in answer to the RX block just received).
	bool send_audio(const int16_t *s, size_t n, bool ptt)
	{
		std::vector<uint8_t> o;
		proto::audio_frame(o, last_seq_, ptt ? proto::kFlagPtt : 0u, s, n);
		return write_all(o.data(), o.size());
	}
	bool request_status() { std::vector<uint8_t> o; proto::frame(o, proto::STATUS_REQ, nullptr, 0); return write_all(o.data(), o.size()); }
	bool ping() { std::vector<uint8_t> o; proto::frame(o, proto::PING, nullptr, 0); return write_all(o.data(), o.size()); }

	void close()
	{
		if (fd_ != sock::kInvalid) {
			std::vector<uint8_t> o; proto::frame(o, proto::BYE, nullptr, 0);
			(void)sock::send(fd_, o.data(), o.size(), sock::kNoSignal);
			sock::close(fd_);
		}
		fd_ = sock::kInvalid;
	}

	int block() const { return block_; }
	int id() const { return id_; }
	const Json &welcome() const { return welcome_; }
	const Json &last_status() const { return status_; }
	long status_count() const { return status_count_; }
	const std::string &last_error() const { return last_err_; }
	sock::handle fd() const { return fd_; }   // int on POSIX, SOCKET on Windows

private:
	sock::handle fd_ = sock::kInvalid;
	int block_ = 192, id_ = -1;
	uint64_t last_seq_ = 0;
	Json welcome_, status_;
	long status_count_ = 0;
	std::string last_err_;
	proto::Parser parser_;

	bool write_all(const uint8_t *p, size_t n)
	{
		while (n) {
			const sock::ssize w = sock::send(fd_, p, n, sock::kNoSignal);
			if (w < 0 && sock::interrupted()) continue;
			if (w <= 0) { last_err_ = std::string("send: ") + sock::last_error(); return false; }
			p += w; n -= size_t(w);
		}
		return true;
	}
	bool read_frame(proto::MsgType &t, std::vector<uint8_t> &p)
	{
		if (fd_ == sock::kInvalid) { last_err_ = "not connected"; return false; }
		while (true) {
			if (parser_.next(t, p)) return true;
			if (!parser_.error.empty()) { last_err_ = parser_.error; return false; }
			uint8_t buf[16384];
			const sock::ssize r = sock::recv(fd_, buf, sizeof buf);
			if (r < 0 && sock::interrupted()) continue;
			if (r == 0) { last_err_ = "server closed the connection"; return false; }
			if (r < 0) { last_err_ = std::string("recv: ") + sock::last_error(); return false; }
			parser_.feed(buf, size_t(r));
		}
	}
};

}  // namespace atmos
