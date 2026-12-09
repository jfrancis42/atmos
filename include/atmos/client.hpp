// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/client.hpp — a small blocking client for atmos-server 2.x. std-only, header-only. One Client = one
// station on the simulated frequency. It registers over the REST API (POST /api/stations), carries its
// audio over a WebSocket (the ws_url the registration returns) and RECONNECTS BY ITSELF after any kind of
// disconnect: a frequency change, a band restart, the server being restarted, the network dropping.
// Builds on Linux and on Windows (Winsock 2; MinGW-w64 or MSVC): link with ws2_32 (-lws2_32). There it
// defines NOMINMAX and WIN32_LEAN_AND_MEAN before <winsock2.h> unless already defined.
//
//   atmos::Client c;
//   atmos::Registration r; r.call = "W0AAA"; r.lat = 39.74; r.lon = -104.99;
//   std::string err;
//   if (!c.connect("ws://atmos.example:8080", r, err)) { ... }   // also "http://host:8080", "host:8080", "host"
//   std::vector<int16_t> rx, tx(c.block());
//   while (c.recv_audio(rx)) {              // one block of what this station hears, every block period
//       fill tx (zeros when not transmitting);
//       c.send_audio(tx.data(), tx.size(), keyed);   // answer every received block with one TX block
//   }
//   // recv_audio() returns false only when the client is finished: abort(), close(), reconnect turned off
//   // (set_reconnect(false)) and the connection lost, or the server refusing the station for good (400/401).
//
// LOCKSTEP. The server owns the clock: it sends one RX block every block period (block / 9600 s). A client
// that answers every RX block with exactly one TX block is locked to that clock and never drifts.
//
// RECONNECT. When the audio connection drops, recv_audio() does not return: it waits (0.5 s, doubling to
// 10 s, +-25 % jitter), asks REST whether the station still exists (GET /api/stations/{id}), registers it
// again with the same settings if not, reads the current centre frequency, reopens the WebSocket, and
// returns the next block. on_event (called on the thread inside recv_audio) and state_text() (any thread)
// say what is happening, e.g. "reconnecting in 0.5 s (frequency changed to 7185.0 kHz)".
//
// Status: the server pushes a "status" event every few seconds; the latest is last_status() and
// status_count() counts them. Station settings change with update() (PATCH /api/stations/{id}).
#pragma once
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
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
#include "atmos/ws.hpp"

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
inline int shutdown_both(handle h) { return ::shutdown(h, SD_BOTH); }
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
inline int shutdown_both(handle h) { return ::shutdown(h, SHUT_RDWR); }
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
		j.set("call", call).set("lat", lat).set("lon", lon).set("noise", noise).set("keying", keying).set("interference", interference);
		if (tx_w >= 0) j.set("tx_w", tx_w);
		if (!antenna.is_null()) j.set("antenna", antenna);
		return j;
	}
};

// One HTTP/1.1 exchange (Connection: close). status 0 = no answer (err says why).
struct HttpResult { int status = 0; std::string body; Json json; std::string err; };

namespace detail {
// "ws://h:p/x", "http://h:p", "h:p", "h", "[::1]:p" -> host, port (default 8080)
inline bool parse_server(const std::string &in, std::string &host, int &port, std::string &err)
{
	std::string s = in;
	for (const char *pre : {"ws://", "http://"}) if (s.compare(0, std::strlen(pre), pre) == 0) s = s.substr(std::strlen(pre));
	if (s.compare(0, 6, "wss://") == 0 || s.compare(0, 8, "https://") == 0) { err = "TLS (wss://, https://) is not supported by this client: use ws:// or a local TLS proxy"; return false; }
	const size_t slash = s.find('/');
	if (slash != std::string::npos) s = s.substr(0, slash);
	port = proto::kDefaultPort;
	if (!s.empty() && s[0] == '[') {
		const size_t e = s.find(']');
		if (e == std::string::npos) { err = "bad address " + in; return false; }
		host = s.substr(1, e - 1);
		if (e + 1 < s.size() && s[e + 1] == ':') port = std::atoi(s.c_str() + e + 2);
	} else {
		const size_t c = s.find(':');
		host = s.substr(0, c);
		if (c != std::string::npos) port = std::atoi(s.c_str() + c + 1);
	}
	if (host.empty() || port <= 0 || port > 65535) { err = "bad server address '" + in + "' (ws://host:8080, host:port or host)"; return false; }
	return true;
}
inline sock::handle tcp_connect(const std::string &host, int port, int timeout_s, std::string &err)
{
	if (!sock::startup()) { err = "Winsock startup failed"; return sock::kInvalid; }
	addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
	addrinfo *res = nullptr;
	const int gai = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
	if (gai != 0 || !res) { err = "cannot resolve " + host; return sock::kInvalid; }
	sock::handle fd = sock::kInvalid;
	std::string why;
	for (addrinfo *a = res; a; a = a->ai_next) {
		fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
		if (fd == sock::kInvalid) continue;
		if (sock::connect(fd, a) == 0) break;
		why = sock::last_error();
		sock::close(fd); fd = sock::kInvalid;
	}
	::freeaddrinfo(res);
	if (fd == sock::kInvalid) { err = "cannot connect to " + host + ":" + std::to_string(port) + (why.empty() ? "" : ": " + why); return fd; }
	sock::set_nodelay(fd);
	sock::set_rcvtimeo(fd, timeout_s);
	return fd;
}
inline bool send_all(sock::handle fd, const std::string &s)
{
	size_t o = 0;
	while (o < s.size()) {
		const sock::ssize w = sock::send(fd, reinterpret_cast<const uint8_t *>(s.data()) + o, s.size() - o, sock::kNoSignal);
		if (w < 0 && sock::interrupted()) continue;
		if (w <= 0) return false;
		o += size_t(w);
	}
	return true;
}
}  // namespace detail

// A blocking HTTP/1.1 request to atmos-server (JSON in, JSON out). Used by Client; usable on its own.
inline HttpResult http_request(const std::string &host, int port, const std::string &method, const std::string &path, const Json *body,
                               const std::vector<std::pair<std::string, std::string>> &headers = {}, int timeout_s = 10)
{
	HttpResult r;
	sock::handle fd = detail::tcp_connect(host, port, timeout_s, r.err);
	if (fd == sock::kInvalid) return r;
	const std::string b = body ? body->dump() : std::string();
	std::string q = method + " " + path + " HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) + "\r\nAccept: application/json\r\nConnection: close\r\n";
	for (auto &h : headers) q += h.first + ": " + h.second + "\r\n";
	if (body) q += "Content-Type: application/json\r\nContent-Length: " + std::to_string(b.size()) + "\r\n";
	q += "\r\n" + b;
	if (!detail::send_all(fd, q)) { r.err = "send: " + sock::last_error(); sock::close(fd); return r; }
	std::string in;
	uint8_t buf[16384];
	for (;;) {
		const sock::ssize n = sock::recv(fd, buf, sizeof buf);
		if (n < 0 && sock::interrupted()) continue;
		if (n <= 0) break;
		in.append(reinterpret_cast<char *>(buf), size_t(n));
		if (in.size() > (8u << 20)) break;
	}
	sock::close(fd);
	const size_t he = in.find("\r\n\r\n");
	if (in.compare(0, 5, "HTTP/") != 0 || he == std::string::npos) { r.err = in.empty() ? "no answer from the server" : "not an HTTP answer"; return r; }
	r.status = std::atoi(in.c_str() + in.find(' ') + 1);
	r.body = in.substr(he + 4);
	try { if (!r.body.empty()) r.json = Json::parse(r.body); } catch (...) {}
	if (r.status >= 400) r.err = r.json["error"].string_or("HTTP " + std::to_string(r.status));
	return r;
}

class Client {
public:
	enum class State { Idle, Connected, Reconnecting, Closed };
	struct Event {
		enum Kind { Connected, Disconnected, Reconnecting, Reregistered, FrequencyChanged, Failed } kind;
		std::string message;   // human-readable
		double centre_khz = 0;   // the centre in force (or announced)
		int close_code = 0;      // Disconnected: the WebSocket close code (0: the connection was lost)
	};
	std::function<void(const Event &)> on_event;   // called on the thread running recv_audio()

	Client() = default;
	Client(const Client &) = delete;
	Client &operator=(const Client &) = delete;
	~Client() { drop_ws(); }

	void set_reconnect(bool on) { reconnect_ = on; }
	void set_station_password(const std::string &p) { station_password_ = p; }   // a server run with --station-password
	void set_tx_password(const std::string &p) { tx_password_ = p; }             // a server run with --tx-password (else receive-only there)
	// false when the server registered this station receive-only (it runs with --tx-password, and none or no
	// login was sent): keying and audio are ignored. True with servers older than 2.0.2 (they do not say).
	bool tx_allowed() const { return welcome_["tx_allowed"].bool_or(true); }

	// Register and open the audio connection. False (err) if the server cannot be reached or refuses the
	// station; no retry here (the caller decides): reconnecting is for connections that were up.
	bool connect(const std::string &server, const Registration &reg, std::string &err, int timeout_s = 10)
	{
		if (!detail::parse_server(server, host_, port_, err)) return false;
		reg_ = reg; timeout_s_ = timeout_s; aborted_ = false;
		if (!do_register(err) || !open_ws(err)) { set_state(State::Closed, err); return false; }
		set_state(State::Connected, "connected");
		return true;
	}
	// The 1.x signature (host + port) still works.
	bool connect(const std::string &host, int port, const Registration &reg, std::string &err, int timeout_s = 10)
	{
		const bool v6 = host.find(':') != std::string::npos;
		return connect((v6 ? "[" + host + "]" : host) + ":" + std::to_string(port), reg, err, timeout_s);
	}

	// One block of RX audio. Reconnects on its own (see the top of this file).
	bool recv_audio(std::vector<int16_t> &rx, uint64_t *seq = nullptr, uint32_t *flags = nullptr)
	{
		for (;;) {
			if (aborted_) { last_err_ = "aborted"; return false; }
			if (fd_ != sock::kInvalid) {
				uint8_t op; std::string payload;
				if (read_message(op, payload)) {
					if (op == ws::Binary) {
						uint64_t sq; uint32_t fl;
						if (!proto::parse_audio(payload, sq, fl, rx)) { lost("malformed audio from the server", 0); continue; }
						if (seq) *seq = sq;
						if (flags) *flags = fl;
						return true;
					}
					continue;   // events handled in read_message
				}
			}
			if (aborted_) { last_err_ = "aborted"; return false; }
			if (!reconnect_ || fatal_) { set_state(State::Closed, last_err_); return false; }
			if (!reconnect_loop()) { set_state(State::Closed, last_err_); return false; }
		}
	}

	// Answer every received block with one. Never fails while reconnecting is on (a lost connection is
	// noticed by the next recv_audio()).
	bool send_audio(const int16_t *s, size_t n, bool ptt)
	{
		if (fd_ == sock::kInvalid) return reconnect_ && !aborted_ && !fatal_;
		std::string f;
		ws::encode(f, ws::Binary, proto::audio_payload(seq_++, ptt ? proto::kFlagPtt : 0u, s, n), mask_key());
		if (!detail::send_all(fd_, f)) { lost("send: " + sock::last_error(), 0); return reconnect_ && !aborted_; }
		return true;
	}

	// PATCH /api/stations/{id}: tx_w, antenna, lat+lon, noise, keying, interference. Remembered for re-registration.
	bool update(const Json &changes, std::string &err)
	{
		HttpResult r = http_request(host_, port_, "PATCH", "/api/stations/" + std::to_string(id_), &changes, {{"X-Atmos-Station-Token", token_}}, timeout_s_);
		if (r.status != 200) { err = r.err; return false; }
		const Json &j = r.json;
		if (j.has("lat")) { reg_.lat = j["lat"].number_or(reg_.lat); reg_.lon = j["lon"].number_or(reg_.lon); }
		reg_.noise = j["noise"].string_or(reg_.noise); reg_.tx_w = j["tx_w"].number_or(reg_.tx_w); reg_.keying = j["keying"].string_or(reg_.keying);
		reg_.interference = j["interference"].bool_or(reg_.interference);
		if (j.has("antenna")) reg_.antenna = j["antenna"];
		return true;
	}

	// Thread-safe: make a blocked recv_audio() return false soon (within a second).
	void abort()
	{
		aborted_ = true;
		std::lock_guard<std::mutex> lk(fd_mu_);
		if (fd_ != sock::kInvalid) sock::shutdown_both(fd_);
	}

	// Leave: close the audio connection and delete the station.
	void close()
	{
		reconnect_ = false;
		if (fd_ != sock::kInvalid) {
			std::string f; ws::encode_close(f, ws::kNormal, "bye", mask_key());
			detail::send_all(fd_, f);
		}
		drop_ws();
		if (id_ >= 0 && !token_.empty()) http_request(host_, port_, "DELETE", "/api/stations/" + std::to_string(id_), nullptr, {{"X-Atmos-Station-Token", token_}}, 3);
		id_ = -1;
		set_state(State::Closed, "closed");
	}

	int block() const { return block_; }
	int id() const { return id_; }
	const std::string &token() const { return token_; }
	double centre_khz() const { return centre_khz_.load(); }
	const Json &welcome() const { return welcome_; }      // the WebSocket's "welcome" event (rate, block, centre_khz, ...)
	const Json &registration() const { return reg_json_; }   // the POST /api/stations answer
	const Json &last_status() const { return status_; }
	long status_count() const { return status_count_; }
	long reconnects() const { return reconnects_; }
	const std::string &last_error() const { return last_err_; }
	State state() const { return state_.load(); }
	std::string state_text() const { std::lock_guard<std::mutex> lk(text_mu_); return state_text_; }
	const std::string &host() const { return host_; }
	int port() const { return port_; }

private:
	std::string host_;
	int port_ = proto::kDefaultPort, timeout_s_ = 10;
	Registration reg_;
	std::string station_password_, tx_password_;
	std::mutex fd_mu_;
	sock::handle fd_ = sock::kInvalid;
	ws::Parser parser_{false};
	int block_ = 192, id_ = -1;
	std::string token_, ws_url_;
	uint64_t seq_ = 0;
	Json welcome_, status_, reg_json_;
	long status_count_ = 0, reconnects_ = 0;
	std::string last_err_;
	std::atomic<bool> aborted_{false}, reconnect_{true};
	bool fatal_ = false;
	std::atomic<double> centre_khz_{0};
	std::atomic<State> state_{State::Idle};
	mutable std::mutex text_mu_;
	std::string state_text_ = "not connected";
	// why the last connection ended
	int last_code_ = 0;
	std::string last_reason_;
	double announced_khz_ = 0;
	std::mt19937 rng_{std::random_device{}()};

	uint32_t mask_key() { uint32_t k = 0; while (k == 0) k = uint32_t(rng_()); return k; }
	void set_state(State s, const std::string &text) { state_ = s; std::lock_guard<std::mutex> lk(text_mu_); state_text_ = text; }
	void emit(Event::Kind k, const std::string &m, int code = 0)
	{
		if (on_event) { Event e; e.kind = k; e.message = m; e.centre_khz = centre_khz_.load(); e.close_code = code; on_event(e); }
	}
	void drop_ws()
	{
		std::lock_guard<std::mutex> lk(fd_mu_);
		if (fd_ != sock::kInvalid) { sock::close(fd_); fd_ = sock::kInvalid; }
	}
	void lost(const std::string &why, int code)
	{
		drop_ws();
		last_err_ = why; last_code_ = code;
		set_state(State::Reconnecting, "disconnected: " + why);
		emit(Event::Disconnected, why, code);
	}
	std::vector<std::pair<std::string, std::string>> reg_headers() const
	{
		std::vector<std::pair<std::string, std::string>> h;
		if (!station_password_.empty()) h.push_back({"X-Atmos-Station-Password", station_password_});
		if (!tx_password_.empty()) h.push_back({"X-Atmos-TX-Password", tx_password_});
		return h;
	}
	bool do_register(std::string &err)
	{
		const Json body = reg_.to_json();
		HttpResult r = http_request(host_, port_, "POST", "/api/stations", &body, reg_headers(), timeout_s_);
		if (r.status != 201) {
			err = r.status ? "registration refused (HTTP " + std::to_string(r.status) + "): " + r.err : r.err;
			fatal_ = r.status == 400 || r.status == 401 || r.status == 415;
			return false;
		}
		reg_json_ = r.json;
		id_ = int(r.json["id"].number_or(-1));
		token_ = r.json["token"].string_or("");
		ws_url_ = r.json["ws_url"].string_or("");
		block_ = int(r.json["block"].number_or(192));
		centre_khz_ = r.json["centre_khz"].number_or(0);
		if (id_ < 0 || token_.empty() || ws_url_.empty()) { err = "registration answer is missing id/token/ws_url"; return false; }
		return true;
	}
	bool open_ws(std::string &err)
	{
		sock::handle fd = detail::tcp_connect(host_, port_, timeout_s_, err);
		if (fd == sock::kInvalid) return false;
		std::string key_raw(16, '\0');
		for (auto &ch : key_raw) ch = char(rng_());
		const std::string key = ws::base64(key_raw);
		const std::string q = "GET " + ws_url_ + " HTTP/1.1\r\nHost: " + host_ + ":" + std::to_string(port_) +
		                      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
		if (!detail::send_all(fd, q)) { err = "send: " + sock::last_error(); sock::close(fd); return false; }
		std::string in;
		uint8_t buf[4096];
		size_t he;
		while ((he = in.find("\r\n\r\n")) == std::string::npos) {
			const sock::ssize n = sock::recv(fd, buf, sizeof buf);
			if (n < 0 && sock::interrupted()) continue;
			if (n <= 0 || in.size() > 65536) { err = "WebSocket handshake: no answer"; sock::close(fd); return false; }
			in.append(reinterpret_cast<char *>(buf), size_t(n));
		}
		const int status = in.compare(0, 5, "HTTP/") == 0 ? std::atoi(in.c_str() + in.find(' ') + 1) : 0;
		if (status != 101) {
			std::string body = in.substr(he + 4);
			Json j; try { j = Json::parse(body); } catch (...) {}
			err = "WebSocket refused (HTTP " + std::to_string(status) + "): " + j["error"].string_or(body.substr(0, 200));
			sock::close(fd);
			return false;
		}
		std::string lower = in.substr(0, he);
		for (auto &ch : lower) ch = char(std::tolower(static_cast<unsigned char>(ch)));
		std::string want = ws::accept_key(key), wl = want;
		for (auto &ch : wl) ch = char(std::tolower(static_cast<unsigned char>(ch)));
		if (lower.find("sec-websocket-accept: " + wl) == std::string::npos) { err = "WebSocket handshake: bad Sec-WebSocket-Accept"; sock::close(fd); return false; }
		// the server sends audio every block and pings every 10 s: 15 s of silence means the link is dead
		sock::set_rcvtimeo(fd, 15);
		parser_.reset();
		const std::string left = in.substr(he + 4);
		if (!left.empty()) parser_.feed(left.data(), left.size());
		{ std::lock_guard<std::mutex> lk(fd_mu_); fd_ = fd; }
		if (aborted_) { drop_ws(); err = "aborted"; return false; }
		// wait for the welcome event (the first message)
		uint8_t op; std::string payload;
		welcome_ = Json();
		while (welcome_.is_null()) {
			if (!read_message(op, payload)) { err = "no welcome from the server: " + last_err_; drop_ws(); return false; }
			if (op == ws::Binary) break;   // tolerate a server that sends audio first
		}
		return true;
	}

	// Read one message off the WebSocket; text events are handled here. False when the connection ended
	// (lost() was called).
	bool read_message(uint8_t &op, std::string &payload)
	{
		for (;;) {
			while (parser_.next(op, payload)) {
				if (op == ws::Ping) { std::string f; ws::encode(f, ws::Pong, payload, mask_key()); detail::send_all(fd_, f); continue; }
				if (op == ws::Pong) continue;
				if (op == ws::Close) {
					uint16_t code; std::string why;
					ws::decode_close(payload, code, why);
					std::string f; ws::encode_close(f, code == ws::kNoStatus ? uint16_t(ws::kNormal) : code, "", mask_key());
					detail::send_all(fd_, f);
					last_reason_ = why;
					lost(close_text(code, why), code);
					return false;
				}
				if (op == ws::Text) { handle_event(payload); if (welcome_.is_null()) continue; return true; }
				return true;
			}
			if (parser_.error_code) {
				std::string f; ws::encode_close(f, parser_.error_code, parser_.error, mask_key());
				detail::send_all(fd_, f);
				lost("protocol error from the server: " + parser_.error, 0);
				return false;
			}
			uint8_t buf[16384];
			sock::handle fd;
			{ std::lock_guard<std::mutex> lk(fd_mu_); fd = fd_; }
			if (fd == sock::kInvalid) return false;
			const sock::ssize n = sock::recv(fd, buf, sizeof buf);
			if (n < 0 && sock::interrupted()) continue;
			if (n == 0) { lost("the server closed the connection", 0); return false; }
			if (n < 0) { lost(aborted_ ? "aborted" : "connection lost: " + sock::last_error(), 0); return false; }
			parser_.feed(buf, size_t(n));
		}
	}
	void handle_event(const std::string &text)
	{
		Json j;
		try { j = Json::parse(text); } catch (...) { return; }
		const std::string type = j["type"].string_or("");
		if (type == "welcome") {
			welcome_ = j;
			block_ = int(j["block"].number_or(block_));
			centre_khz_ = j["centre_khz"].number_or(centre_khz_.load());
		} else if (type == "status") {
			status_ = j; status_count_++;
		} else if (type == "closing") {
			announced_khz_ = j["centre_khz"].number_or(0);
			last_reason_ = j["message"].string_or("");
		}
	}
	std::string close_text(uint16_t code, const std::string &why) const
	{
		char k[64] = "";
		if (announced_khz_ > 0) std::snprintf(k, sizeof k, "%.1f kHz", announced_khz_);
		switch (code) {
			case ws::kFrequencyChanged: return std::string("frequency changed to ") + k;
			case ws::kBandRestart: return std::string("band restart on ") + k;
			case ws::kGoingAway: return "server shutting down";
			case ws::kStationRemoved: return "station removed by the server";
			case ws::kReplaced: return "replaced by another connection for this station";
			case ws::kTooSlow: return "too slow reading audio";
			case ws::kIdle: return "idle timeout";
			default: return "closed (" + std::to_string(code) + (why.empty() ? "" : " " + why) + ")";
		}
	}
	// Sleep in short slices so abort() is honoured.
	bool nap(double s)
	{
		const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(long(s * 1000));
		while (std::chrono::steady_clock::now() < end) {
			if (aborted_) return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		return !aborted_;
	}
	bool reconnect_loop()
	{
		const std::string why = last_err_;
		const double before = centre_khz_.load();
		double delay = 0.5;
		std::uniform_real_distribution<double> jit(0.75, 1.25);
		for (int attempt = 1;; attempt++) {
			const double d = delay * jit(rng_);
			char t[256];
			std::snprintf(t, sizeof t, "reconnecting in %.1f s (%s)", d, why.c_str());
			set_state(State::Reconnecting, t);
			emit(Event::Reconnecting, t);
			if (!nap(d)) return false;
			delay = std::min(10.0, delay * 2);
			std::string err;
			// does the station still exist? (a frequency change keeps it; a band restart or a new server does not)
			HttpResult r = http_request(host_, port_, "GET", "/api/stations/" + std::to_string(id_), nullptr, {{"X-Atmos-Station-Token", token_}}, timeout_s_);
			if (r.status == 200) centre_khz_ = r.json["centre_khz"].number_or(centre_khz_.load());
			else if (r.status == 404 || r.status == 401) {
				fatal_ = false;
				if (!do_register(err)) {
					if (fatal_) { last_err_ = err; emit(Event::Failed, err); return false; }
					last_err_ = err; continue;
				}
				emit(Event::Reregistered, "registered again as id " + std::to_string(id_));
			} else { last_err_ = r.err.empty() ? "HTTP " + std::to_string(r.status) : r.err; continue; }
			if (!open_ws(err)) { last_err_ = err; continue; }
			reconnects_++;
			char m[160];
			std::snprintf(m, sizeof m, "connected on %.1f kHz", centre_khz_.load());
			set_state(State::Connected, m);
			if (std::fabs(centre_khz_.load() - before) > 0.01) {
				char f[160]; std::snprintf(f, sizeof f, "frequency changed from %.1f to %.1f kHz", before, centre_khz_.load());
				emit(Event::FrequencyChanged, f);
			}
			emit(Event::Connected, m);
			return true;
		}
	}
};

}  // namespace atmos
