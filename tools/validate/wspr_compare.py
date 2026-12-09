# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
import csv, json, sys
from collections import defaultdict
W=json.load(open(sys.argv[2] if len(sys.argv) > 2 else 'dec.json'))
v=list(csv.DictReader(open('voa.csv'))); a=list(csv.DictReader(open(sys.argv[1])))
bandof={3.6:3,7.2:7,10.1:10,14.2:14}; binof={50:'0050',150:'0150',400:'0300',800:'0600',1500:'1000',3000:'2000'}
A=defaultdict(list); V=defaultdict(list)
for x,y in zip(v,a):
    if x['month']!='12' or x['ssn']!='100' or x['origin'] not in ('Franktown','Dourbes'): continue
    f=round(float(x['freq']),1); d=int(x['dist'])
    if f not in bandof or d not in binof: continue
    lh=int(round(int(x['hour'])+(float(x['lon1'])+float(x['lon2']))/30))%24
    k=(bandof[f],binof[d],lh)
    asn=float(y['a_snr3k']); A[k].append(asn-50+0.8 if asn>-900 else -99)
    vs=float(x['snr_dbhz']) if x['snr_dbhz'] not in ('','None') else -99; V[k].append(vs-34.0-50)
med=lambda z: sorted(z)[len(z)//2] if z else float('nan')
for m,S in (('atmos',A),('VOACAP',V)):
    for b in (3,7,10,14):
        out=[]
        for grp,dbs in (('<=300',('0050','0150')),('300-1000',('0300','0600')),('1000-4000',('1000','2000'))):
            day=[];night=[]
            for db in dbs:
                for h in range(24):
                    w=W.get(f'{b}|{db}|{h}')
                    if not w or w[0]<200 or not S[(b,db,h)]: continue
                    mv=med(S[(b,db,h)])
                    if mv<-90: continue
                    (day if 9<=h<=15 else night if (h>=20 or h<=5) else []).append(mv-w[1])
            out.append(f'{grp}: day {med(day):+5.1f} night {med(night):+5.1f}')
        print(f'{m:6s} {b:2d}m  '+' | '.join(out))
