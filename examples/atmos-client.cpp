// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// atmos-client — a test station for atmos-server 2.x. It registers (REST), then in lockstep with the
// server (audio WebSocket) records what it hears to a WAV file and, at a chosen moment, transmits a tone
// or a WAV file. It reconnects by itself after any disconnect (--no-reconnect: exit instead).
// Two of these on one host can exchange audio through the server:
//
//   ./atmos-server --utc "2026-12-06 18:00" --sfi 120 &
//   ./atmos-client --call W0AAA --lat 39.74 --lon -104.99 --tone 1000 --tx-at 2 --tx-len 3 --duration 8 &
//   ./atmos-client --call K0BBB --lat 39.1 --lon -94.6 --record kc.wav --duration 8 --status
//
// Audio is 16-bit mono at 9600 Hz both ways (WAV files in and out must be that format).
//
// A public server: --server atmos.example.org tries https (port 443) first, then plain http on 80 and 8080,
// and warns on stderr if it ends up on plain http (see --help).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "atmos/client.hpp"

static bool read_wav(const std::string &path, std::vector<int16_t> &pcm, std::string &err)
{
	FILE *f = std::fopen(path.c_str(), "rb");
	if (!f) { err = "cannot open " + path; return false; }
	std::vector<uint8_t> d;
	uint8_t buf[65536]; size_t n;
	while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
	std::fclose(f);
	auto u32 = [&](size_t o) { return uint32_t(d[o]) | uint32_t(d[o + 1]) << 8 | uint32_t(d[o + 2]) << 16 | uint32_t(d[o + 3]) << 24; };
	auto u16 = [&](size_t o) { return uint16_t(d[o] | d[o + 1] << 8); };
	if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4) || std::memcmp(d.data() + 8, "WAVE", 4)) { err = path + ": not a WAV file"; return false; }
	size_t o = 12; bool fmt_ok = false;
	while (o + 8 <= d.size()) {
		const uint32_t len = u32(o + 4);
		if (!std::memcmp(d.data() + o, "fmt ", 4) && o + 8 + 16 <= d.size()) {
			const uint16_t fmt = u16(o + 8), ch = u16(o + 10), bits = u16(o + 22);
			const uint32_t rate = u32(o + 12);
			if (fmt != 1 || ch != 1 || bits != 16 || rate != 9600) { err = path + ": must be 16-bit PCM mono at 9600 Hz (resample it first, e.g. sox in.wav -r 9600 -c 1 -b 16 out.wav)"; return false; }
			fmt_ok = true;
		} else if (!std::memcmp(d.data() + o, "data", 4)) {
			if (!fmt_ok) { err = path + ": data before fmt"; return false; }
			const size_t m = std::min<size_t>(len, d.size() - o - 8) / 2;
			pcm.resize(m);
			for (size_t i = 0; i < m; i++) pcm[i] = int16_t(u16(o + 8 + 2 * i));
			return true;
		}
		o += 8 + len + (len & 1);
	}
	err = path + ": no data chunk";
	return false;
}

static bool write_wav(const std::string &path, const std::vector<int16_t> &pcm)
{
	FILE *f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	auto w32 = [&](uint32_t v) { uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}; std::fwrite(b, 1, 4, f); };
	auto w16 = [&](uint16_t v) { uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)}; std::fwrite(b, 1, 2, f); };
	const uint32_t bytes = uint32_t(pcm.size() * 2);
	std::fwrite("RIFF", 1, 4, f); w32(36 + bytes); std::fwrite("WAVEfmt ", 1, 8, f);
	w32(16); w16(1); w16(1); w32(9600); w32(9600 * 2); w16(2); w16(16);
	std::fwrite("data", 1, 4, f); w32(bytes);
	for (int16_t s : pcm) w16(uint16_t(s));
	return std::fclose(f) == 0;
}

static void usage()
{
	std::printf(
	    "usage: atmos-client --call CALL --lat LAT --lon LON [options]\n"
	    "  --server ADDR         the server (default http://127.0.0.1:8080):\n"
	    "                          host            https://host:443, then http://host:80, then http://host:8080\n"
	    "                          host:port       https://host:port, then http://host:port\n"
	    "                          https://host[:port] or http://host[:port]   only that (wss://, ws:// the same)\n"
	    "                        Ending up on plain http to another machine prints a WARNING: the station token\n"
	    "                        and passwords then cross the network unencrypted.\n"
	    "  --host H --port N     plain http to exactly H:N (the old form; the same as --server http://H:N)\n"
	    "  --ca-file FILE        trust only the CA certificates in FILE (PEM) for https (default $ATMOS_CA_BUNDLE,\n"
	    "                        else the system's certificates). A certificate that fails the check is an error,\n"
	    "                        never a reason to fall back to http.\n"
	    "  --insecure            do not check the server's certificate at all (warns; anyone on the path can pose\n"
	    "                        as the server)\n"
	    "  --no-reconnect        exit when the connection drops (default: reconnect, also after a frequency change)\n"
	    "  --station-password P  a server run with --station-password (default $ATMOS_STATION_PASSWORD)\n"
	    "  --tx-password P       a server run with --tx-password: needed to transmit there; without it the\n"
	    "                        station is receive-only (default $ATMOS_TX_PASSWORD)\n"
	    "  --noise CAT           business|residential|rural|quiet (default residential)\n"
	    "  --antenna TYPE[,H]    isotropic|dipole|vertical|yagi|loop, optional height in m (default: server's dipole at 10 m)\n"
	    "  --tx-w W              transmitter power (default 100)\n"
	    "  --keying vox|ptt      (default vox: the PTT flag or loud audio keys the station)\n"
	    "  --no-interference     no site interference (PLC comb, carriers) at this receiver\n"
	    "  --duration S          stay on for S seconds (default 10; 0 = until stopped)\n"
	    "  --record FILE.wav     record everything this station hears (9600 Hz mono 16-bit)\n"
	    "  --stdout              stream what this station hears to stdout as it arrives: raw 16-bit\n"
	    "                        little-endian mono at 9600 Hz, e.g. | aplay -t raw -f S16_LE -r 9600 -c 1\n"
	    "  --agc [DB]            a receiver AGC on what is streamed or recorded, as a radio has: fast\n"
	    "                        attack, 0.25 s hang, 20 dB/s release, gain up to DB (default 40). Without\n"
	    "                        it the band's static sits 25-40 dB under a strong station: inaudible.\n"
	    "  --tone HZ             transmit a tone ...\n"
	    "  --send FILE.wav       ... or a WAV file (9600 Hz mono 16-bit)\n"
	    "  --tone-rms R          tone RMS (default 5657 = the server's full-power reference)\n"
	    "  --tx-at S --tx-len S  start transmitting S seconds after connecting, for S seconds (tone; default 2 and 3)\n"
	    "  --status              print every status event (JSON) to stdout\n"
	    "Connection events (disconnected, reconnecting, frequency changed) are reported on stderr.\n");
}

int main(int argc, char **argv)
{
	std::string host = "127.0.0.1", record, sendfile, antenna, server;
	int port = atmos::proto::kDefaultPort;
	bool reconnect = true, host_port = false;
	atmos::TlsOptions tls;
	std::string station_pw = std::getenv("ATMOS_STATION_PASSWORD") ? std::getenv("ATMOS_STATION_PASSWORD") : "";
	std::string tx_pw = std::getenv("ATMOS_TX_PASSWORD") ? std::getenv("ATMOS_TX_PASSWORD") : "";
	atmos::Registration reg;
	double duration = 10, tone = 0, tone_rms = 5657, tx_at = 2, tx_len = 3;
	bool show_status = false, have_lat = false, have_lon = false, to_stdout = false;
	double agc_max_db = 0;   // --agc: 0 = off
	auto need = [&](int &i) -> const char * { if (i + 1 >= argc) { std::fprintf(stderr, "missing value after %s\n", argv[i]); std::exit(2); } return argv[++i]; };
	for (int i = 1; i < argc; i++) {
		const std::string a = argv[i];
		if (a == "--host") { host = need(i); host_port = true; }
		else if (a == "--server") server = need(i);
		else if (a == "--ca-file") tls.ca_file = need(i);
		else if (a == "--insecure") tls.insecure = true;
		else if (a == "--no-reconnect") reconnect = false;
		else if (a == "--station-password") station_pw = need(i);
		else if (a == "--tx-password") tx_pw = need(i);
		else if (a == "--port") { port = std::atoi(need(i)); host_port = true; }
		else if (a == "--call") reg.call = need(i);
		else if (a == "--lat") { reg.lat = std::atof(need(i)); have_lat = true; }
		else if (a == "--lon") { reg.lon = std::atof(need(i)); have_lon = true; }
		else if (a == "--noise") reg.noise = need(i);
		else if (a == "--antenna") antenna = need(i);
		else if (a == "--tx-w") reg.tx_w = std::atof(need(i));
		else if (a == "--keying") reg.keying = need(i);
		else if (a == "--no-interference") reg.interference = false;
		else if (a == "--duration") duration = std::atof(need(i));
		else if (a == "--record") record = need(i);
		else if (a == "--tone") tone = std::atof(need(i));
		else if (a == "--send") sendfile = need(i);
		else if (a == "--tone-rms") tone_rms = std::atof(need(i));
		else if (a == "--tx-at") tx_at = std::atof(need(i));
		else if (a == "--tx-len") tx_len = std::atof(need(i));
		else if (a == "--status") show_status = true;
		else if (a == "--stdout") to_stdout = true;
		else if (a == "--agc") { agc_max_db = 40; if (i + 1 < argc && argv[i + 1][0] != '-') agc_max_db = std::atof(argv[++i]); }
		else if (a == "-h" || a == "--help") { usage(); return 0; }
		else { std::fprintf(stderr, "unknown option %s (--help)\n", a.c_str()); return 2; }
	}
	if (!have_lat || !have_lon) { std::fprintf(stderr, "--lat and --lon are required\n"); return 2; }
	if (!server.empty() && host_port) { std::fprintf(stderr, "give either --server or --host/--port, not both\n"); return 2; }
	if (!antenna.empty()) {
		const size_t c = antenna.find(',');
		reg.antenna = atmos::Json::object().set("type", antenna.substr(0, c));
		if (c != std::string::npos) reg.antenna.set("height_m", std::atof(antenna.c_str() + c + 1));
	}
	std::vector<int16_t> txsig;
	if (!sendfile.empty()) {
		std::string err;
		if (!read_wav(sendfile, txsig, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
	} else if (tone > 0) {
		txsig.resize(size_t(tx_len * 9600));
		const double amp = tone_rms * std::sqrt(2.0);
		for (size_t i = 0; i < txsig.size(); i++) txsig[i] = int16_t(std::lround(amp * std::sin(2 * M_PI * tone * double(i) / 9600.0)));
	}

	atmos::Client cl;
	cl.set_reconnect(reconnect);
	cl.set_station_password(station_pw);
	cl.set_tx_password(tx_pw);
	cl.set_tls(tls);
	cl.on_event = [&](const atmos::Client::Event &e) { std::fprintf(stderr, "atmos-client: %s: %s\n", reg.call.c_str(), e.message.c_str()); };
	std::string err;
	if (server.empty()) server = "http://" + (host.find(':') != std::string::npos ? "[" + host + "]" : host) + ":" + std::to_string(port);
	if (!cl.connect(server, reg, err)) { std::fprintf(stderr, "atmos-client: %s\n", err.c_str()); return 1; }
	// (a transport warning was already printed by on_event)
	std::fprintf(stderr, "atmos-client: %s registered as id %d on %s, block %d, %.1f kHz%s\n", reg.call.c_str(), cl.id(), cl.url().c_str(), cl.block(), cl.centre_khz(),
	             cl.tx_allowed() ? "" : " (RECEIVE ONLY: this server needs --tx-password to transmit)");
	const long total = duration > 0 ? long(duration * 9600) : -1, tx_start = long(tx_at * 9600);   // --duration 0: until killed
	FILE *status_out = to_stdout ? stderr : stdout;   // stdout carries the audio then
	std::vector<int16_t> rx, tx, rec;
	// Receiver AGC (--agc): a peak follower with a fast attack, a hang, then a slow release; the gain brings
	// the envelope to the target, at most agc_max_db. Between overs it rises and the static comes up, as on
	// a real radio; a strong station pulls it down within a few milliseconds.
	struct Agc {
		double max_gain = 1, env = 0, hang = 0;
		// atmos-radio's receive AGC constants: 2 ms attack, 0.25 s hang, then 20 dB/s down
		const double target = 8000, att = 1.0 - std::exp(-1.0 / (0.002 * 9600)), rel = std::pow(10.0, -20.0 / 20.0 / 9600.0), hang_s = 0.25;
		void run(std::vector<int16_t> &x)
		{
			for (auto &v : x) {
				const double a = std::fabs(double(v));
				if (a > env) { env += (a - env) * att; hang = hang_s * 9600; }
				else if (hang > 0) hang -= 1;
				else env *= rel;
				const double g = std::min(max_gain, target / std::max(env, 1.0));
				v = int16_t(std::clamp(std::lround(double(v) * g), -32767L, 32767L));
			}
		}
	} agc;
	agc.max_gain = std::pow(10.0, agc_max_db / 20.0);
	long n = 0, muted = 0, underruns = 0;
	long seen_status = 0;
	while (total < 0 || n < total) {
		uint32_t flags = 0;
		if (!cl.recv_audio(rx, nullptr, &flags)) { std::fprintf(stderr, "atmos-client: %s\n", cl.last_error().c_str()); break; }
		if (flags & atmos::proto::kFlagMuted) muted++;
		if (flags & atmos::proto::kFlagUnderrun) underruns++;
		if (agc_max_db > 0) agc.run(rx);
		if (!record.empty()) rec.insert(rec.end(), rx.begin(), rx.end());
		if (to_stdout && !rx.empty()) {   // little-endian whatever the host
			std::vector<uint8_t> b(rx.size() * 2);
			for (size_t i = 0; i < rx.size(); i++) { b[2 * i] = uint8_t(uint16_t(rx[i])); b[2 * i + 1] = uint8_t(uint16_t(rx[i]) >> 8); }
			if (std::fwrite(b.data(), 1, b.size(), stdout) != b.size()) break;   // the player went away
			std::fflush(stdout);
		}
		if (show_status && cl.status_count() != seen_status) { seen_status = cl.status_count(); std::fprintf(status_out, "%s\n", cl.last_status().dump().c_str()); std::fflush(status_out); }
		tx.assign(rx.size(), 0);
		bool keyed = false;
		for (size_t i = 0; i < tx.size(); i++) {
			const long k = n + long(i) - tx_start;
			if (k >= 0 && k < long(txsig.size())) { tx[i] = txsig[size_t(k)]; keyed = true; }
		}
		if (!cl.send_audio(tx.data(), tx.size(), keyed)) { std::fprintf(stderr, "atmos-client: %s\n", cl.last_error().c_str()); break; }
		n += long(rx.size());
	}
	cl.close();
	if (!record.empty() && !write_wav(record, rec)) { std::fprintf(stderr, "cannot write %s\n", record.c_str()); return 1; }
	std::fprintf(stderr, "atmos-client: %s done, %.1f s, %ld blocks muted (keyed), %ld underruns, %ld reconnects%s%s\n", reg.call.c_str(), double(n) / 9600, muted,
	             underruns, cl.reconnects(), record.empty() ? "" : ", recorded ", record.c_str());
	return 0;
}
