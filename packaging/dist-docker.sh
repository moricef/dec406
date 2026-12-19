#!/bin/sh
# Builds the portable archive (make dist) for other architectures in Debian 12
# containers, under QEMU emulation when needed (docker + qemu-user-static with
# binfmt). RTL-SDR only, so that the binaries need just librtlsdr0.
#
#   packaging/dist-docker.sh [amd64] [arm64] [armv7]     default: arm64 armv7
#
# Archives go to build-dist-docker/. armv7 does not run on a Pi 1 or Zero (armv6).
set -eu
cd "$(dirname "$0")/.."
version=$(git describe --tags --always --dirty)
out=$PWD/build-dist-docker
mkdir -p "$out"
[ $# -gt 0 ] || set -- arm64 armv7

build() {
    name=$1
    case $1 in
        amd64) platform=linux/amd64;  image=amd64/debian:bookworm-slim
               name=x86_64 ;;  # make dist checks for AVX under this name
        arm64) platform=linux/arm64;  image=arm64v8/debian:bookworm-slim ;;
        armv7) platform=linux/arm/v7; image=arm32v7/debian:bookworm-slim ;;
        *) echo "unknown architecture: $1" >&2; return 1 ;;
    esac
    docker run --rm --platform "$platform" -v "$PWD":/src:ro -v "$out":/out \
        -e VERSION="$version" -e ARCH="$name" -e OWNER="$(id -u):$(id -g)" "$image" sh -euc '
        export DEBIAN_FRONTEND=noninteractive
        apt-get update -qq
        apt-get install -y -qq --no-install-recommends \
            gcc make pkg-config libc6-dev binutils librtlsdr-dev libfftw3-dev
        mkdir -p /b/docs
        cp -r /src/Makefile /src/LICENSE /src/src /src/include /src/packaging /b/
        cp /src/docs/json_events.schema.json /b/docs/
        cd /b
        make dist DIST_VERSION="$VERSION" DIST_ARCH="$ARCH" \
            HAVE_RTLSDR=1 HAVE_AIRSPY=0 HAVE_PLUTO=0 HAVE_HACKRF=0
        if objdump -p build-dist/dec406_scan | grep -E "NEEDED.*(airspy|iio|hackrf)"; then
            echo "ERROR: unexpected receiver library"; exit 1
        fi
        cp build-dist/*.tar.gz build-dist/*.sha256 /out/
        chown "$OWNER" /out/*"$ARCH"*
    ' > "$out/$1.log" 2>&1 || { echo "$1: FAILED, see $out/$1.log"; return 1; }
    echo "$1: OK"
}

pids=
for arch in "$@"; do build "$arch" & pids="$pids $!"; done
status=0
for p in $pids; do wait "$p" || status=1; done
exit $status
