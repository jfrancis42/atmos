#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
# nvis-net.sh — a simulated amateur radio net on an atmos band, with synthesized voices.
#
# It starts a private atmos-server on this machine, then plays a net file: each transmission is sent by
# its station (call sign, position, antenna and power) through the simulated band, one over after
# another, and a listening station hears it. With atmos-radio installed (or built beside atmos), every
# station is an atmos-radio, a real SSB transceiver (LSB, filters, AGC), and yours opens with its front
# panel and waterfall; without it, atmos-client sends and listen.sh plays the raw band. Every
# transmission starts and ends with
# the station's call sign and town, so you can judge the signal from each place.
#
# The default net (douglas-county.net) is a Tuesday-morning 40 m NVIS net on 7242 kHz in Colorado: nine
# stations from 2 W to 100 W, one of them on a vertical; the listener is in Franktown. About 13 minutes.
#
#   ./nvis-net.sh                          the net at 10:00 local time today (America/Denver)
#   ./nvis-net.sh --at 08:00               in winter, 40 m NVIS opens around 09:00: expect static
#   ./nvis-net.sh --record net.wav         to a WAV instead of the speakers (no sound card or window)
#   ./nvis-net.sh --audio-out "USB"        your radio's speaker/microphone devices (atmos-radio --list-audio)
#   ./nvis-net.sh --station-loss 20        more static, like a quiet rural station (default 15 dB; 0 = the bare model)
#   ./nvis-net.sh --no-radio               don't use atmos-radio: atmos-client and listen.sh
#   ./nvis-net.sh --no-listen              no listener: connect your own client to 127.0.0.1:7374
#   ./nvis-net.sh --install-piper          set up Piper voices (python3 venv + an 80 MB model), then run
#
# Options: --net FILE  --khz F (default 7242)  --at HH:MM  --date YYYY-MM-DD  --tz ZONE (default
#          America/Denver)  --port N (default 7374)  --listen-lat D --listen-lon D --listen-noise CAT
#          --render-only (make the voice files and exit)
#
# atmos-radio: https://github.com/jfrancis42/atmos-radio (a .deb or AppImage on its releases page).
# Needs: bash, g++ and make (builds atmos-server and atmos-client on first run; libcurl development
# files for live space weather, else it builds without them; libssl-dev for https in atmos-client, else
# it builds without: this demo's own server is plain http on 127.0.0.1), sox, and a voice: Piper (--install-piper,
# needs python3 with venv) or espeak-ng. To play live: pw-play, paplay or aplay. See the README.

set -u
HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SERVER_BIN=$ROOT/server/atmos-server
CLIENT_BIN=$ROOT/examples/atmos-client
# installed from the .deb (no source tree beside the script): use the installed programs
if [ ! -f "$ROOT/server/Makefile" ]; then
	SERVER_BIN=$(command -v atmos-server || echo "$SERVER_BIN"); CLIENT_BIN=$(command -v atmos-client || echo "$CLIENT_BIN")
fi
# atmos-radio: installed, or built in a checkout beside atmos's
RADIO_BIN=$(command -v atmos-radio || true)
[ -n "$RADIO_BIN" ] || { [ -x "$ROOT/../atmos-radio/atmos-radio" ] && RADIO_BIN=$ROOT/../atmos-radio/atmos-radio; }

NET=$HERE/douglas-county.net KHZ=7242 AT=10:00 DATE= TZ_NAME=America/Denver PORT=7374
LISTEN=1 RECORD= RENDER_ONLY=0 INSTALL_PIPER=0 LLAT=39.39 LLON=-104.75 LNOISE=rural USE_RADIO=1 AIN= AOUT= SLOSS=
while [ $# -gt 0 ]; do
	case "$1" in
	--net) NET=$2; shift ;;
	--khz) KHZ=$2; shift ;;
	--at) AT=$2; shift ;;
	--date) DATE=$2; shift ;;
	--tz) TZ_NAME=$2; shift ;;
	--port) PORT=$2; shift ;;
	--no-listen) LISTEN=0 ;;
	--no-radio) USE_RADIO=0 ;;
	--audio-in) AIN=$2; shift ;;
	--station-loss) SLOSS=$2; shift ;;
	--audio-out) AOUT=$2; shift ;;
	--record) RECORD=$2; shift ;;
	--listen-lat) LLAT=$2; shift ;;
	--listen-lon) LLON=$2; shift ;;
	--listen-noise) LNOISE=$2; shift ;;
	--render-only) RENDER_ONLY=1 ;;
	--install-piper) INSTALL_PIPER=1 ;;
	-h|--help) sed -n '2,33p' "$0"; exit 0 ;;
	*) echo "nvis-net.sh: unknown option $1 (try --help)" >&2; exit 2 ;;
	esac
	shift
done
[ -f "$NET" ] || { echo "nvis-net.sh: no net file $NET" >&2; exit 2; }
[ -n "$RADIO_BIN" ] || USE_RADIO=0
# atmos-radio stations: the band's segment runs centre-1.5 .. centre+3.3 kHz, so an LSB dial on $KHZ needs
# the centre 1.5 kHz below it (the passband, $KHZ-2.7 .. $KHZ-0.3, then sits inside the segment)
SERVER_KHZ=$KHZ
[ $USE_RADIO = 1 ] && SERVER_KHZ=$(awk -v k="$KHZ" 'BEGIN{print k - 1.5}')
command -v sox >/dev/null && command -v soxi >/dev/null || { echo "nvis-net.sh: needs sox (the sox package)" >&2; exit 1; }

DATA=${XDG_DATA_HOME:-$HOME/.local/share}/atmos/nvis-net
CACHE=${XDG_CACHE_HOME:-$HOME/.cache}/atmos/nvis-net
mkdir -p "$CACHE"

# ---------------------------------------------------------------- build what is missing
if [ ! -x "$SERVER_BIN" ]; then
	echo "Building atmos-server..."
	make -s -C "$ROOT/server" 2>/dev/null || { echo "  (no libcurl: building without live space weather)"; make -s -C "$ROOT/server" NO_CURL=1; } ||
		{ echo "nvis-net.sh: cannot build atmos-server (needs g++ and make)" >&2; exit 1; }
fi
if [ ! -x "$CLIENT_BIN" ]; then
	echo "Building atmos-client..."
	make -s -C "$ROOT/examples" atmos-client 2>/dev/null || { echo "  (no OpenSSL: building atmos-client without https)"; make -s -C "$ROOT/examples" atmos-client NO_TLS=1; } ||
		{ echo "nvis-net.sh: cannot build atmos-client" >&2; exit 1; }
fi

# ---------------------------------------------------------------- voices
MODEL=$DATA/voices/en_US-libritts_r-medium.onnx
PIPER=
if [ $INSTALL_PIPER = 1 ] && { [ ! -x "$DATA/venv/bin/piper" ] || [ ! -f "$MODEL" ]; }; then
	echo "Setting up Piper in $DATA..."
	mkdir -p "$DATA/voices"
	{ [ -x "$DATA/venv/bin/piper" ] || { python3 -m venv "$DATA/venv" && "$DATA/venv/bin/pip" install -q piper-tts; }; } &&
	{ [ -f "$MODEL" ] || "$DATA/venv/bin/python3" -m piper.download_voices --download-dir "$DATA/voices" en_US-libritts_r-medium; } ||
		echo "  Piper setup failed: falling back to espeak-ng."
fi
if [ -x "$DATA/venv/bin/piper" ] && [ -f "$MODEL" ]; then PIPER=$DATA/venv/bin/piper
elif command -v piper >/dev/null && [ -f "$MODEL" ]; then PIPER=piper
fi
if [ -z "$PIPER" ]; then
	command -v espeak-ng >/dev/null || { echo "nvis-net.sh: no voice: install espeak-ng, or run with --install-piper" >&2; exit 1; }
	echo "Voices: espeak-ng (for natural voices: --install-piper)."
fi

# ---------------------------------------------------------------- read the net
declare -A CALL SPOKEN TOWN LAT LON ANT WATTS PSPK EVOICE
declare -a KIND ARG TEXT
while IFS='|' read -r k a b c d e f g h i j; do
	case "$k" in ''|'#'*) continue ;; esac
	if [ "$k" = STATION ]; then
		CALL[$a]=$b; SPOKEN[$a]=$c; TOWN[$a]=$d; LAT[$a]=$e; LON[$a]=$f; ANT[$a]=$g; WATTS[$a]=$h; PSPK[$a]=$i; EVOICE[$a]=$j
	elif [ "$k" = PAUSE ]; then KIND+=(pause); ARG+=("$a"); TEXT+=("")
	else
		[ -n "${CALL[$k]:-}" ] || { echo "nvis-net.sh: $NET: line for unknown station $k" >&2; exit 2; }
		KIND+=(tx); ARG+=("$k"); TEXT+=("$a")
	fi
done < "$NET"

# render KEY TEXT -> path of a 9600 Hz mono 16-bit WAV, band-limited and compressed like SSB speech
render() {
	local k=$1 text="${SPOKEN[$1]}, ${TOWN[$1]}. $2 ${SPOKEN[$1]}, ${TOWN[$1]}."
	local engine=espeak:${EVOICE[$k]}; [ -n "$PIPER" ] && engine=piper:${PSPK[$k]}
	local h; h=$(printf '%s|%s' "$engine" "$text" | sha1sum | cut -c1-16)
	local out=$CACHE/$h.wav raw=$CACHE/$h.raw.wav
	if [ ! -s "$out" ]; then
		if [ -n "$PIPER" ]; then
			printf '%s\n' "$text" | "$PIPER" -m "$MODEL" -s "${PSPK[$k]}" --length-scale 1.12 -f "$raw" >/dev/null 2>&1
		else
			espeak-ng -v "en-us+${EVOICE[$k]}" -s 155 -w "$raw" "$text"
		fi
		sox "$raw" -r 9600 -c 1 -b 16 "$out" highpass 300 lowpass 2700 compand 0.02,0.2 -60,-60,-30,-15,0,-6 -6 gain -n -3 pad 0.2 0.3 ||
			{ echo "nvis-net.sh: could not make the voice for: $text" >&2; return 1; }
		rm -f "$raw"
	fi
	printf '%s' "$out"
}

echo "Rendering the voices (cached after the first run)..."
declare -a FILE LEN
total=0
for i in "${!KIND[@]}"; do
	if [ "${KIND[$i]}" = pause ]; then FILE+=(""); LEN+=("${ARG[$i]}"); total=$(awk -v t=$total -v a="${ARG[$i]}" 'BEGIN{print t + a}'); continue; fi
	f=$(render "${ARG[$i]}" "${TEXT[$i]}") || exit 1
	l=$(soxi -D "$f")
	FILE+=("$f"); LEN+=("$l"); total=$(awk -v t=$total -v l=$l 'BEGIN{print t + l + 4}')
done
awk -v t=$total 'BEGIN{printf "The net runs about %.0f minutes.\n", t / 60}'
[ $RENDER_ONLY = 1 ] && exit 0

# ---------------------------------------------------------------- the band
[ -n "$DATE" ] || DATE=$(TZ=$TZ_NAME date +%F)
EPOCH=$(TZ=$TZ_NAME date -d "$DATE $AT" +%s) || { echo "nvis-net.sh: bad --date/--at" >&2; exit 2; }
UTC=$(date -u -d "@$EPOCH" +"%F %H:%M")   # not date -u -d "...": -u would read the local time as UTC
SERVER_PID= LISTEN_PID= TX_PID=
cleanup() {
	[ -n "$TX_PID" ] && kill "$TX_PID" 2>/dev/null
	[ -n "$LISTEN_PID" ] && { kill "$LISTEN_PID" 2>/dev/null; wait "$LISTEN_PID" 2>/dev/null; }
	[ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null
}
trap 'cleanup; exit 130' INT TERM
trap cleanup EXIT

"$SERVER_BIN" --khz "$SERVER_KHZ" --utc "$UTC" ${SLOSS:+--station-loss "$SLOSS"} --wx swpc --cache "${XDG_CACHE_HOME:-$HOME/.cache}/atmos" --bind 127.0.0.1 --port "$PORT" > "$CACHE/server.log" 2>&1 &
SERVER_PID=$!
sleep 2
kill -0 $SERVER_PID 2>/dev/null || { echo "nvis-net.sh: atmos-server did not start:" >&2; cat "$CACHE/server.log" >&2; exit 1; }
echo "Band: $KHZ kHz, $DATE $AT $TZ_NAME ($UTC UTC), $(grep -o 'SFI [0-9]*' "$CACHE/server.log" | head -1)."

if [ $LISTEN = 1 ] && [ $USE_RADIO = 1 ]; then
	R=("$RADIO_BIN" --server "127.0.0.1:$PORT" --call LISTENER --lat "$LLAT" --lon "$LLON" --noise "$LNOISE"
	   --antenna dipole --power 5 --mode lsb --khz "$KHZ")
	if [ -n "$RECORD" ]; then
		R+=(--headless --duration 86400 --rec "$RECORD")   # stopped when the net closes
	else
		# no display in this shell (ssh, tmux): use the desktop session's, if there is one
		export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
		if [ -z "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then
			W=$(ls "$XDG_RUNTIME_DIR" 2>/dev/null | grep -m1 -x "wayland-[0-9]*")
			if [ -n "$W" ]; then export WAYLAND_DISPLAY=$W; elif [ -e /tmp/.X11-unix/X0 ]; then export DISPLAY=:0; fi
		fi
		[ -n "$AIN" ] && R+=(--in "$AIN"); [ -n "$AOUT" ] && R+=(--out "$AOUT")
	fi
	"${R[@]}" > "$CACHE/radio.log" 2>&1 &
	LISTEN_PID=$!
	sleep 3
	kill -0 $LISTEN_PID 2>/dev/null || { echo "nvis-net.sh: atmos-radio did not start:" >&2; tail -5 "$CACHE/radio.log" >&2; exit 1; }
	echo "Your radio is open on $KHZ kHz LSB at $LLAT, $LLON${RECORD:+, recording to $RECORD}. The net starts in 5 seconds."
elif [ $LISTEN = 1 ]; then
	L=("$HERE/listen.sh" --port "$PORT" --lat "$LLAT" --lon "$LLON" --noise "$LNOISE")
	[ -n "$RECORD" ] && L+=(--record "$RECORD")
	"${L[@]}" &
	LISTEN_PID=$!
	echo "Listening at $LLAT, $LLON${RECORD:+, recording to $RECORD}. The net starts in 5 seconds."
elif [ $USE_RADIO = 1 ]; then
	echo "Connect a radio to 127.0.0.1:$PORT, $KHZ kHz LSB. The net starts in 10 seconds."; sleep 5
else
	echo "Connect a client to 127.0.0.1:$PORT. The net starts in 10 seconds."; sleep 5
fi
sleep 5

# ---------------------------------------------------------------- the net
for i in "${!KIND[@]}"; do
	if [ -n "$LISTEN_PID" ] && ! kill -0 "$LISTEN_PID" 2>/dev/null; then echo "The listener stopped: the net stops."; break; fi
	if [ "${KIND[$i]}" = pause ]; then echo "  (net control waits ${LEN[$i]} s)"; sleep "${LEN[$i]}"; continue; fi
	k=${ARG[$i]} l=${LEN[$i]}
	printf '  %-7s %-13s %3s W  %-10s (%.0f s)\n' "${CALL[$k]}" "${TOWN[$k]}" "${WATTS[$k]}" "${ANT[$k]}" "$l"
	if [ $USE_RADIO = 1 ]; then
		# an SSB transmitter: the voice goes through atmos-radio's microphone leveller and LSB modulator
		"$RADIO_BIN" --server "127.0.0.1:$PORT" --call "${CALL[$k]}" --lat "${LAT[$k]}" --lon "${LON[$k]}" \
			--antenna "${ANT[$k]}" --power "${WATTS[$k]}" --mode lsb --khz "$KHZ" --tx-wav "${FILE[$i]}" \
			--headless --ptt-at 0.3 --ptt-len "$l" --duration "$(awk -v l=$l 'BEGIN{print l + 0.8}')" \
			--tot "$(awk -v l=$l 'BEGIN{print l + 10}')" > /dev/null 2>&1 &
	else
		"$CLIENT_BIN" --port "$PORT" --call "${CALL[$k]}" --lat "${LAT[$k]}" --lon "${LON[$k]}" --antenna "${ANT[$k]}" \
			--tx-w "${WATTS[$k]}" --keying ptt --send "${FILE[$i]}" --tx-at 0.3 --no-reconnect \
			--duration "$(awk -v l=$l 'BEGIN{print l + 0.8}')" > /dev/null 2>&1 &
	fi
	TX_PID=$!
	# an over that lost its connection ends (--no-reconnect); belt and braces: never wait past its length + 10 s
	( sleep "$(awk -v l=$l 'BEGIN{print l + 10}')"; kill "$TX_PID" 2>/dev/null ) & WD_PID=$!
	wait $TX_PID; TX_PID=
	kill "$WD_PID" 2>/dev/null; wait "$WD_PID" 2>/dev/null
	sleep "$(awk -v r=$RANDOM 'BEGIN{printf "%.1f", 1.8 + (r % 15) / 10}')"
done
echo "The net is closed."
sleep 2   # the last over's tail
if [ $USE_RADIO = 1 ] && [ -n "$LISTEN_PID" ] && [ -z "$RECORD" ] && kill -0 "$LISTEN_PID" 2>/dev/null; then
	echo "Close the radio window when you're done."; wait "$LISTEN_PID"; LISTEN_PID=
fi
