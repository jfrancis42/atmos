#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Watch the band live: who is on the air, who is transmitting, and the SNR of each path a transmitting
station is heard on. Polls GET /api/state. Read-only. Ctrl-C to stop.

    ./atmos_watch.py                       # print changes as they happen
    ./atmos_watch.py --interval 0.5 --all  # print every poll, all paths
    ./atmos_watch.py --count 3             # three polls, then exit
"""
import argparse
import sys
import time

from atmos_api import AtmosError, add_common_args, client_from_args, khz


def describe(s, all_paths):
    calls = {x["id"]: x["call"] for x in s["stations"]}
    tx = [x for x in s["stations"] if x["keyed"]]
    lines = ["%s UTC (sim)  %s kHz  %d on the air, %s" % (
        s["clock"]["sim_utc"][11:19], khz(s["centre_khz"]), len(s["stations"]),
        "transmitting: " + ", ".join(x["call"] for x in tx) if tx else "nobody transmitting")]
    show = s["paths"] if all_paths else [p for p in s["paths"] if any(t["id"] == p["from"] for t in tx)]
    for p in sorted(show, key=lambda p: -p["snr_db"]):
        snr = "  none " if p["snr_db"] <= -900 else "%+6.1f dB" % p["snr_db"]
        lines.append("    %-10s -> %-10s %s  %-8s %s" % (calls.get(p["from"], "?"), calls.get(p["to"], "?"), snr, p["verdict"],
                                                       "" if p["audible"] else "(silent: below the cut-off)"))
    return "\n".join(lines)


def main():
    p = add_common_args(argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter))
    p.add_argument("--interval", type=float, default=1.0, help="seconds between polls (default 1; minimum 0.2)")
    p.add_argument("--count", type=int, default=0, help="stop after this many polls (default: run until Ctrl-C)")
    p.add_argument("--all", action="store_true", help="print every poll and every path, not only changes and transmitting stations")
    a = p.parse_args()
    api = client_from_args(a)
    last, n = None, 0
    try:
        while True:
            try:
                text = describe(api.state(), a.all)
            except AtmosError as e:
                text = "(%s)" % e
            # the clock changes every poll; compare the rest to print only real changes
            key = text.split("  ", 1)[1] if "  " in text else text
            if a.all or key != last:
                print(text, flush=True)
                last = key
            n += 1
            if a.count and n >= a.count:
                break
            time.sleep(max(0.2, a.interval))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
