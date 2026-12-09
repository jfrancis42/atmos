#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Change the band's centre frequency, or restart the band. DISRUPTIVE.

Either one disconnects EVERY connected station: its audio WebSocket gets a "closing" event saying why
(reason, new centre_khz) and closes with code 4001 (frequency change: the registration is kept) or 4002
(band restart: every registration is dropped). Overs in progress are cut off. atmos 2.x clients
(atmos-client, atmos-radio, atmos_station.py) reconnect by themselves within a second or two; anything else
has to reconnect on its own. With --state on the server the new frequency survives a server restart. Do not
run this in a loop: the server allows one band restart every 3 s (429 otherwise), and every one drops everybody.

    ./atmos_frequency.py 7200            # shows who would be disconnected, asks before doing it
    ./atmos_frequency.py 7200 --yes      # no question (scripts)
    ./atmos_frequency.py --restart       # restart the band at the current frequency
    ./atmos_frequency.py                 # just print the frequency
"""
import argparse
import sys

from atmos_api import AtmosError, add_common_args, client_from_args, khz


def main():
    p = add_common_args(argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter))
    p.add_argument("khz", nargs="?", type=float, help="new centre frequency, 1000-30000 kHz")
    p.add_argument("--restart", action="store_true", help="restart the band at the current frequency instead")
    p.add_argument("--yes", action="store_true", help="do not ask for confirmation")
    a = p.parse_args()
    if a.restart and a.khz is not None:
        p.error("give a frequency or --restart, not both")
    api = client_from_args(a)
    try:
        s = api.state()
        if a.khz is None and not a.restart:
            print("%s kHz, %d station(s) connected" % (khz(s["centre_khz"]), len(s["stations"])))
            return
        # ask the server what would happen (without "confirm" it only explains, with a 409)
        try:
            r = api.set_frequency(a.khz) if not a.restart else api.restart()
            if not r.get("changed", True):
                print("already on %s kHz: nothing to do" % khz(r["centre_khz"]))
                return
        except AtmosError as e:
            if e.status != 409:
                raise
            print("WARNING: " + e.message)
            calls = e.body.get("calls", [])
            if calls:
                print("  on the air now: " + ", ".join(calls))
        if not s.get("state_file") and not a.restart:
            print("  note: the server runs without --state; a server restart returns to its command-line frequency")
        if not a.yes:
            if not sys.stdin.isatty():
                sys.exit("atmos_frequency: not confirmed (no terminal to ask on); use --yes")
            ans = input("Type yes to go ahead: ").strip().lower()
            if ans != "yes":
                sys.exit("atmos_frequency: cancelled")
        r = api.set_frequency(a.khz, confirm=True) if not a.restart else api.restart(confirm=True)
    except AtmosError as e:
        sys.exit("atmos_frequency: %s" % e)
    print("%s: now on %s kHz, %d station(s) disconnected" % ("restarted" if a.restart else "moved", khz(r["centre_khz"]), r.get("disconnected", 0)))


if __name__ == "__main__":
    main()
