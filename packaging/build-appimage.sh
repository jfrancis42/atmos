#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# Builds the atmos AppImage (atmos-server by default; atmos-client, proptable, the NVIS-net demo and the
# Python examples as subcommands -- packaging/AppRun) inside an Ubuntu 22.04 container (glibc 2.35), so it
# runs on any x86_64 Linux with glibc 2.35 or later. Needs podman (or docker: PODMAN=docker). linuxdeploy and
# appimagetool are downloaded (their "continuous" builds) unless LINUXDEPLOY / APPIMAGETOOL point at local
# copies. Output: dist/.
#
#   packaging/build-appimage.sh
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
PODMAN=${PODMAN:-podman}
ver=$(sed -n 's/^#define ATMOS_VERSION "\(.*\)"/\1/p' "$here/include/hfsim/version.hpp")
[ -n "$ver" ] || { echo "no ATMOS_VERSION in include/hfsim/version.hpp" >&2; exit 1; }
mkdir -p "$here/dist"
tools=$(mktemp -d); trap 'rm -rf "$tools"' EXIT
LD_URL=https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage
AT_URL=https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
if [ -n "${LINUXDEPLOY:-}" ]; then cp "$LINUXDEPLOY" "$tools/linuxdeploy"; else curl -fsSL -o "$tools/linuxdeploy" "$LD_URL"; fi
if [ -n "${APPIMAGETOOL:-}" ]; then cp "$APPIMAGETOOL" "$tools/appimagetool"; else curl -fsSL -o "$tools/appimagetool" "$AT_URL"; fi
chmod +x "$tools"/*
"$PODMAN" run --rm -e VER="$ver" -v "$here:/src/atmos" -v "$tools:/tools:ro" docker.io/library/ubuntu:22.04 bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq && apt-get install -y -qq build-essential libcurl4-openssl-dev file >/dev/null
b=$(mktemp -d); cp -a /src/atmos/. "$b"/; cd "$b"; rm -rf .git dist
make -s -C server clean >/dev/null 2>&1 || true; rm -f examples/atmos-client examples/proptable
make -s -C server; make -s -C examples atmos-client proptable
strip server/atmos-server examples/atmos-client examples/proptable
a=$b/AppDir; S=$a/usr/share/atmos; D=$a/usr/share/doc/atmos
mkdir -p $a/usr/bin $S/examples $D
cp server/atmos-server examples/atmos-client examples/proptable $a/usr/bin/
cp -a examples/nvis-net examples/python $S/examples/; find $S -name "__pycache__" -prune -exec rm -rf {} +
cp README.md LICENSE $D/; cp -a docs $D/
export APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64
/tools/linuxdeploy --appdir $a -e $a/usr/bin/atmos-server -e $a/usr/bin/atmos-client -e $a/usr/bin/proptable \
	-d packaging/atmos.desktop -i packaging/atmos.png --custom-apprun packaging/AppRun >/dev/null
# the licence of every library linuxdeploy bundled (from the Ubuntu package it came from)
for l in $a/usr/lib/*.so*; do
	p=$(dpkg -S "$(basename "$l")" 2>/dev/null | head -1 | cut -d: -f1) || true
	[ -n "$p" ] && [ -f /usr/share/doc/$p/copyright ] && { mkdir -p $a/usr/share/doc/$p; cp /usr/share/doc/$p/copyright $a/usr/share/doc/$p/; }
done
cd $b && /tools/appimagetool $a /src/atmos/dist/atmos-${VER}-x86_64.AppImage >/dev/null 2>&1
chown -R --reference=/src/atmos/README.md /src/atmos/dist
'
ls -la "$here/dist"
