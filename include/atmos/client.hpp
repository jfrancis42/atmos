// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/client.hpp — a small blocking client for atmos-server 2.x. Header-only. One Client = one station on
// the simulated frequency. It registers over the REST API (POST /api/stations), carries its audio over a
// WebSocket (the ws_url the registration returns) and RECONNECTS BY ITSELF after any kind of disconnect: a
// frequency change, a band restart, the server being restarted, the network dropping.
//
// LINKING. Linux: -lssl -lcrypto (OpenSSL, for https/wss). Windows (MinGW-w64 or MSVC): -lws2_32 -lsecur32
// -lcrypt32 (Winsock and Schannel; MSVC picks them up from #pragmas). Define ATMOS_NO_TLS to build without
// TLS (no OpenSSL needed; https:// refused). On Windows it defines NOMINMAX and WIN32_LEAN_AND_MEAN before
// <winsock2.h> unless already defined. The transport is atmos/net.hpp.
//
//   atmos::Client c;
//   atmos::Registration r; r.call = "W0AAA"; r.lat = 39.74; r.lon = -104.99;
//   std::string err;
//   if (!c.connect("atmos.example.org", r, err)) { ... }   // or "host:port", "https://host", "http://host:8080"
//   if (!c.transport_warning().empty()) show it;            // plain http to another machine (unencrypted)
//   std::vector<int16_t> rx, tx(c.block());
//   while (c.recv_audio(rx)) {              // one block of what this station hears, every block period
//       fill tx (zeros when not transmitting);
//       c.send_audio(tx.data(), tx.size(), keyed);   // answer every received block with one TX block
//   }
//   // recv_audio() returns false only when the client is finished: abort(), close(), reconnect turned off
//   // (set_reconnect(false)) and the connection lost, or the server refusing the station for good (400/401).
//
// SERVER ADDRESS. A bare host is tried as https://host:443, then http://host:80, then http://host:8080;
// host:port as https://host:port, then http://host:port; https://... or http://... (wss://, ws://) only as
// given. The first endpoint that answers GET /api/state as an atmos server is used for everything (REST,
// and the audio WebSocket as wss:// or ws://). Ending up on plain http to another machine sets
// transport_warning() and sends an Event::Warning: the station token and passwords then cross the network
// unencrypted. Certificates are verified (chain and host name); a certificate that fails is a hard error,
// never a reason to fall back to http. set_tls() gives a CA file to trust instead of the system's store
// ($ATMOS_CA_BUNDLE is the default) or turns verification off (insecure). Details: atmos/net.hpp.
//
// LOCKSTEP. The server owns the clock: it sends one RX block every block period (block / 9600 s). A client
// that answers every RX block with exactly one TX block is locked to that clock and never drifts.
//
// RECONNECT. When the audio connection drops, recv_audio() does not return: it waits (0.5 s, doubling to
// 10 s, +-25 % jitter), asks REST whether the station still exists (GET /api/stations/{id}), registers it
// again with the same settings if not, reads the current centre frequency, reopens the WebSocket, and
// returns the next block. It keeps to the endpoint that worked; after 3 attempts in a row with no answer
// at all it tries the whole address list again from the start (the server may have moved between https
// and http). on_event (called on the thread inside recv_audio) and state_text() (any thread) say what is
// happening, e.g. "reconnecting in 0.5 s (frequency changed to 7185.0 kHz)".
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
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "atmos/net.hpp"
#include "atmos/json.hpp"
#include "atmos/proto.hpp"
#include "atmos/ws.hpp"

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
		j.set("call", call).set("lat", lat).set("lon", lon).set("noise", noise).set("keying", keying).set("interference", interference);
		if (tx_w >= 0) j.set("tx_w", tx_w);
		if (!antenna.is_null()) j.set("antenna", antenna);
		return j;
	}
};

// One HTTP/1.1 exchange (Connection: close). status 0 = no answer (err says why; hard = a TLS certificate or
// handshake failure, see atmos/net.hpp).
struct HttpResult { int status = 0; std::string body; Json json; std::string err; std::string headers; bool hard = false; };

namespace detail {
inline std::string lower(std::string s) { for (auto &ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch))); return s; }
// the value of a header in a raw head (lower-cased name, "\r\nname:"), trimmed; empty if absent
inline std::string header_value(const std::string &head_lower, const std::string &name)
{
	const size_t p = head_lower.find("\r\n" + name + ":");
	if (p == std::string::npos) return "";
	size_t a = p + 3 + name.size();
	const size_t e = head_lower.find("\r\n", a);
	while (a < e && (head_lower[a] == ' ' || head_lower[a] == '\t')) a++;
	std::string v = head_lower.substr(a, e - a);
	while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
	return v;
}
// decode a chunked body; false while incomplete
inline bool dechunk(const std::string &in, std::string &out)
{
	out.clear();
	size_t o = 0;
	for (;;) {
		const size_t e = in.find("\r\n", o);
		if (e == std::string::npos) return false;
		const unsigned long n = std::strtoul(in.c_str() + o, nullptr, 16);
		o = e + 2;
		if (n == 0) return true;
		if (in.size() < o + n + 2) return false;
		out.append(in, o, n);
		o += n + 2;
	}
}
}  // namespace detail

// A blocking HTTP/1.1 request to atmos-server (JSON in, JSON out) over plain http or https. Used by Client;
// usable on its own.
inline HttpResult http_request(const Endpoint &ep, const TlsOptions &tls, const std::string &method, const std::string &path, const Json *body,
                               const std::vector<std::pair<std::string, std::string>> &headers = {}, int timeout_s = 10, double first_byte_s = 0,
                               ConnFail *why = nullptr)
{
	HttpResult r;
	Conn c;
	ConnFail w = ConnFail::None;
	if (!c.open(ep, tls, timeout_s, r.err, &w, first_byte_s)) { r.hard = w == ConnFail::Hard; if (why) *why = w; return r; }
	if (why) *why = ConnFail::None;
	const std::string b = body ? body->dump() : std::string();
	std::string q = method + " " + path + " HTTP/1.1\r\nHost: " + ep.authority() + "\r\nAccept: application/json\r\nConnection: close\r\n";
	for (auto &h : headers) q += h.first + ": " + h.second + "\r\n";
	if (body) q += "Content-Type: application/json\r\nContent-Length: " + std::to_string(b.size()) + "\r\n";
	q += "\r\n" + b;
	if (!c.send_all(q)) { r.err = ep.url() + ": " + c.error(); return r; }
	std::string in;
	uint8_t buf[16384];
	size_t he = std::string::npos;
	long want = -1;          // body length from Content-Length
	bool chunked = false;
	for (;;) {
		const sock::ssize n = c.recv(buf, sizeof buf);
		if (n <= 0) break;
		in.append(reinterpret_cast<char *>(buf), size_t(n));
		if (in.size() > (8u << 20)) break;
		if (he == std::string::npos && (he = in.find("\r\n\r\n")) != std::string::npos) {
			const std::string hl = detail::lower(in.substr(0, he + 2));
			const std::string cl = detail::header_value(hl, "content-length");
			if (!cl.empty()) want = std::atol(cl.c_str());
			chunked = detail::header_value(hl, "transfer-encoding").find("chunked") != std::string::npos;
		}
		if (he != std::string::npos) {   // stop at the end of the body: do not wait for the peer to close
			if (!chunked && want >= 0 && in.size() >= he + 4 + size_t(want)) break;
			std::string tmp;
			if (chunked && detail::dechunk(in.substr(he + 4), tmp)) break;
		}
	}
	if (in.compare(0, 5, "HTTP/") != 0 || he == std::string::npos) { r.err = ep.url() + ": " + (in.empty() ? "no answer from the server" : "not an HTTP answer"); return r; }
	r.status = std::atoi(in.c_str() + in.find(' ') + 1);
	r.headers = in.substr(0, he + 2);
	r.body = in.substr(he + 4);
	if (chunked) { std::string d; detail::dechunk(r.body, d); r.body = d; }
	else if (want >= 0 && r.body.size() > size_t(want)) r.body.resize(size_t(want));
	try { if (!r.body.empty()) r.json = Json::parse(r.body); } catch (...) {}
	if (r.status >= 400) r.err = r.json["error"].string_or("HTTP " + std::to_string(r.status));
	return r;
}
// The 1.x form: plain http to host:port.
inline HttpResult http_request(const std::string &host, int port, const std::string &method, const std::string &path, const Json *body,
                               const std::vector<std::pair<std::string, std::string>> &headers = {}, int timeout_s = 10)
{
	Endpoint ep; ep.tls = false; ep.host = host; ep.port = port;
	return http_request(ep, TlsOptions(), method, path, body, headers, timeout_s);
}

// The result of trying a server address (probe_server()).
struct ProbeResult {
	bool ok = false;
	Endpoint endpoint;            // the one that answered
	bool hard = false;            // stopped at a certificate / TLS failure (no fallback)
	std::string err;              // why nothing answered (or the hard failure)
	std::string tls_failed;       // ok over plain http, but an https endpoint was tried first: why it failed
};

namespace detail {
// Does this endpoint answer like an atmos server? GET /api/state: 200 with "server": "atmos-server ...",
// or 401 with an atmos challenge (a server whose reads need a login). (A 404 is checked further in
// check_endpoint(): a server run with --no-web has no /api/state.)
inline bool looks_like_atmos(const HttpResult &r)
{
	if (r.status == 200) return r.json["server"].string_or("").compare(0, 12, "atmos-server") == 0;
	if (r.status == 401) return lower(r.headers).find("realm=\"atmos\"") != std::string::npos;
	return false;
}
inline bool check_endpoint(const Endpoint &ep, const TlsOptions &tls, int timeout_s, double first_byte_s, std::string &err, ConnFail &why)
{
	HttpResult r = http_request(ep, tls, "GET", "/api/state", nullptr, {}, timeout_s, first_byte_s, &why);
	if (why != ConnFail::None) { err = r.err; return false; }
	if (r.status == 0) { why = ConnFail::Next; err = r.err; return false; }
	if (looks_like_atmos(r)) return true;
	if (r.status == 404) {   // --no-web: no admin API, but /healthz is always there and answers "ok"
		HttpResult h = http_request(ep, tls, "GET", "/healthz", nullptr, {}, timeout_s);
		if (h.status == 200 && h.body.compare(0, 2, "ok") == 0) return true;
	}
	why = ConnFail::Next;
	err = ep.url() + ": answered, but not as an atmos server (HTTP " + std::to_string(r.status) + ")";
	return false;
}
}  // namespace detail

// Try the endpoints in order (parse_server()) and return the first that answers as an atmos server. A TLS
// certificate or handshake failure stops the search (hard): it is never a reason to try plain http.
inline ProbeResult probe_server(const std::vector<Endpoint> &cands, const TlsOptions &tls, int timeout_s = 10)
{
	ProbeResult pr;
	std::vector<std::string> notes;
	const int probe_timeout = std::min(timeout_s, 5);
	auto note_tls = [&](const Endpoint &ep, const std::string &e) { if (ep.tls && pr.tls_failed.empty()) pr.tls_failed = e; };
	for (size_t i = 0; i < cands.size(); i++) {
		const Endpoint &ep = cands[i];
		// https then http on the same port (host:port): a plain-HTTP server says nothing to a TLS hello (it
		// waits for a request line), so after a short wait ask it in plain HTTP on that port
		const bool pair = ep.tls && i + 1 < cands.size() && !cands[i + 1].tls && cands[i + 1].port == ep.port && cands[i + 1].host == ep.host;
		const int to = cands.size() == 1 ? timeout_s : probe_timeout;
		std::string e; ConnFail why = ConnFail::None;
		if (detail::check_endpoint(ep, tls, to, pair ? 0.4 : 0, e, why)) { pr.ok = true; pr.endpoint = ep; return pr; }
		if (why == ConnFail::Hard) { pr.hard = true; pr.err = e; return pr; }
		if (why == ConnFail::Stalled) {
			std::string e2; ConnFail why2 = ConnFail::None;
			if (detail::check_endpoint(cands[i + 1], tls, to, 0, e2, why2)) {
				pr.ok = true; pr.endpoint = cands[i + 1];
				pr.tls_failed = ep.url() + ": the port answers plain HTTP, not TLS";
				return pr;
			}
			// not plain HTTP either: perhaps a slow TLS server; give the handshake its full time
			e.clear(); why = ConnFail::None;
			if (detail::check_endpoint(ep, tls, to, 0, e, why)) { pr.ok = true; pr.endpoint = ep; return pr; }
			if (why == ConnFail::Hard) { pr.hard = true; pr.err = e; return pr; }
			notes.push_back(e); note_tls(ep, e);
			notes.push_back(e2);
			i++;   // the plain endpoint was just tried
			continue;
		}
		notes.push_back(e); note_tls(ep, e);
	}
	std::string all;
	for (auto &n : notes) all += (all.empty() ? "" : "; ") + n;
	pr.err = "no atmos server found (" + all + ")";
	return pr;
}

// The warning for a connection: plain http to another machine, or TLS without verification. Empty if none.
inline std::string transport_warning(const Endpoint &ep, const TlsOptions &tls, const std::string &tls_failed)
{
	if (ep.tls) return tls.insecure ? "WARNING: certificate checking is off (--insecure): anyone on the path can pose as " + ep.url() + "." : "";
	if (is_loopback(ep.host)) return "";
	if (!tls_failed.empty())
		return "WARNING: https failed (" + tls_failed + "); falling back to plain http at " + ep.url() +
		       ": all traffic, including the station token and any passwords, is unencrypted.";
	return "WARNING: " + ep.url() + " is plain http: all traffic, including the station token and any passwords, is unencrypted.";
}

class Client {
public:
	enum class State { Idle, Connected, Reconnecting, Closed };
	struct Event {
		// Warning: the connection is not protected (plain http to another machine, or --insecure); also sent
		// when a reconnect lands on a different endpoint
		enum Kind { Connected, Disconnected, Reconnecting, Reregistered, FrequencyChanged, Failed, Warning } kind;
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
	// Certificate checking: a CA file to trust instead of the system's store (default $ATMOS_CA_BUNDLE), or
	// insecure = no check at all. Set before connect().
	void set_tls(const TlsOptions &t) { tls_ = t; }
	const TlsOptions &tls() const { return tls_; }
	// false when the server registered this station receive-only (it runs with --tx-password, and none or no
	// login was sent): keying and audio are ignored. True with servers older than 2.0.2 (they do not say).
	bool tx_allowed() const { return welcome_["tx_allowed"].bool_or(true); }

	// Register and open the audio connection. False (err) if the server cannot be reached or refuses the
	// station; no retry here (the caller decides): reconnecting is for connections that were up.
	// server: see SERVER ADDRESS at the top. err starts with "cannot connect", "cannot resolve" or "no atmos
	// server" when nothing answered (worth retrying later), "certificate verification failed" or contains
	// "TLS handshake failed" for a TLS failure (hard_error() is then true).
	bool connect(const std::string &server, const Registration &reg, std::string &err, int timeout_s = 10)
	{
		hard_ = false;
		if (!parse_server(server, cands_, err)) return false;
		reg_ = reg; timeout_s_ = timeout_s; aborted_ = false;
		if (!probe(err)) { set_state(State::Closed, err); return false; }
		if (!do_register(err) || !open_ws(err)) { set_state(State::Closed, err); return false; }
		set_state(State::Connected, "connected");
		return true;
	}
	// The 1.x signature (host + port): plain http to exactly that port, as before.
	bool connect(const std::string &host, int port, const Registration &reg, std::string &err, int timeout_s = 10)
	{
		const bool v6 = host.find(':') != std::string::npos;
		return connect("http://" + (v6 ? "[" + host + "]" : host) + ":" + std::to_string(port), reg, err, timeout_s);
	}

	// One block of RX audio. Reconnects on its own (see the top of this file).
	bool recv_audio(std::vector<int16_t> &rx, uint64_t *seq = nullptr, uint32_t *flags = nullptr)
	{
		for (;;) {
			if (aborted_) { last_err_ = "aborted"; return false; }
			if (conn_) {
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
		if (!conn_) return reconnect_ && !aborted_ && !fatal_;
		std::string f;
		ws::encode(f, ws::Binary, proto::audio_payload(seq_++, ptt ? proto::kFlagPtt : 0u, s, n), mask_key());
		if (!conn_->send_all(f)) { lost(conn_->error(), 0); return reconnect_ && !aborted_; }
		return true;
	}

	// PATCH /api/stations/{id}: tx_w, antenna, lat+lon, noise, keying, interference. Remembered for re-registration.
	bool update(const Json &changes, std::string &err)
	{
		HttpResult r = http_request(ep_, tls_, "PATCH", "/api/stations/" + std::to_string(id_), &changes, {{"X-Atmos-Station-Token", token_}}, timeout_s_);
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
		if (conn_) conn_->shutdown();
	}

	// Leave: close the audio connection and delete the station.
	void close()
	{
		reconnect_ = false;
		if (conn_) {
			std::string f; ws::encode_close(f, ws::kNormal, "bye", mask_key());
			conn_->send_all(f);
		}
		drop_ws();
		if (id_ >= 0 && !token_.empty() && !ep_.host.empty()) http_request(ep_, tls_, "DELETE", "/api/stations/" + std::to_string(id_), nullptr, {{"X-Atmos-Station-Token", token_}}, 3);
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
	const std::string &host() const { return ep_.host; }
	int port() const { return ep_.port; }
	const Endpoint &endpoint() const { return ep_; }       // where it is connected (after connect())
	std::string url() const { return ep_.url(); }          // e.g. "https://atmos.example.org"
	bool encrypted() const { return ep_.tls; }
	// Non-empty when the connection is not protected: plain http to another machine (fallback or asked
	// for) or --insecure. Show it to the user. (Also sent as Event::Warning to on_event.)
	std::string transport_warning() const { std::lock_guard<std::mutex> lk(text_mu_); return warning_; }
	bool hard_error() const { return hard_; }               // the last connect() failed on a TLS certificate/handshake

private:
	std::vector<Endpoint> cands_;   // what the server address allows, in order
	Endpoint ep_;                   // the endpoint in use
	TlsOptions tls_;
	std::string warning_;
	bool hard_ = false;
	int timeout_s_ = 10;
	Registration reg_;
	std::string station_password_, tx_password_;
	std::mutex fd_mu_;
	std::unique_ptr<Conn> conn_;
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
		conn_.reset();
	}
	// Find the endpoint (see SERVER ADDRESS). Sets ep_ and the warning.
	bool probe(std::string &err)
	{
		ProbeResult pr = probe_server(cands_, tls_, timeout_s_);
		if (!pr.ok) { err = pr.err; hard_ = pr.hard; return false; }
		const bool moved = !ep_.host.empty() && !(pr.endpoint == ep_);
		const std::string from = ep_.url();
		ep_ = pr.endpoint;
		const std::string w = atmos::transport_warning(ep_, tls_, pr.tls_failed);
		{ std::lock_guard<std::mutex> lk(text_mu_); warning_ = w; }
		if (moved) emit(Event::Warning, "the server is now at " + ep_.url() + " (was " + from + ")" + (w.empty() ? "" : ". " + w));
		else if (!w.empty()) emit(Event::Warning, w);
		return true;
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
		HttpResult r = http_request(ep_, tls_, "POST", "/api/stations", &body, reg_headers(), timeout_s_);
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
		std::unique_ptr<Conn> c(new Conn);
		if (!c->open(ep_, tls_, timeout_s_, err)) return false;
		std::string key_raw(16, '\0');
		for (auto &ch : key_raw) ch = char(rng_());
		const std::string key = ws::base64(key_raw);
		const std::string q = "GET " + ws_url_ + " HTTP/1.1\r\nHost: " + ep_.authority() +
		                      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
		if (!c->send_all(q)) { err = c->error(); return false; }
		std::string in;
		uint8_t buf[4096];
		size_t he;
		while ((he = in.find("\r\n\r\n")) == std::string::npos) {
			const sock::ssize n = c->recv(buf, sizeof buf);
			if (n <= 0 || in.size() > 65536) { err = "WebSocket handshake: no answer"; return false; }
			in.append(reinterpret_cast<char *>(buf), size_t(n));
		}
		const int status = in.compare(0, 5, "HTTP/") == 0 ? std::atoi(in.c_str() + in.find(' ') + 1) : 0;
		if (status != 101) {
			std::string body = in.substr(he + 4);
			Json j; try { j = Json::parse(body); } catch (...) {}
			err = "WebSocket refused (HTTP " + std::to_string(status) + "): " + j["error"].string_or(body.substr(0, 200));
			return false;
		}
		const std::string lw = detail::lower(in.substr(0, he));
		const std::string wl = detail::lower(ws::accept_key(key));
		if (lw.find("sec-websocket-accept: " + wl) == std::string::npos) { err = "WebSocket handshake: bad Sec-WebSocket-Accept"; return false; }
		// the server sends audio every block and pings every 10 s: 15 s of silence means the link is dead
		c->set_recv_timeout(15);
		parser_.reset();
		const std::string left = in.substr(he + 4);
		if (!left.empty()) parser_.feed(left.data(), left.size());
		{ std::lock_guard<std::mutex> lk(fd_mu_); conn_ = std::move(c); }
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
				if (op == ws::Ping) { std::string f; ws::encode(f, ws::Pong, payload, mask_key()); if (conn_) conn_->send_all(f); continue; }
				if (op == ws::Pong) continue;
				if (op == ws::Close) {
					uint16_t code; std::string why;
					ws::decode_close(payload, code, why);
					std::string f; ws::encode_close(f, code == ws::kNoStatus ? uint16_t(ws::kNormal) : code, "", mask_key());
					if (conn_) conn_->send_all(f);
					last_reason_ = why;
					lost(close_text(code, why), code);
					return false;
				}
				if (op == ws::Text) { handle_event(payload); if (welcome_.is_null()) continue; return true; }
				return true;
			}
			if (parser_.error_code) {
				std::string f; ws::encode_close(f, parser_.error_code, parser_.error, mask_key());
				if (conn_) conn_->send_all(f);
				lost("protocol error from the server: " + parser_.error, 0);
				return false;
			}
			uint8_t buf[16384];
			Conn *cn;
			{ std::lock_guard<std::mutex> lk(fd_mu_); cn = conn_.get(); }
			if (!cn) return false;
			const sock::ssize n = cn->recv(buf, sizeof buf);
			if (n == 0) { lost("the server closed the connection", 0); return false; }
			if (n < 0) { lost(aborted_ ? "aborted" : "connection lost: " + cn->error(), 0); return false; }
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
		int no_answer = 0;   // attempts in a row where the endpoint did not answer at all
		for (int attempt = 1;; attempt++) {
			const double d = delay * jit(rng_);
			char t[256];
			std::snprintf(t, sizeof t, "reconnecting in %.1f s (%s)", d, why.c_str());
			set_state(State::Reconnecting, t);
			emit(Event::Reconnecting, t);
			if (!nap(d)) return false;
			delay = std::min(10.0, delay * 2);
			std::string err;
			// the endpoint has not answered for a while: the server may have moved (https <-> http); try the
			// whole address list again
			if (no_answer >= 3 && !cands_.empty()) {
				no_answer = 0;
				if (!probe(err)) { last_err_ = err; continue; }
			}
			// does the station still exist? (a frequency change keeps it; a band restart or a new server does not)
			HttpResult r = http_request(ep_, tls_, "GET", "/api/stations/" + std::to_string(id_), nullptr, {{"X-Atmos-Station-Token", token_}}, timeout_s_);
			if (r.status == 0) no_answer++; else no_answer = 0;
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
			no_answer = 0;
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
