// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/ws.hpp — the WebSocket (RFC 6455) pieces atmos-server and the client library share: SHA-1 and
// base64 for the opening handshake, UTF-8 validation, frame encoding (masked for clients, unmasked for the
// server) and an incremental frame parser that reassembles fragmented messages. Header-only, std-only, no
// sockets (each side does its own I/O), so it builds anywhere the client library does (Linux, Windows).
//
// No extensions (permessage-deflate is not offered or accepted), no subprotocols. Limits: a message (all its
// fragments) may be at most `max_message` bytes (default 1 MiB); control frames at most 125 bytes, never
// fragmented, as the RFC says. Violations put the parser in an error state with the close code to send:
// 1002 protocol error, 1007 invalid UTF-8 in a text message or close reason, 1009 message too big.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>

namespace atmos {
namespace ws {

enum Opcode : uint8_t { Continuation = 0x0, Text = 0x1, Binary = 0x2, Close = 0x8, Ping = 0x9, Pong = 0xA };

// Close codes (RFC 6455 7.4.1, and atmos's own in the 4000-4999 private range: docs/server.md)
enum CloseCode : uint16_t {
	kNormal = 1000, kGoingAway = 1001, kProtocolError = 1002, kUnsupported = 1003, kNoStatus = 1005,
	kInvalidData = 1007, kPolicy = 1008, kTooBig = 1009, kInternal = 1011,
	kStationRemoved = 4000,     // the station was deleted (DELETE, no audio connection for the grace period)
	kFrequencyChanged = 4001,   // the band moved: read the new centre (GET /api/stations/{id}) and reconnect
	kBandRestart = 4002,        // every registration was dropped: register again, then reconnect
	kReplaced = 4003,           // a newer audio connection for the same station took over
	kTooSlow = 4004,            // the client did not read its audio fast enough
	kIdle = 4005,               // nothing received for the idle timeout
};

// ---- SHA-1 (FIPS 180-4), only for Sec-WebSocket-Accept
inline std::string sha1(const std::string &msg)
{
	uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
	std::string m = msg;
	const uint64_t bits = uint64_t(msg.size()) * 8;
	m += char(0x80);
	while (m.size() % 64 != 56) m += char(0);
	for (int i = 7; i >= 0; i--) m += char((bits >> (8 * i)) & 0xff);
	auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
	for (size_t off = 0; off < m.size(); off += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; i++)
			w[i] = uint32_t(uint8_t(m[off + 4 * i])) << 24 | uint32_t(uint8_t(m[off + 4 * i + 1])) << 16 |
			       uint32_t(uint8_t(m[off + 4 * i + 2])) << 8 | uint32_t(uint8_t(m[off + 4 * i + 3]));
		for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; i++) {
			uint32_t f, k;
			if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
			else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
			else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
			else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
			const uint32_t t = rol(a, 5) + f + e + k + w[i];
			e = d; d = c; c = rol(b, 30); b = a; a = t;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
	}
	std::string out(20, '\0');
	for (int i = 0; i < 5; i++) for (int j = 0; j < 4; j++) out[size_t(4 * i + j)] = char((h[i] >> (24 - 8 * j)) & 0xff);
	return out;
}

// ---- base64 (RFC 4648, standard alphabet, padded)
inline std::string base64(const std::string &in)
{
	static const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string o;
	size_t i = 0;
	for (; i + 2 < in.size(); i += 3) {
		const uint32_t v = uint32_t(uint8_t(in[i])) << 16 | uint32_t(uint8_t(in[i + 1])) << 8 | uint8_t(in[i + 2]);
		o += A[v >> 18]; o += A[(v >> 12) & 63]; o += A[(v >> 6) & 63]; o += A[v & 63];
	}
	if (i + 1 == in.size()) { const uint32_t v = uint32_t(uint8_t(in[i])) << 16; o += A[v >> 18]; o += A[(v >> 12) & 63]; o += "=="; }
	else if (i + 2 == in.size()) { const uint32_t v = uint32_t(uint8_t(in[i])) << 16 | uint32_t(uint8_t(in[i + 1])) << 8; o += A[v >> 18]; o += A[(v >> 12) & 63]; o += A[(v >> 6) & 63]; o += '='; }
	return o;
}
// Strict decode: false on any character outside the alphabet, bad padding or a length not a multiple of 4.
inline bool unbase64(const std::string &in, std::string &out)
{
	out.clear();
	if (in.size() % 4) return false;
	auto val = [](char c) -> int {
		if (c >= 'A' && c <= 'Z') return c - 'A';
		if (c >= 'a' && c <= 'z') return c - 'a' + 26;
		if (c >= '0' && c <= '9') return c - '0' + 52;
		if (c == '+') return 62;
		if (c == '/') return 63;
		return -1;
	};
	for (size_t i = 0; i < in.size(); i += 4) {
		const bool last = i + 4 == in.size();
		int v[4];
		int pad = 0;
		for (int k = 0; k < 4; k++) {
			const char c = in[i + size_t(k)];
			if (c == '=' && last && k >= 2) { v[k] = 0; pad++; continue; }
			if (pad) return false;             // data after padding
			v[k] = val(c);
			if (v[k] < 0) return false;
		}
		const uint32_t x = uint32_t(v[0]) << 18 | uint32_t(v[1]) << 12 | uint32_t(v[2]) << 6 | uint32_t(v[3]);
		out += char(x >> 16);
		if (pad < 2) out += char((x >> 8) & 0xff);
		if (pad < 1) out += char(x & 0xff);
	}
	return true;
}

// Sec-WebSocket-Accept for a Sec-WebSocket-Key
inline std::string accept_key(const std::string &key) { return base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")); }

// ---- UTF-8 validation (no overlongs, no surrogates, nothing above U+10FFFF)
inline bool valid_utf8(const std::string &s)
{
	size_t i = 0;
	const size_t n = s.size();
	while (i < n) {
		const uint8_t c = uint8_t(s[i]);
		if (c < 0x80) { i++; continue; }
		int len; uint32_t cp;
		if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
		else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
		else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
		else return false;
		if (i + size_t(len) > n) return false;
		for (int k = 1; k < len; k++) {
			const uint8_t cc = uint8_t(s[i + size_t(k)]);
			if ((cc & 0xC0) != 0x80) return false;
			cp = (cp << 6) | (cc & 0x3F);
		}
		if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) return false;
		if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
		i += size_t(len);
	}
	return true;
}

// ---- frames
// Append one complete (FIN) frame. mask_key != 0 => masked (clients must mask every frame; servers never).
inline void encode(std::string &out, uint8_t opcode, const void *data, size_t n, uint32_t mask_key = 0)
{
	const uint8_t *p = static_cast<const uint8_t *>(data);
	out += char(0x80 | (opcode & 0x0F));
	const uint8_t mbit = mask_key ? 0x80 : 0x00;
	if (n < 126) out += char(mbit | uint8_t(n));
	else if (n <= 0xFFFF) { out += char(mbit | 126); out += char((n >> 8) & 0xff); out += char(n & 0xff); }
	else { out += char(mbit | 127); for (int i = 7; i >= 0; i--) out += char((uint64_t(n) >> (8 * i)) & 0xff); }
	if (mask_key) {
		const uint8_t mk[4] = {uint8_t(mask_key >> 24), uint8_t(mask_key >> 16), uint8_t(mask_key >> 8), uint8_t(mask_key)};
		out.append(reinterpret_cast<const char *>(mk), 4);
		const size_t at = out.size();
		out.append(reinterpret_cast<const char *>(p), n);
		for (size_t i = 0; i < n; i++) out[at + i] = char(uint8_t(out[at + i]) ^ mk[i & 3]);
	} else out.append(reinterpret_cast<const char *>(p), n);
}
inline void encode(std::string &out, uint8_t opcode, const std::string &s, uint32_t mask_key = 0) { encode(out, opcode, s.data(), s.size(), mask_key); }
// A Close frame: code (network order) + reason (truncated to fit the 125-byte control limit)
inline void encode_close(std::string &out, uint16_t code, const std::string &reason, uint32_t mask_key = 0)
{
	std::string p;
	p += char(code >> 8); p += char(code & 0xff);
	std::string r = reason.substr(0, 123);
	while (!r.empty() && !valid_utf8(r)) r.pop_back();   // never cut a UTF-8 sequence in half
	p += r;
	encode(out, Close, p, mask_key);
}
// Decode a Close payload. False if it is malformed (1 byte, an invalid code, a reason that is not UTF-8).
inline bool decode_close(const std::string &p, uint16_t &code, std::string &reason)
{
	code = kNoStatus; reason.clear();
	if (p.empty()) return true;
	if (p.size() == 1) return false;
	code = uint16_t(uint8_t(p[0]) << 8 | uint8_t(p[1]));
	reason = p.substr(2);
	const bool ok_code = (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1011) || (code >= 3000 && code <= 4999);
	return ok_code && valid_utf8(reason);
}

// Incremental parser. feed() bytes as they arrive, then call next() until it returns false. Data messages
// come out whole (fragments joined); control frames come out as they arrive, even between fragments.
class Parser {
public:
	explicit Parser(bool expect_masked, size_t max_message = 1u << 20) : masked_(expect_masked), max_(max_message) {}
	void reset() { buf_.clear(); off_ = 0; frag_.clear(); frag_op_ = 0; error.clear(); error_code = 0; }
	void feed(const void *p, size_t n)
	{
		if (off_ > 65536 && off_ * 2 > buf_.size()) { buf_.erase(0, off_); off_ = 0; }
		buf_.append(static_cast<const char *>(p), n);
	}
	// A complete message or control frame: opcode Text / Binary / Close / Ping / Pong.
	bool next(uint8_t &opcode, std::string &payload)
	{
		while (error_code == 0) {
			const size_t avail = buf_.size() - off_;
			if (avail < 2) return false;
			const uint8_t *p = reinterpret_cast<const uint8_t *>(buf_.data() + off_);
			const bool fin = p[0] & 0x80;
			const uint8_t op = p[0] & 0x0F;
			if (p[0] & 0x70) return fail(kProtocolError, "reserved bits set (no extensions were negotiated)");
			const bool mask = p[1] & 0x80;
			if (mask != masked_) return fail(kProtocolError, masked_ ? "client frames must be masked" : "server frames must not be masked");
			uint64_t len = p[1] & 0x7F;
			size_t h = 2;
			if (len == 126) { if (avail < 4) return false; len = uint64_t(p[2]) << 8 | p[3]; h = 4; if (len < 126) return fail(kProtocolError, "non-minimal length"); }
			else if (len == 127) {
				if (avail < 10) return false;
				len = 0;
				for (int i = 0; i < 8; i++) len = (len << 8) | p[2 + i];
				h = 10;
				if (len >> 63) return fail(kProtocolError, "length has the top bit set");
				if (len <= 0xFFFF) return fail(kProtocolError, "non-minimal length");
			}
			const bool control = op & 0x08;
			if (control) {
				if (!fin) return fail(kProtocolError, "fragmented control frame");
				if (len > 125) return fail(kProtocolError, "control frame over 125 bytes");
				if (op != Close && op != Ping && op != Pong) return fail(kProtocolError, "unknown control opcode");
			} else {
				if (op != Continuation && op != Text && op != Binary) return fail(kProtocolError, "unknown data opcode");
				if (op == Continuation && frag_op_ == 0) return fail(kProtocolError, "continuation frame without a message");
				if (op != Continuation && frag_op_ != 0) return fail(kProtocolError, "new message before the last one finished");
				if (frag_.size() + len > max_) return fail(kTooBig, "message too big (max " + std::to_string(max_) + " bytes)");
			}
			if (len > max_) return fail(kTooBig, "frame too big");
			const size_t need = h + (mask ? 4 : 0) + size_t(len);
			if (avail < need) return false;
			uint8_t mk[4] = {0, 0, 0, 0};
			if (mask) { std::memcpy(mk, p + h, 4); h += 4; }
			std::string data(reinterpret_cast<const char *>(p + h), size_t(len));
			if (mask) for (size_t i = 0; i < data.size(); i++) data[i] = char(uint8_t(data[i]) ^ mk[i & 3]);
			off_ += need;
			if (control) {
				if (op == Close) {
					uint16_t c; std::string r;
					if (!decode_close(data, c, r)) {
						const bool bad_text = data.size() > 2 && !valid_utf8(data.substr(2));
						return fail(bad_text ? kInvalidData : kProtocolError, bad_text ? "close reason is not UTF-8" : "malformed close frame");
					}
				}
				opcode = op; payload.swap(data);
				return true;
			}
			if (op != Continuation) frag_op_ = op;
			frag_ += data;
			if (!fin) continue;
			opcode = frag_op_;
			payload.swap(frag_);
			frag_.clear(); frag_op_ = 0;
			if (opcode == Text && !valid_utf8(payload)) return fail(kInvalidData, "text message is not valid UTF-8");
			return true;
		}
		return false;
	}
	std::string error;                  // set on a protocol violation; send a Close with error_code and drop
	uint16_t error_code = 0;

private:
	bool masked_;
	size_t max_;
	std::string buf_;
	size_t off_ = 0;
	std::string frag_;
	uint8_t frag_op_ = 0;
	bool fail(uint16_t code, const std::string &why) { error_code = code; error = why; return false; }
};

}  // namespace ws
}  // namespace atmos
