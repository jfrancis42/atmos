#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Compare atmos and VOACAP over the calibration grid. SNR: VOACAP median SNR is in 1 Hz (dB-Hz);
atmos's is in 3 kHz, so VOACAP - 34.8 dB is compared. Only cases VOACAP calls at least half-open
(MUFday >= 0.5) and both sides above -20 dB enter the SNR statistics; 'open' = SNR(3 kHz) >= 10 dB."""
import csv, sys, statistics as st, math
from collections import defaultdict
v = list(csv.DictReader(open('voa.csv'))); a = list(csv.DictReader(open(sys.argv[1] if len(sys.argv) > 1 else 'atmos.csv')))
assert len(v) == len(a)
def band(d):
    d = int(d); return 'NVIS <=150' if d <= 150 else '400-800' if d <= 800 else '1500-3000' if d <= 3000 else '6000'
muf = defaultdict(list); snr = defaultdict(list); agree = defaultdict(lambda: [0, 0, 0, 0])
for x, y in zip(v, a):
    assert x['hour'] == y['hour'] and abs(float(x['freq']) - float(y['freq'])) < 0.01
    b = band(x['dist'])
    vm, am = float(x['muf']), float(y['a_muf'])
    if vm > 0 and am > 0 and abs(float(x['freq']) - 3.6) < 0.01: muf[b].append(math.log(am / vm))
    vs = float(x['snr_dbhz']) - 34.8 if x['snr_dbhz'] not in ('', 'None') else -99
    asn = float(y['a_snr3k'])
    md = float(x['mufday']) if x['mufday'] not in ('', 'None') else 0
    if md >= 0.5 and vs > -20 and asn > -20: snr[(b, float(x['freq']) < 9)].append(asn - vs)
    k = agree[b]; vo, ao = vs >= 10, asn >= 10
    k[0] += 1; k[1] += vo == ao; k[2] += vo; k[3] += ao
print(f"{'band':12s} | MUF atmos/VOACAP (median, IQR) | SNR atmos-VOACAP dB low bands / high bands (median, IQR) | open (SNR>=10) agree, VOACAP open, atmos open")
for b in ['NVIS <=150', '400-800', '1500-3000', '6000']:
    m = sorted(muf[b]); q = lambda s, p: s[int(p * (len(s) - 1))] if s else float('nan')
    lo = sorted(snr[(b, True)]); hi = sorted(snr[(b, False)]); k = agree[b]
    print(f"{b:12s} | x{math.exp(q(m,.5)):.2f} ({math.exp(q(m,.25)):.2f}-{math.exp(q(m,.75)):.2f}) | {q(lo,.5):+5.1f} ({q(lo,.25):+.1f}..{q(lo,.75):+.1f}) n={len(lo):5d} / {q(hi,.5):+5.1f} ({q(hi,.25):+.1f}..{q(hi,.75):+.1f}) n={len(hi):5d} | {100*k[1]/k[0]:.0f}%  {100*k[2]/k[0]:.0f}%  {100*k[3]/k[0]:.0f}%")
