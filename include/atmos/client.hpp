// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/client.hpp — a small blocking client for atmos-server (flavor 2). POSIX sockets, std-only,
// header-only. One Client = one station on the simulated frequency.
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
#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>
#include "atmos/json.hpp"
#include "atmos/proto.hpp"

namespace atmos {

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
		addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
		addrinfo *res = nullptr;
		const int gai = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
		if (gai != 0) { err = std::string("resolve ") + host + ": " + gai_strerror(gai); return false; }
		for (addrinfo *a = res; a; a = a->ai_next) {
			fd_ = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
			if (fd_ < 0) continue;
			if (::connect(fd_, a->ai_addr, a->ai_addrlen) == 0) break;
			::close(fd_); fd_ = -1;
		}
		::freeaddrinfo(res);
		if (fd_ < 0) { err = "connect " + host + ":" + std::to_string(port) + ": " + std::strerror(errno); return false; }
		int one = 1; ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		timeval tv{}; tv.tv_sec = timeout_s; ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		std::vector<uint8_t> out;
		proto::frame(out, proto::HELLO, reg.to_json().dump());
		if (!write_all(out.data(), out.size())) { err = "send HELLO failed"; close(); return false; }
		proto::MsgType t; std::vector<uint8_t> p;
		while (read_frame(t, p)) {
			if (t == proto::WELCOME) {
				try { welcome_ = Json::parse(std::string(p.begin(), p.end())); } catch (const std::exception &e) { err = e.what(); close(); return false; }
				block_ = int(welcome_["block"].number_or(192));
				id_ = int(welcome_["id"].number_or(-1));
				tv.tv_sec = 30; ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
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
		if (fd_ >= 0) {
			std::vector<uint8_t> o; proto::frame(o, proto::BYE, nullptr, 0);
			(void)::send(fd_, o.data(), o.size(), MSG_NOSIGNAL);
			::close(fd_);
		}
		fd_ = -1;
	}

	int block() const { return block_; }
	int id() const { return id_; }
	const Json &welcome() const { return welcome_; }
	const Json &last_status() const { return status_; }
	long status_count() const { return status_count_; }
	const std::string &last_error() const { return last_err_; }
	int fd() const { return fd_; }

private:
	int fd_ = -1, block_ = 192, id_ = -1;
	uint64_t last_seq_ = 0;
	Json welcome_, status_;
	long status_count_ = 0;
	std::string last_err_;
	proto::Parser parser_;

	bool write_all(const uint8_t *p, size_t n)
	{
		while (n) {
			const ssize_t w = ::send(fd_, p, n, MSG_NOSIGNAL);
			if (w < 0 && errno == EINTR) continue;
			if (w <= 0) { last_err_ = std::string("send: ") + std::strerror(errno); return false; }
			p += w; n -= size_t(w);
		}
		return true;
	}
	bool read_frame(proto::MsgType &t, std::vector<uint8_t> &p)
	{
		if (fd_ < 0) { last_err_ = "not connected"; return false; }
		while (true) {
			if (parser_.next(t, p)) return true;
			if (!parser_.error.empty()) { last_err_ = parser_.error; return false; }
			uint8_t buf[16384];
			const ssize_t r = ::recv(fd_, buf, sizeof buf, 0);
			if (r < 0 && errno == EINTR) continue;
			if (r == 0) { last_err_ = "server closed the connection"; return false; }
			if (r < 0) { last_err_ = std::string("recv: ") + std::strerror(errno); return false; }
			parser_.feed(buf, size_t(r));
		}
	}
};

}  // namespace atmos
