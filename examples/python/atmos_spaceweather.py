#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Set manual space weather, or go back to live SWPC values.

    ./atmos_spaceweather.py manual --sfi 180 --kp 5        # manual values (R12 derived from SFI unless --ssn)
    ./atmos_spaceweather.py swpc                            # back to SWPC: clears manual values, fetches now
    ./atmos_spaceweather.py show                            # what is in use, and where it came from
    ./atmos_spaceweather.py iono --foF2 9.5 --clear foE     # ionosphere overrides (set and/or clear)

Changes need the token on a server run with --web-token (--token or $ATMOS_WEB_TOKEN).
"""
import argparse
import sys
import time

from atmos_api import AtmosError, add_common_args, client_from_args


def show(s):
    w = s["wx"]
    print("source %s" % w["source"])
    for k, label in (("sfi", "SFI"), ("kp", "Kp"), ("r12", "R12")):
        print("  %-4s %7.2f  [%s] %s" % (label, w[k]["value"], w[k]["source"], w[k]["text"]))
    io = s["iono"]
    over = ["%s=%g" % (k, io[k]["override"]) for k in ("foF2", "foE", "hmF2", "foEs", "muf3000") if io[k]["override"] is not None]
    print("  ionosphere overrides: %s" % (", ".join(over) if over else "none (model)"))


def main():
    p = add_common_args(argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter))
    sub = p.add_subparsers(dest="cmd", required=True)
    m = sub.add_parser("manual", help="manual space weather")
    m.add_argument("--sfi", type=float, help="10.7 cm solar flux, 50-400")
    m.add_argument("--kp", type=float, help="planetary K index, 0-9")
    m.add_argument("--ssn", type=float, help="smoothed sunspot number R12, 0-400 (default: derived from SFI)")
    sw = sub.add_parser("swpc", help="back to live SWPC values (fetch now)")
    sw.add_argument("--wait", type=float, default=30, help="seconds to wait for the fetch to finish (default 30; 0 = don't)")
    sub.add_parser("show", help="print what is in use")
    io = sub.add_parser("iono", help="ionosphere overrides")
    for k, h in (("foF2", "MHz"), ("foE", "MHz"), ("hmF2", "km"), ("foEs", "MHz"), ("muf3000", "MHz")):
        io.add_argument("--" + k, type=float, help="override %s (%s)" % (k, h))
    io.add_argument("--clear", nargs="+", default=[], metavar="NAME", help="clear these overrides (back to the model)")
    a = p.parse_args()
    api = client_from_args(a)
    try:
        if a.cmd == "show":
            s = api.state()
        elif a.cmd == "manual":
            body = {"wx_source": "manual"}
            for k in ("sfi", "kp", "ssn"):
                if getattr(a, k) is not None:
                    body[k] = getattr(a, k)
            s = api.settings(**body)
        elif a.cmd == "swpc":
            s = api.refresh_swpc()
            deadline = time.time() + a.wait
            while s["wx"]["swpc"]["fetching"] and time.time() < deadline:
                time.sleep(1)
                s = api.state()
            if s["wx"]["swpc"]["fetching"]:
                print("(the SWPC fetch is still running; values below may change)")
            for n in s["wx"]["swpc"].get("notes", []):
                print("note: " + n)
        else:
            body = {k: getattr(a, k) for k in ("foF2", "foE", "hmF2", "foEs", "muf3000") if getattr(a, k) is not None}
            for k in a.clear:
                body[k] = None
            if not body:
                p.error("iono: give at least one override or --clear")
            s = api.settings(**body)
    except AtmosError as e:
        sys.exit("atmos_spaceweather: %s" % e)
    show(s)


if __name__ == "__main__":
    main()
