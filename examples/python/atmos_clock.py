#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Move the simulated clock or change its rate. Audio always runs in real time; the clock drives the
propagation (time of day, season). Every path is recomputed at once.

    ./atmos_clock.py --utc "2026-06-21 12:00"      # jump (UTC)
    ./atmos_clock.py --rate 60                      # one simulated hour per real minute
    ./atmos_clock.py --now                          # back to real time (now, x1)
    ./atmos_clock.py                                # just print the clock
"""
import argparse
import sys

from atmos_api import AtmosError, add_common_args, client_from_args


def main():
    p = add_common_args(argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter))
    g = p.add_mutually_exclusive_group()
    g.add_argument("--utc", help='jump to this UTC time, "YYYY-MM-DD HH:MM"')
    g.add_argument("--now", action="store_true", help="back to real time: now, rate 1")
    p.add_argument("--rate", type=float, help="clock rate, x real time (0 < rate <= 100000)")
    a = p.parse_args()
    api = client_from_args(a)
    body = {}
    if a.utc:
        body["utc"] = a.utc
    if a.now:
        body["utc"] = "now"
        body["compress"] = 1
    if a.rate is not None:
        body["compress"] = a.rate
    try:
        s = api.settings(**body) if body else api.state()
    except AtmosError as e:
        sys.exit("atmos_clock: %s" % e)
    c = s["clock"]
    print("simulated %s  x%g  %s" % (c["sim_utc"], c["compress"],
                                     "LIVE (real time)" if c["live"] else "%+.2f h from real time" % (c["offset_s"] / 3600)))


if __name__ == "__main__":
    main()
