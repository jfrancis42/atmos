#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# Builds the atmos .deb (atmos-server, atmos-client, proptable, the NVIS-net demo, the Python examples, docs)
# inside an Ubuntu 22.04 container (glibc 2.35), so it installs on Ubuntu 22.04+ and Debian 12+.
# Needs podman (or docker: PODMAN=docker). Output: dist/. DEB_ARCH=arm64 builds for 64-bit ARM (under
# qemu-user-static; the default is amd64).
#
#   packaging/build-deb.sh
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
PODMAN=${PODMAN:-podman}
DEB_ARCH=${DEB_ARCH:-amd64}   # amd64 or arm64 (arm64 runs the build under qemu-user-static: slow, but native tools)
case "$DEB_ARCH" in amd64) AI_ARCH=x86_64 ;; arm64) AI_ARCH=aarch64 ;; *) echo "DEB_ARCH: amd64 or arm64" >&2; exit 1 ;; esac
ver=$(sed -n 's/^#define ATMOS_VERSION "\(.*\)"/\1/p' "$here/include/hfsim/version.hpp")
[ -n "$ver" ] || { echo "no ATMOS_VERSION in include/hfsim/version.hpp" >&2; exit 1; }
mkdir -p "$here/dist"
"$PODMAN" run --rm --platform linux/$DEB_ARCH -e VER="$ver" -e DEB_ARCH="$DEB_ARCH" -e AI_ARCH="$AI_ARCH" -v "$here:/src/atmos" docker.io/library/ubuntu:22.04 bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq && apt-get install -y -qq build-essential libcurl4-openssl-dev libssl-dev dpkg-dev file >/dev/null
b=$(mktemp -d); cp -a /src/atmos/. "$b"/; cd "$b"; rm -rf .git dist
make -s -C server clean >/dev/null 2>&1 || true; rm -f examples/atmos-client examples/proptable
make -s -C server; make -s -C examples atmos-client proptable
strip server/atmos-server examples/atmos-client examples/proptable
d=$b/deb; S=$d/usr/share/atmos; D=$d/usr/share/doc/atmos
mkdir -p $d/DEBIAN $d/usr/bin $S/examples $D
cp server/atmos-server examples/atmos-client examples/proptable $d/usr/bin/
cp -a examples/nvis-net examples/python $S/examples/; find $S -name "__pycache__" -prune -exec rm -rf {} +
cp README.md $D/; cp -a docs $D/
printf "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/\nUpstream-Name: atmos\nSource: https://github.com/jfrancis42/atmos\n\nFiles: *\nCopyright: 2026 Jeff Francis, N0GQ\nLicense: GPL-3.0-or-later\n On Debian systems the full licence is in /usr/share/common-licenses/GPL-3.\n\nFiles: include/hfsim/ccir_maps.hpp\nCopyright: none (public domain): CCIR Report 340 and URSI-88 coefficients, as distributed with NTIA/ITS VOACAP\nLicense: public-domain\n" > $D/copyright
mkdir -p debian && printf "Source: atmos\n" > debian/control
deps=$(dpkg-shlibdeps -O -e server/atmos-server -e examples/atmos-client -e examples/proptable 2>/dev/null | sed -n "s/^shlibs:Depends=//p")
# libssl3 was renamed libssl3t64 in Debian 13 / Ubuntu 24.04 (which also Provide libssl3): name both
deps=$(echo "$deps" | sed -E "s/libssl3 \(([^)]*)\)/libssl3 (\1) | libssl3t64 (\1)/")
cat > $d/DEBIAN/control <<CTL
Package: atmos
Version: $VER
Architecture: $DEB_ARCH
Maintainer: Jeff Francis <n0gq@users.noreply.github.com>
Depends: $deps
Recommends: sox, espeak-ng, python3
Section: hamradio
Priority: optional
Homepage: https://github.com/jfrancis42/atmos
Description: networked HF band simulator (atmos-server) and its clients
 atmos-server simulates one 3 kHz HF segment shared by many stations, with propagation per station pair
 (CCIR ionosphere maps corrected by live ionosondes), fading, noise and interference; a web page and REST
 API on port 8080, station audio over WebSockets. Also atmos-client (a station from the command line),
 proptable (path predictions), the NVIS-net demo (/usr/share/atmos/examples/nvis-net) and Python
 examples. atmos-radio (a separate package) is the voice and CW transceiver for it.
CTL
dpkg-deb --build --root-owner-group $d /src/atmos/dist/atmos_${VER}_${DEB_ARCH}.deb >/dev/null
chown -R --reference=/src/atmos/README.md /src/atmos/dist
'
ls -la "$here/dist"
