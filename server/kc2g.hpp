// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jeff Francis, N0GQ
//
// kc2g.hpp — live ionosonde measurements and the effective sunspot number from prop.kc2g.com, for
// atmos-server's "now" mode. prop.kc2g.com (Andrew Rodland, KC2G) relays the latest scaled parameters of
// the world's digisondes, most of them from the GIRO network (UMass Lowell), and fits an effective
// sunspot number (eSSN) to them every 15 minutes. No credentials.
//
//   stations  https://prop.kc2g.com/api/stations.json   [{"station":{code,name,latitude,longitude},
//                                                         "time":"2026-12-09T16:10:05","fof2":8.6,
//                                                         "md":"3.352","cs":100,...}, ...]
//   eSSN      https://prop.kc2g.com/api/essn.json       {"24h":[{"time":1796230502,"ssn":41.8,"sfi":94.4},...]}
//
// What atmos does with them (hfsim/hfprop.hpp): eSSN drives the CCIR maps in place of R12 (it is the
// sunspot number that makes the maps fit today's ionosondes best, so it carries today's level of
// ionisation everywhere); each fresh measurement corrects the maps near its own station (IonoObs). So a
// station in Belgium is corrected by Dourbes and one in Colorado by Boulder, when those report.
//
// Filters: a measurement older than max_age_s (6 h), without foF2, or with an autoscaling confidence below
// 25 % is dropped; confidence -1 (not given) counts as 0.5. Files are cached on disk; when the network is
// down the last cached copy is used (its measurements then fade with age in the model, as they should).
// Fetched at most every 15 minutes (KC2G's own cadence).
#pragma once
#include <ctime>
#include <memory>
#include <string>
#include "atmos/json.hpp"
#include "hfsim/hfprop.hpp"
#include "swpc.hpp"

namespace atmos {
namespace kc2g {

struct Live {
	std::shared_ptr<const hfsim::prop::IonoObsSet> obs;   // usable measurements (may be empty)
	int stations_total = 0;                               // stations in the file
	double essn = -1;                                     // effective sunspot number (< 0: none)
	double essn_t = 0;                                    // its time, UTC seconds
	std::string source = "none";                          // "kc2g" (fresh), "cache" or "none"
	double age_s = 0;                                     // age of the station file used
};

// "2026-12-09T16:10:05" (UTC) -> seconds; < 0 if unparsable.
inline double parse_iso_utc(const std::string &s)
{
	std::tm tm{};
	if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) return -1;
	tm.tm_year -= 1900; tm.tm_mon -= 1;
#ifdef _WIN32
	return double(_mkgmtime(&tm));
#else
	return double(timegm(&tm));
#endif
}

// A field that KC2G sometimes sends as a number and sometimes as a string ("md": "3.352").
inline double num_or_string(const Json &j, double dflt)
{
	if (j.type == Json::Number) return j.num;
	if (j.type == Json::String && !j.str.empty()) { char *e = nullptr; const double v = std::strtod(j.str.c_str(), &e); if (e && *e == 0) return v; }
	return dflt;
}

inline std::shared_ptr<hfsim::prop::IonoObsSet> parse_stations(const Json &j, double now_utc, double max_age_s, int &total)
{
	auto out = std::make_shared<hfsim::prop::IonoObsSet>();
	total = 0;
	if (j.type != Json::Array) throw std::runtime_error("stations.json is not an array");
	for (size_t i = 0; i < j.arr.size(); i++) {
		const Json &e = j.arr[i];
		total++;
		const Json &st = e["station"];
		hfsim::prop::IonoObs o;
		o.code = st["code"].string_or("");
		o.name = st["name"].string_or("");
		o.lat = num_or_string(st["latitude"], 1e9);
		o.lon = num_or_string(st["longitude"], 1e9);
		if (o.lat > 90 || o.lat < -90 || o.lon > 360 || o.lon < -180) continue;
		if (o.lon > 180) o.lon -= 360;
		o.t = parse_iso_utc(e["time"].string_or(""));
		if (o.t < 0 || now_utc - o.t > max_age_s || o.t - now_utc > 3600) continue;
		o.foF2 = num_or_string(e["fof2"], 0);
		if (!(o.foF2 > 0.5 && o.foF2 < 30)) continue;
		o.m3000 = num_or_string(e["md"], 0);
		if (!(o.m3000 > 1.5 && o.m3000 < 5)) o.m3000 = 0;
		const double cs = num_or_string(e["cs"], -1);
		o.conf = cs < 0 ? 0.5 : cs / 100.0;
		if (cs >= 0 && cs < 25) continue;
		if (o.conf > 1) o.conf = 1;
		out->push_back(o);
	}
	return out;
}

inline bool parse_essn(const Json &j, double &v, double &t)
{
	const Json &a = j["24h"];
	if (a.type != Json::Array || a.arr.empty()) return false;
	const Json &last = a.arr.back();
	v = last["ssn"].number_or(-1);
	t = last["time"].number_or(0);
	return v >= 0;
}

// Refresh what is due (or everything, with force) and read both files. allow_network = false reads the
// cache only. now_utc: the wall clock (measurement ages are real ages, not simulated time).
inline Live load(const std::string &cache_dir, bool allow_network, const swpc::Log &log, double now_utc,
                 bool force = false, double max_age_s = 6 * 3600.0)
{
	Live live;
	live.obs = std::make_shared<hfsim::prop::IonoObsSet>();
	::mkdir(cache_dir.c_str(), 0755);
	struct File { const char *url, *name; std::string body; double age; bool fresh; };
	File files[2] = {{"https://prop.kc2g.com/api/stations.json", "kc2g-stations.json", "", -1, false},
	                 {"https://prop.kc2g.com/api/essn.json", "kc2g-essn.json", "", -1, false}};
	for (File &f : files) {
		const std::string path = cache_dir + "/" + f.name;
		f.age = swpc::file_age_s(path);
		if (allow_network && (force || f.age < 0 || f.age >= 900)) {
			std::string body, err;
			bool ok = swpc::http_get(f.url, body, err);
			if (ok) { try { (void)Json::parse(body); } catch (const std::exception &e) { ok = false; err = e.what(); } }
			if (ok) {
				if (!swpc::write_file_atomic(path, body)) log(std::string("kc2g: could not write cache ") + path);
				f.body = body; f.age = 0; f.fresh = true;
				continue;
			}
			log(std::string("kc2g: ") + f.name + " fetch failed (" + err + ")" +
			    (f.age >= 0 ? "; using the cached copy" : "; no cached copy"));
		}
		if (f.age >= 0 && !swpc::read_file(path, f.body)) f.age = -1;
	}
	if (files[0].age >= 0) {
		try {
			live.obs = parse_stations(Json::parse(files[0].body), now_utc, max_age_s, live.stations_total);
			live.source = files[0].fresh ? "kc2g" : "cache";
			live.age_s = files[0].age;
		} catch (const std::exception &e) { log(std::string("kc2g: stations file unreadable: ") + e.what()); }
	}
	if (files[1].age >= 0) {
		try {
			double v, t;
			if (parse_essn(Json::parse(files[1].body), v, t) && now_utc - t < 2 * 86400.0) { live.essn = v; live.essn_t = t; }
		} catch (const std::exception &e) { log(std::string("kc2g: eSSN file unreadable: ") + e.what()); }
	}
	return live;
}

}  // namespace kc2g
}  // namespace atmos
