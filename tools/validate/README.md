# Validation tools (docs/propagation.md, "Validation")

Not built by `make`; each says how to build or run it at the top.

| Tool | What it does |
|---|---|
| `iono_validate.cpp` | atmos's foF2 against an ionosonde archive (NOAA NCEI daily `STATION_YYYYDDD.dat` files) and SILSO's smoothed sunspot numbers: bias and RMS overall, by local hour, and how often foF2 clears an NVIS frequency. `ALT=ursi` uses the URSI-88 maps. Usage: `iono_validate LAT LON TZ SILSO.csv SCALE NVIS_MHZ files…` |
| `voa_run.py` | runs voacapl over a grid of circuits (3 origins × 7 distances × 4 months × 2 sunspot numbers × 24 h × 8 frequencies; isotropic antennas, 100 W, residential noise) into `voa.csv`. Needs voacapl and its `~/itshfbc` data. |
| `atmos_grid.cpp` | the same grid through atmos (`ccir` or `param`), from `voa.csv` into `atmos.csv`. Build: `g++ -O2 -std=c++17 -I../../include atmos_grid.cpp -o atmos_grid` |
| `compare.py` | atmos against VOACAP by distance band: MUF ratio, SNR difference (VOACAP's dB-Hz − 34.8 for 3 kHz), open/closed agreement. |
| `wspr_compare.py` | atmos and VOACAP against WSPR medians (SNR per mW, 2.5 kHz) by band, distance and local hour, from a JSON of `"band|dist|hour": [count, median]` built from wspr.live queries (see docs/propagation.md for the query). |
