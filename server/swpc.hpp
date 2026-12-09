// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// swpc.hpp — current space weather from NOAA SWPC's public JSON files, for atmos-server's "now" mode.
// No credentials. Every file is cached on disk; when the network is unavailable the last cached copy is
// used, and when there is no cache either the caller falls back to manual / default values. Each value
// says where it came from (fresh fetch, cache of a given age, or nothing), and the server logs it.
//
//   SFI  https://services.swpc.noaa.gov/products/summary/10cm-flux.json       [{"flux":137,"time_tag":...}]
//   Kp   https://services.swpc.noaa.gov/products/noaa-planetary-k-index.json  [{"time_tag":..,"Kp":2.0,..},...]
//   SSN  https://services.swpc.noaa.gov/json/solar-cycle/observed-solar-cycle-indices.json  (monthly)
//
// SSN: the model wants R12, the 13-month smoothed sunspot number, which by definition only exists ~6
// months in arrears (the file's last smoothed_ssn was May 2026 when this was written, in December). The
// value used is the MEAN OF THE LAST SIX MONTHLY OBSERVED NUMBERS — a stand-in for "R12 now", recorded as
// such. The file is ~500 kB, so it is refreshed at most daily.
//
// Built with -DATMOS_NO_CURL the fetch is compiled out and only the cache (if any) is read.
#pragma once
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "atmos/json.hpp"
#ifndef ATMOS_NO_CURL
#include <curl/curl.h>
#endif

namespace atmos {
namespace swpc {

struct Value {
	double v = -1;              // < 0 => unavailable
	std::string source;         // "swpc" | "cache" | "none"
	double age_s = 0;           // age of the data file (fresh fetch = 0)
	std::string time_tag;       // the data's own timestamp, if it has one
};
struct SpaceWeather { Value sfi, kp, ssn; };

using Log = std::function<void(const std::string &)>;

inline bool http_get(const std::string &url, std::string &body, std::string &err, long timeout_s = 15)
{
#ifdef ATMOS_NO_CURL
	(void)url; (void)body; (void)timeout_s;
	err = "built without libcurl";
	return false;
#else
	static const bool inited = [] { curl_global_init(CURL_GLOBAL_DEFAULT); return true; }();
	(void)inited;
	CURL *c = curl_easy_init();
	if (!c) { err = "curl_easy_init failed"; return false; }
	body.clear();
	auto cb = +[](char *p, size_t sz, size_t n, void *ud) -> size_t {
		auto *s = static_cast<std::string *>(ud);
		if (s->size() + sz * n > (8u << 20)) return 0;   // 8 MiB cap
		s->append(p, sz * n);
		return sz * n;
	};
	curl_easy_setopt(c, CURLOPT_URL, url.c_str());
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
	curl_easy_setopt(c, CURLOPT_USERAGENT, "atmos-server/0.1");   // generic, no personal information
	curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_s);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500   // 7.85: protocols by name; a redirect may only go to https
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#endif
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	// Certificate bundle: a libcurl built for one distribution looks for it at that distribution's path
	// (Debian/Ubuntu: /etc/ssl/certs/ca-certificates.crt), which other distributions lack -- the AppImage
	// carries Ubuntu's libcurl. ATMOS_CA_BUNDLE (set by the AppImage's launcher) or SSL_CERT_FILE overrides it.
	for (const char *v : {"ATMOS_CA_BUNDLE", "SSL_CERT_FILE"})
		if (const char *ca = std::getenv(v); ca && *ca) { curl_easy_setopt(c, CURLOPT_CAINFO, ca); break; }
	const CURLcode rc = curl_easy_perform(c);
	long code = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(c);
	if (rc != CURLE_OK) { err = curl_easy_strerror(rc); return false; }
	if (code != 200) { err = "HTTP " + std::to_string(code); return false; }
	return true;
#endif
}

inline bool read_file(const std::string &path, std::string &out)
{
	FILE *f = std::fopen(path.c_str(), "rb");
	if (!f) return false;
	out.clear();
	char buf[65536]; size_t n;
	while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
	std::fclose(f);
	return true;
}
inline bool write_file_atomic(const std::string &path, const std::string &data)
{
	// a fresh temporary file (mkstemp: O_EXCL, never follows a planted symlink), then rename over the target
	std::string tmp = path + ".XXXXXX";
	const int fd = ::mkstemp(&tmp[0]);
	if (fd < 0) return false;
	::fchmod(fd, 0644);
	FILE *f = ::fdopen(fd, "wb");
	if (!f) { ::close(fd); std::remove(tmp.c_str()); return false; }
	const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
	if (std::fclose(f) != 0 || !ok) { std::remove(tmp.c_str()); return false; }
	if (std::rename(tmp.c_str(), path.c_str()) != 0) { std::remove(tmp.c_str()); return false; }
	return true;
}
inline double file_age_s(const std::string &path)
{
	struct stat st{};
	if (::stat(path.c_str(), &st) != 0) return -1;
	return std::difftime(std::time(nullptr), st.st_mtime);
}

// --- parsers (return false if the file does not have the expected shape)
inline bool parse_flux(const Json &j, double &v, std::string &tag)
{
	if (!j.is_arr() || j.size() == 0) return false;
	const Json &e = j.at(0);
	v = e["flux"].is_str() ? std::atof(e["flux"].str.c_str()) : e["flux"].number_or(-1);
	tag = e["time_tag"].string_or("");
	return v > 0;
}
inline bool parse_kp(const Json &j, double &v, std::string &tag)
{
	if (!j.is_arr() || j.size() == 0) return false;
	const Json &e = j.at(j.size() - 1);
	if (e.is_obj()) { v = e["Kp"].is_str() ? std::atof(e["Kp"].str.c_str()) : e["Kp"].number_or(-1); tag = e["time_tag"].string_or(""); }
	else if (e.is_arr() && e.size() >= 2) {   // the older array-of-arrays format: header row, then [time, "Kp", ...]
		v = e.at(1).is_str() ? std::atof(e.at(1).str.c_str()) : e.at(1).number_or(-1);
		tag = e.at(0).string_or("");
	} else return false;
	return v >= 0 && v <= 9;
}
inline bool parse_ssn(const Json &j, double &v, std::string &tag)
{
	if (!j.is_arr() || j.size() == 0) return false;
	double sum = 0; int n = 0;
	for (size_t i = j.size(); i-- > 0 && n < 6;) {
		const double s = j.at(i)["ssn"].number_or(-1);
		if (s < 0) continue;
		if (n == 0) tag = j.at(i)["time-tag"].string_or("");
		sum += s; n++;
	}
	if (n == 0) return false;
	v = sum / n;
	tag = "mean of 6 months to " + tag;
	return true;
}

struct Item {
	const char *name, *url, *file;
	double refresh_s;   // fetch again when the cache is older than this
	bool (*parse)(const Json &, double &, std::string &);
};

// Refresh what is due and read everything. allow_network = false reads the cache only.
inline SpaceWeather load(const std::string &cache_dir, bool allow_network, const Log &log, bool force = false)
{
	static const Item items[3] = {
		{"SFI", "https://services.swpc.noaa.gov/products/summary/10cm-flux.json", "swpc-10cm-flux.json", 3600, parse_flux},
		{"Kp", "https://services.swpc.noaa.gov/products/noaa-planetary-k-index.json", "swpc-planetary-k-index.json", 900, parse_kp},
		{"SSN", "https://services.swpc.noaa.gov/json/solar-cycle/observed-solar-cycle-indices.json", "swpc-solar-cycle-indices.json", 86400, parse_ssn},
	};
	SpaceWeather sw;
	Value *dst[3] = {&sw.sfi, &sw.kp, &sw.ssn};
	::mkdir(cache_dir.c_str(), 0755);
	for (int k = 0; k < 3; k++) {
		const Item &it = items[k];
		const std::string path = cache_dir + "/" + it.file;
		const double age = file_age_s(path);
		bool fresh = false;
		if (allow_network && (force || age < 0 || age >= it.refresh_s)) {
			std::string body, err;
			double v; std::string tag;
			bool ok = http_get(it.url, body, err);
			if (ok) {
				try { ok = it.parse(Json::parse(body), v, tag); if (!ok) err = "unexpected file shape"; }
				catch (const std::exception &e) { ok = false; err = e.what(); }
			}
			if (ok) {
				if (!write_file_atomic(path, body)) log(std::string("swpc: could not write cache ") + path);
				*dst[k] = Value{v, "swpc", 0, tag};
				fresh = true;
			} else {
				log(std::string("swpc: ") + it.name + " fetch failed (" + err + ")" +
				    (age >= 0 ? "; using the cached copy, " + std::to_string(long(age / 3600)) + " h old" : "; no cached copy"));
			}
		}
		if (fresh) continue;
		std::string body;
		if (age >= 0 && read_file(path, body)) {
			double v; std::string tag;
			bool ok = false;
			try { ok = it.parse(Json::parse(body), v, tag); } catch (...) {}
			if (ok) { *dst[k] = Value{v, "cache", age, tag}; continue; }
			log(std::string("swpc: cached ") + it.name + " file unreadable: " + path);
		}
		*dst[k] = Value{-1, "none", 0, ""};
	}
	return sw;
}

}  // namespace swpc
}  // namespace atmos
