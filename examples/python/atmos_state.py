#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Print a readable summary of an atmos server: frequency, clock, space weather and its sources, the
ionosphere, connected stations and path SNRs. Read-only.

    ./atmos_state.py --url http://atmos:8080
    ./atmos_state.py --json          # the raw GET /api/state
"""
import argparse
import json
import sys

from atmos_api import AtmosError, add_common_args, client_from_args, khz


def summary(s):
    out = []
    c, w, io = s["clock"], s["wx"], s["iono"]
    out.append("atmos %s at %s" % (s["version"], s.get("_url", "")))
    out.append("  frequency   %s kHz (segment %s - %s kHz)" % (khz(s["centre_khz"]), khz(s["segment_lo_khz"]), khz(s["segment_hi_khz"])))
    clock = "LIVE (real time)" if c["live"] else "simulated, x%g, %+.1f h from real time" % (c["compress"], c["offset_s"] / 3600)
    out.append("  clock       %s UTC  %s" % (c["sim_utc"].replace("T", " ").rstrip("Z"), clock))
    out.append("  space wx    source %s" % w["source"])
    for k, label in (("sfi", "SFI"), ("kp", "Kp"), ("r12", "R12")):
        v = w[k]
        out.append("    %-4s %7.2f   [%s] %s" % (label, v["value"], v["source"], v["text"]))
    sw = w["swpc"]
    if sw["available"]:
        out.append("    last SWPC load %s%s" % (sw["loaded_utc"], "  (fetching now)" if sw["fetching"] else ""))
    out.append("  ionosphere  at %s (%.1f, %.1f)" % (io["ref"]["what"], io["ref"]["lat"], io["ref"]["lon"]))
    for k, unit in (("foF2", "MHz"), ("foE", "MHz"), ("hmF2", "km"), ("foEs", "MHz"), ("muf3000", "MHz")):
        e = io[k]
        out.append("    %-8s %7.2f %-3s %s" % (k, e["value"], unit, "OVERRIDE" if e["override"] is not None else "model"))
    es = s["sporadic_e"]
    out.append("  sporadic E  %s (seed %d)" % ("random patches on" if es["random"] else "off", es["seed"]))
    st = s["stations"]
    out.append("  stations    %d of %d" % (len(st), s["stats"]["max_stations"]))
    for x in st:
        out.append("    %-10s %s  %7.2f %8.2f  %-11s %4.0f W  floor %6.1f dBm" % (
            x["call"], "TX" if x["keyed"] else "rx", x["lat"], x["lon"], x["noise"], x["tx_w"], x["noise_dbm_3k"]))
    calls = {x["id"]: x["call"] for x in st}
    if s["paths"]:
        out.append("  paths       (transmitter -> receiver, SNR in 3 kHz)")
        for p in sorted(s["paths"], key=lambda p: (calls.get(p["from"], ""), calls.get(p["to"], ""))):
            snr = "   none" if p["snr_db"] <= -900 else "%+6.1f dB" % p["snr_db"]
            out.append("    %-10s -> %-10s %s  %-8s %-6s %6.0f km" % (calls.get(p["from"], "?"), calls.get(p["to"], "?"), snr, p["verdict"], p["mode"], p["dist_km"]))
    lr = s.get("last_restart")
    if lr:
        out.append("  last band restart %s (%s, %d disconnected)" % (lr["utc"], lr["reason"], lr["disconnected"]))
    out.append("  changes     %s" % ("saved to " + s["state_file"]["path"] if s.get("state_file") else "not saved (server has no --state)"))
    au = s.get("auth", {})
    if au.get("login"):
        w = "need the login" + (" or the token" if au.get("token") else "") + ("; reads too" if au.get("reads_need_login") else "; reads are open")
    elif s["auth_required"]:
        w = "need the token"
    else:
        w = "OPEN (no login or token on this server)"
    out.append("  writes      %s" % w)
    return "\n".join(out)


def main():
    p = add_common_args(argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter))
    p.add_argument("--json", action="store_true", help="print the raw JSON state instead")
    a = p.parse_args()
    try:
        s = client_from_args(a).state()
    except AtmosError as e:
        sys.exit("atmos_state: %s" % e)
    if a.json:
        print(json.dumps(s, indent=2))
    else:
        s["_url"] = a.url
        print(summary(s))


if __name__ == "__main__":
    main()
