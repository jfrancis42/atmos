#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# Builds the atmos AppImage (atmos-server by default; atmos-client, proptable, the NVIS-net demo and the
# Python examples as subcommands -- packaging/AppRun) inside an Ubuntu 22.04 container (glibc 2.35), so it
# runs on any x86_64 or arm64 Linux (DEB_ARCH=amd64/arm64) with glibc 2.35 or later. Needs podman (or docker: PODMAN=docker). linuxdeploy and
# appimagetool are downloaded (their "continuous" builds) unless LINUXDEPLOY / APPIMAGETOOL / APPIMAGE_RUNTIME point at local
# copies. Output: dist/.
#
#   packaging/build-appimage.sh
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
PODMAN=${PODMAN:-podman}
DEB_ARCH=${DEB_ARCH:-amd64}   # amd64 or arm64 (arm64 runs the build under qemu-user-static: slow, but native tools)
case "$DEB_ARCH" in amd64) AI_ARCH=x86_64 ;; arm64) AI_ARCH=aarch64 ;; *) echo "DEB_ARCH: amd64 or arm64" >&2; exit 1 ;; esac
ver=$(sed -n 's/^#define ATMOS_VERSION "\(.*\)"/\1/p' "$here/include/hfsim/version.hpp")
[ -n "$ver" ] || { echo "no ATMOS_VERSION in include/hfsim/version.hpp" >&2; exit 1; }
mkdir -p "$here/dist"
tools=$(mktemp -d); trap 'rm -rf "$tools"' EXIT
LD_URL=https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-$AI_ARCH.AppImage
AT_URL=https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-$AI_ARCH.AppImage
if [ -n "${LINUXDEPLOY:-}" ]; then cp "$LINUXDEPLOY" "$tools/linuxdeploy"; else curl -fsSL -o "$tools/linuxdeploy" "$LD_URL"; fi
if [ -n "${APPIMAGETOOL:-}" ]; then cp "$APPIMAGETOOL" "$tools/appimagetool"; else curl -fsSL -o "$tools/appimagetool" "$AT_URL"; fi
# the AppImage runtime (appimagetool would download it itself, but the build container may have no CA certificates)
RT_URL=https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-$AI_ARCH
if [ -n "${APPIMAGE_RUNTIME:-}" ]; then cp "$APPIMAGE_RUNTIME" "$tools/runtime"; else curl -fsSL -o "$tools/runtime" "$RT_URL"; fi
chmod +x "$tools"/*
"$PODMAN" run --rm --platform linux/$DEB_ARCH -e VER="$ver" -e DEB_ARCH="$DEB_ARCH" -e AI_ARCH="$AI_ARCH" -v "$here:/src/atmos" -v "$tools:/tools:ro" docker.io/library/ubuntu:22.04 bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq && apt-get install -y -qq build-essential libcurl4-openssl-dev libssl-dev file squashfs-tools python3 >/dev/null
# linuxdeploy and appimagetool are AppImages; unpack them (squashfs after the ELF runtime) and run the unpacked
# copies: under qemu-user-static an AppImage does not start (its "AI" marker in the ELF header defeats binfmt).
xai() { off=$(python3 -c "import sys,struct; h=open(sys.argv[1],\"rb\").read(64); print(struct.unpack(\"<Q\",h[40:48])[0]+struct.unpack(\"<H\",h[58:60])[0]*struct.unpack(\"<H\",h[60:62])[0])" "$1"); unsquashfs -q -n -o "$off" -d "$2" "$1" >/dev/null; }
xai /tools/linuxdeploy /opt/linuxdeploy; xai /tools/appimagetool /opt/appimagetool
b=$(mktemp -d); cp -a /src/atmos/. "$b"/; cd "$b"; rm -rf .git dist
make -s -C server clean >/dev/null 2>&1 || true; rm -f examples/atmos-client examples/proptable
make -s -C server; make -s -C examples atmos-client proptable
strip server/atmos-server examples/atmos-client examples/proptable
a=$b/AppDir; S=$a/usr/share/atmos; D=$a/usr/share/doc/atmos
mkdir -p $a/usr/bin $S/examples $D
cp server/atmos-server examples/atmos-client examples/proptable $a/usr/bin/
cp -a examples/nvis-net examples/python $S/examples/; find $S -name "__pycache__" -prune -exec rm -rf {} +
cp README.md LICENSE $D/; cp -a docs $D/
export APPIMAGE_EXTRACT_AND_RUN=1 ARCH=$AI_ARCH
/opt/linuxdeploy/AppRun --appdir $a -e $a/usr/bin/atmos-server -e $a/usr/bin/atmos-client -e $a/usr/bin/proptable \
	-d packaging/atmos.desktop -i packaging/atmos.png --custom-apprun packaging/AppRun >/dev/null
# the licence of every library linuxdeploy bundled (from the Ubuntu package it came from)
for l in $a/usr/lib/*.so*; do
	p=$(dpkg -S "$(basename "$l")" 2>/dev/null | head -1 | cut -d: -f1) || true
	[ -n "$p" ] && [ -f /usr/share/doc/$p/copyright ] && { mkdir -p $a/usr/share/doc/$p; cp /usr/share/doc/$p/copyright $a/usr/share/doc/$p/; }
done
cd $b && /opt/appimagetool/AppRun --runtime-file /tools/runtime $a /src/atmos/dist/atmos-${VER}-${AI_ARCH}.AppImage >/dev/null 2>&1
chown -R --reference=/src/atmos/README.md /src/atmos/dist
'
ls -la "$here/dist"
