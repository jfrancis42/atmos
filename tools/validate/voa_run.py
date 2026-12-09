#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
"""Run VOACAP (voacapl) over a grid of circuits and write voa.csv.
Grid: 3 origins x 7 distances (bearing 60 deg) x 4 months x 2 sunspot numbers, 24 hours, 8 frequencies.
Isotropic antennas, 100 W, residential man-made noise (-145 dBW at 3 MHz), METHOD 20, CCIR maps."""
import math, os, subprocess, sys, csv
VOA = '/build/voacapl-inst/bin/voacapl'; ITS = os.path.expanduser('~/itshfbc')
ORIGINS = [('Franktown', 39.40, -104.75), ('Dourbes', 50.10, 4.60), ('Canberra', -35.30, 149.00)]
DIST = [50, 150, 400, 800, 1500, 3000, 6000]
MONTHS = [3, 6, 9, 12]; SSNS = [20, 100]
FREQS = [3.6, 5.35, 7.2, 10.1, 14.2, 18.1, 21.2, 28.4]
def dest(lat, lon, brg, d):
    R = 6371.0; a = math.radians(lat); b = math.radians(lon); t = math.radians(brg); dr = d / R
    la = math.asin(math.sin(a)*math.cos(dr) + math.cos(a)*math.sin(dr)*math.cos(t))
    lo = b + math.atan2(math.sin(t)*math.sin(dr)*math.cos(a), math.cos(dr) - math.sin(a)*math.sin(la))
    return math.degrees(la), (math.degrees(lo) + 540) % 360 - 180
def ll(v, p, n): return f'{abs(v):6.2f}{p if v >= 0 else n}'
def deck(o, d, month, ssn):
    la1, lo1 = o[1], o[2]; la2, lo2 = dest(la1, lo1, 60, d)
    fr = ''.join(f'{f:5.2f}' for f in FREQS) + ' 0.00' * (11 - len(FREQS))
    return la2, lo2, f"""COMMENT    atmos calibration
LINEMAX      55       number of lines-per-page
COEFFS    CCIR
TIME          1   24    1    1
MONTH      2026{month:5.2f}
SUNSPOT   {ssn:5.0f}.
LABEL     {o[0]:<20s}{d:>6d}KM
CIRCUIT   {abs(la1):5.2f}{'N' if la1>=0 else 'S'}{abs(lo1):9.2f}{'E' if lo1>=0 else 'W'}{abs(la2):9.2f}{'N' if la2>=0 else 'S'}{abs(lo2):9.2f}{'E' if lo2>=0 else 'W'}  S     0
SYSTEM       1. 145. 0.10  90. 73.0 3.00 0.10
FPROB      1.00 1.00 1.00 0.00
ANTENNA       1    1    2   30     0.000[default/isotrope     ]  0.0    0.1000
ANTENNA       2    2    2   30     0.000[default/isotrope     ]  0.0    0.0000
FREQUENCY {fr}
METHOD       20    0
EXECUTE
QUIT
"""
def parse(text):
    rows, blk = [], None
    for ln in text.splitlines():
        p = ln.split()
        if p and p[-1] == 'FREQ':
            vals = [float(x) for x in p[:-1]]
            blk = {'hour': int(round(vals[0])), 'muf': vals[1], 'f': vals[2:2 + len(FREQS)], 'lines': {}}
            rows.append(blk); continue
        if blk is not None and len(p) > 2 and p[-2] in ('S', 'N') and p[-1] == 'DBW':
            blk['lines'][p[-2] + 'DBW'] = [None if x == '-' else float(x) for x in p[:-2]][1:1 + len(FREQS)]
            continue
        if blk is not None and p and p[-1] in ('MODE', 'MUFday', 'SNR', 'LOSS', 'TANGLE', 'REL'):
            key = p[-1]
            if key == 'MODE':
                body = ln[:ln.rfind('MODE')]
                vals = [body[8 + 5 * i: 8 + 5 * (i + 1)].strip() for i in range(len(FREQS))]
            else:
                vals = [None if x == '-' else float(x) for x in p[:-1]][1:1 + len(FREQS)]
            blk['lines'][key] = vals
    return rows
out = csv.writer(open('voa.csv', 'w', newline=''))
out.writerow(['origin', 'lat1', 'lon1', 'lat2', 'lon2', 'dist', 'month', 'ssn', 'hour', 'muf', 'freq', 'mode', 'mufday', 'snr_dbhz', 'loss', 'tangle', 's_dbw', 'n_dbw'])
for o in ORIGINS:
    for d in DIST:
        for month in MONTHS:
            for ssn in SSNS:
                la2, lo2, txt = deck(o, d, month, ssn)
                open(os.path.join(ITS, 'run', 'voacapx.dat'), 'w').write(txt)
                subprocess.run([VOA, ITS], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
                for b in parse(open(os.path.join(ITS, 'run', 'voacapx.out')).read()):
                    L = b['lines']
                    for i, f in enumerate(FREQS):
                        out.writerow([o[0], o[1], o[2], f'{la2:.4f}', f'{lo2:.4f}', d, month, ssn, b['hour'] % 24, b['muf'], f,
                                      L.get('MODE', [''] * 8)[i], L['MUFday'][i], L['SNR'][i], L['LOSS'][i], L['TANGLE'][i], L['SDBW'][i], L['NDBW'][i]])
print('done')
