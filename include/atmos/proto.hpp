// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos/proto.hpp — the atmos station protocol, version 2 (atmos 2.0.0). Shared by the server and the
// client library. Full description: docs/server.md (the audio WebSocket) and docs/api.md (the REST side).
//
//   Control is REST, on the same port as the web page (default 8080):
//     POST   /api/stations          register: call, lat/lon, noise, antenna, power, keying -> 201
//                                   {id, token, ws_url, block, centre_khz, ...}
//     GET    /api/stations/{id}     the station, its links, the current centre frequency
//     PATCH  /api/stations/{id}     change power, antenna, position, noise, keying (X-Atmos-Station-Token)
//     DELETE /api/stations/{id}     leave
//   Audio is one WebSocket per station: ws_url (/ws/stations/{id}?token=...).
//     binary frames, both ways:  u64 seq, u32 flags, then S16LE mono samples at 9600 Hz (little-endian)
//     text frames, server->client only: JSON events {"type": "welcome" | "status" | "closing", ...}
//     the client sends nothing but binary audio (and WebSocket ping/pong/close)
//   Close codes say why a connection ended (ws.hpp: 4001 frequency changed, 4002 band restart, ...).
//
// Version 1 (atmos <= 0.4: framed TCP on port 7373, HELLO/WELCOME/AUDIO/...) is retired.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace atmos {
namespace proto {

constexpr int kVersion = 2;
constexpr int kRate = 9600;                   // the only sample rate (see docs/server.md)
constexpr int kDefaultPort = 8080;            // page, REST API and audio WebSockets: one port
constexpr uint32_t kFlagPtt = 1u << 0;        // client->server: the station is keyed (push-to-talk)
constexpr uint32_t kFlagMuted = 1u << 0;      // server->client: you were keyed, so your receiver was muted
constexpr uint32_t kFlagUnderrun = 1u << 1;   // server->client: the server had too little of your TX audio
constexpr uint32_t kFlagOverrun = 1u << 2;    // server->client: your TX audio arrived too far ahead; some dropped
constexpr size_t kAudioHead = 12;             // u64 seq + u32 flags
constexpr size_t kMaxAudioSamples = 48000;    // per message (5 s): far above any legitimate block

inline void put_u32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
inline uint32_t get_u32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline void put_u64(uint8_t *p, uint64_t v) { put_u32(p, uint32_t(v)); put_u32(p + 4, uint32_t(v >> 32)); }
inline uint64_t get_u64(const uint8_t *p) { return uint64_t(get_u32(p)) | uint64_t(get_u32(p + 4)) << 32; }

// An audio message's payload (the body of one binary WebSocket message).
inline std::string audio_payload(uint64_t seq, uint32_t flags, const int16_t *s, size_t n)
{
	std::string o(kAudioHead + 2 * n, '\0');
	uint8_t *p = reinterpret_cast<uint8_t *>(&o[0]);
	put_u64(p, seq); put_u32(p + 8, flags);
	p += kAudioHead;
	for (size_t i = 0; i < n; i++) { const uint16_t v = uint16_t(s[i]); p[2 * i] = uint8_t(v); p[2 * i + 1] = uint8_t(v >> 8); }
	return o;
}

// Decode one. false if it is malformed (shorter than the header, odd sample bytes, too many samples).
inline bool parse_audio(const std::string &p, uint64_t &seq, uint32_t &flags, std::vector<int16_t> &s)
{
	if (p.size() < kAudioHead || (p.size() - kAudioHead) % 2 || (p.size() - kAudioHead) / 2 > kMaxAudioSamples) return false;
	const uint8_t *q = reinterpret_cast<const uint8_t *>(p.data());
	seq = get_u64(q); flags = get_u32(q + 8);
	const size_t n = (p.size() - kAudioHead) / 2;
	s.resize(n);
	q += kAudioHead;
	for (size_t i = 0; i < n; i++) s[i] = int16_t(uint16_t(q[2 * i]) | uint16_t(q[2 * i + 1]) << 8);
	return true;
}

}  // namespace proto
}  // namespace atmos
