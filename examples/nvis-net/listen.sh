#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
# listen.sh — a listening station on an atmos server: what it hears goes to your speakers (or a WAV).
#
# It registers with the server like any station (call sign, position, local noise, antenna), so you hear
# the band as it sounds at that place. It never transmits.
#
#   ./listen.sh                                  N0CALL in Franktown, Colorado, on 127.0.0.1:7374
#   ./listen.sh --lat 39.74 --lon -104.99 --noise business --host atmos.example.org --port 8080
#   ./listen.sh --server atmos.example.org        https first, then plain http (warns), as atmos-client does
#   ./listen.sh --record net.wav                 to a file instead of the speakers (Ctrl-C ends it)
#
# Options: --call CALL (default N0CALL)  --lat D --lon D (default 39.39 -104.75)
#          --noise business|residential|rural|quiet (default rural)  --antenna TYPE[,H] (default dipole,10)
#          --host H --port N (default 127.0.0.1 7374: plain http to exactly that port)
#          --server ADDR (host, host:port, https://... or http://...: atmos-client --help) [--ca-file F] [--insecure]
#          --duration S (default 0 = until stopped)
#          --record FILE.wav (no sound card needed; needs sox)  --player CMD (default: pw-play, paplay or aplay)
#
# It reconnects by itself if the connection drops (also after a frequency change on the server).
#
# Needs: atmos-client (built from ../ on first run: g++, make, and libssl-dev for https servers) and, to play live, one of pw-play
# (PipeWire), paplay (PulseAudio) or aplay (ALSA, alsa-utils).

set -u
HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
CLIENT=$ROOT/examples/atmos-client
[ -f "$ROOT/examples/Makefile" ] || CLIENT=$(command -v atmos-client || echo "$CLIENT")   # installed from the .deb

CALL=N0CALL LAT=39.39 LON=-104.75 NOISE=rural ANTENNA=dipole,10 HOST=127.0.0.1 PORT=7374 DURATION=0 RECORD= PLAYER=
SERVER= TLS=()
while [ $# -gt 0 ]; do
	case "$1" in
	--call) CALL=$2; shift ;;
	--lat) LAT=$2; shift ;;
	--lon) LON=$2; shift ;;
	--noise) NOISE=$2; shift ;;
	--antenna) ANTENNA=$2; shift ;;
	--host) HOST=$2; shift ;;
	--port) PORT=$2; shift ;;
	--server) SERVER=$2; shift ;;
	--ca-file) TLS+=(--ca-file "$2"); shift ;;
	--insecure) TLS+=(--insecure) ;;
	--duration) DURATION=$2; shift ;;
	--record) RECORD=$2; shift ;;
	--player) PLAYER=$2; shift ;;
	-h|--help) sed -n '2,22p' "$0"; exit 0 ;;
	*) echo "listen.sh: unknown option $1 (try --help)" >&2; exit 2 ;;
	esac
	shift
done

if [ ! -x "$CLIENT" ]; then
	echo "listen.sh: building atmos-client..." >&2
	make -s -C "$ROOT/examples" atmos-client >&2 2>/dev/null || { echo "listen.sh: no OpenSSL (libssl-dev): building atmos-client without https" >&2; make -s -C "$ROOT/examples" atmos-client NO_TLS=1 >&2; } ||
		{ echo "listen.sh: cannot build atmos-client (needs g++ and make)" >&2; exit 1; }
fi

if [ -n "$SERVER" ]; then WHERE=(--server "$SERVER"); else WHERE=(--host "$HOST" --port "$PORT"); fi
STATION=("${WHERE[@]}" "${TLS[@]}" --call "$CALL" --lat "$LAT" --lon "$LON" --noise "$NOISE" --antenna "$ANTENNA" --duration "$DURATION")

if [ -n "$RECORD" ]; then
	command -v sox >/dev/null || { echo "listen.sh: --record needs sox" >&2; exit 1; }
	SINK=(sox -q -t raw -r 9600 -e signed -b 16 -c 1 -L - "$RECORD")
elif [ -n "$PLAYER" ]; then
	read -r -a SINK <<< "$PLAYER"
elif command -v pw-play >/dev/null; then SINK=(pw-play --rate 9600 --channels 1 --format s16 -)
elif command -v paplay >/dev/null; then SINK=(paplay --raw --rate=9600 --channels=1 --format=s16le)
elif command -v aplay >/dev/null; then SINK=(aplay -q -t raw -f S16_LE -r 9600 -c 1)
else echo "listen.sh: no audio player found: install pipewire (pw-play), pulseaudio-utils (paplay) or alsa-utils (aplay), or use --record" >&2; exit 1
fi
echo "listen.sh: $CALL at $LAT, $LON listening on ${SERVER:-$HOST:$PORT}${RECORD:+, recording to $RECORD} (Ctrl-C to stop)" >&2

# The client feeds the player (or sox) through a FIFO, so stopping this script stops only the client:
# the player drains and sox finishes the WAV header.
FIFO=$(mktemp -u "${TMPDIR:-/tmp}/atmos-listen.XXXXXX")
mkfifo "$FIFO" || exit 1
"${SINK[@]}" < "$FIFO" & SINK_PID=$!
"$CLIENT" "${STATION[@]}" --stdout --agc > "$FIFO" & CLIENT_PID=$!   # --agc: a radio's AGC, so the static is heard between overs
trap 'kill $CLIENT_PID 2>/dev/null' INT TERM
while kill -0 $CLIENT_PID 2>/dev/null; do wait $CLIENT_PID; done
wait $SINK_PID
rm -f "$FIFO"
