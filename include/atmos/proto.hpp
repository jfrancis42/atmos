// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/proto.hpp — the atmos-server wire protocol, version 1 (flavor 2: a networked HF channel). Shared
// by the server and the client library. Full description in docs/server.md; the short version:
//
//   Every message is one FRAME: an 8-byte header then `len` payload bytes. All integers little-endian.
//     offset 0  u8[2]  magic 'A' 'T'
//     offset 2  u8     protocol version (1)
//     offset 3  u8     message type (MsgType)
//     offset 4  u32    payload length in bytes (<= kMaxPayload)
//
//   HELLO (client->server, JSON)   registration: call sign, lat/lon, noise category, antenna, power, ...
//   WELCOME (server->client, JSON) accepted: station id, sample rate, block size, levels, centre frequency
//   AUDIO (both ways)              u64 seq, u32 flags, then S16LE mono samples at 9600 Hz
//   PING / PONG                    keepalive; PONG echoes PING's payload
//   STATUS_REQ (client->server)    ask for a STATUS now (one is also sent every few seconds)
//   STATUS (server->client, JSON)  simulated UTC, space weather, every other station and the link to it
//   ERROR (server->client, JSON)   {"error": "..."}; the server closes the connection after it
//   BYE (either way)               orderly close
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace atmos {
namespace proto {

constexpr uint8_t kMagic0 = 'A', kMagic1 = 'T';
constexpr uint8_t kVersion = 1;
constexpr size_t kHeader = 8;
constexpr uint32_t kMaxPayload = 1u << 20;   // 1 MiB: far above any legitimate frame
constexpr int kRate = 9600;                  // the only sample rate in protocol v1 (see docs/server.md)
constexpr int kDefaultPort = 7373;

enum MsgType : uint8_t {
	HELLO = 1, WELCOME = 2, AUDIO = 3, PING = 4, PONG = 5, STATUS_REQ = 6, STATUS = 7, ERROR = 8, BYE = 9,
};

// AUDIO flags
constexpr uint32_t kFlagPtt = 1u << 0;        // client->server: the station is keyed (push-to-talk)
constexpr uint32_t kFlagMuted = 1u << 0;      // server->client: you were keyed, so your receiver was muted
constexpr uint32_t kFlagUnderrun = 1u << 1;   // server->client: the server had too little of your TX audio
constexpr uint32_t kFlagOverrun = 1u << 2;    // server->client: your TX audio arrived too far ahead; some dropped
constexpr size_t kAudioHead = 12;             // u64 seq + u32 flags

inline void put_u32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
inline uint32_t get_u32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline void put_u64(uint8_t *p, uint64_t v) { put_u32(p, uint32_t(v)); put_u32(p + 4, uint32_t(v >> 32)); }
inline uint64_t get_u64(const uint8_t *p) { return uint64_t(get_u32(p)) | uint64_t(get_u32(p + 4)) << 32; }

// Append one complete frame to `out`.
inline void frame(std::vector<uint8_t> &out, MsgType t, const uint8_t *payload, size_t len)
{
	uint8_t h[kHeader] = {kMagic0, kMagic1, kVersion, uint8_t(t), 0, 0, 0, 0};
	put_u32(h + 4, uint32_t(len));
	out.insert(out.end(), h, h + kHeader);
	if (len) out.insert(out.end(), payload, payload + len);
}
inline void frame(std::vector<uint8_t> &out, MsgType t, const std::string &s) { frame(out, t, reinterpret_cast<const uint8_t *>(s.data()), s.size()); }

// Append an AUDIO frame (samples are written little-endian whatever the host order).
inline void audio_frame(std::vector<uint8_t> &out, uint64_t seq, uint32_t flags, const int16_t *s, size_t n)
{
	const size_t len = kAudioHead + 2 * n;
	const size_t o = out.size();
	out.resize(o + kHeader + len);
	uint8_t *h = out.data() + o;
	h[0] = kMagic0; h[1] = kMagic1; h[2] = kVersion; h[3] = uint8_t(AUDIO);
	put_u32(h + 4, uint32_t(len));
	uint8_t *p = h + kHeader;
	put_u64(p, seq); put_u32(p + 8, flags);
	p += kAudioHead;
	for (size_t i = 0; i < n; i++) { const uint16_t v = uint16_t(s[i]); p[2 * i] = uint8_t(v); p[2 * i + 1] = uint8_t(v >> 8); }
}

// Incremental frame parser: feed bytes, pop complete frames. A protocol error (bad magic / version /
// oversize) sets `error` and stops; the caller then sends ERROR and closes.
struct Parser {
	std::vector<uint8_t> buf;
	size_t pos = 0;
	std::string error;
	void feed(const uint8_t *p, size_t n) {
		if (pos > 0 && pos == buf.size()) { buf.clear(); pos = 0; }
		else if (pos > 65536) { buf.erase(buf.begin(), buf.begin() + long(pos)); pos = 0; }
		buf.insert(buf.end(), p, p + n);
	}
	// true and fills type/payload when a whole frame is available
	bool next(MsgType &type, std::vector<uint8_t> &payload) {
		if (!error.empty()) return false;
		if (buf.size() - pos < kHeader) return false;
		const uint8_t *h = buf.data() + pos;
		if (h[0] != kMagic0 || h[1] != kMagic1) { error = "bad magic"; return false; }
		if (h[2] != kVersion) { error = "unsupported protocol version " + std::to_string(h[2]); return false; }
		const uint32_t len = get_u32(h + 4);
		if (len > kMaxPayload) { error = "frame too large"; return false; }
		if (buf.size() - pos < kHeader + len) return false;
		type = MsgType(h[3]);
		payload.assign(h + kHeader, h + kHeader + len);
		pos += kHeader + len;
		return true;
	}
};

// Decode an AUDIO payload. false if it is malformed (odd sample bytes or too short).
inline bool parse_audio(const std::vector<uint8_t> &p, uint64_t &seq, uint32_t &flags, std::vector<int16_t> &s)
{
	if (p.size() < kAudioHead || (p.size() - kAudioHead) % 2) return false;
	seq = get_u64(p.data()); flags = get_u32(p.data() + 8);
	const size_t n = (p.size() - kAudioHead) / 2;
	s.resize(n);
	const uint8_t *q = p.data() + kAudioHead;
	for (size_t i = 0; i < n; i++) s[i] = int16_t(uint16_t(q[2 * i]) | uint16_t(q[2 * i + 1]) << 8);
	return true;
}

}  // namespace proto
}  // namespace atmos
