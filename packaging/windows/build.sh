#!/bin/sh
# Builds the 64-bit Windows archive with MinGW-w64 in a container:
#   build-dist-docker/dec406-<version>-windows-x86_64.zip
# RTL-SDR only; its libraries are included.
set -eu
cd "$(dirname "$0")/../.."
version=$(git describe --tags --always --dirty)
mkdir -p build-dist-docker
docker build -q -t dec406-windows packaging/windows >/dev/null
docker run --rm -v "$PWD":/src:ro -v "$PWD/build-dist-docker":/out \
    -e VERSION="$version" -e OWNER="$(id -u):$(id -g)" dec406-windows sh -euc '
    name=dec406-$VERSION-windows-x86_64
    d=/b/$name
    mkdir -p "$d" && cd /src
    M=/deps/mingw64
    # 8 MB stacks as on Linux; only the receiver libraries stay as DLLs
    make --no-print-directory BUILD_DIR=/b/bin CC=x86_64-w64-mingw32-gcc-posix \
        ARCH_FLAGS="-D__USE_MINGW_ANSI_STDIO=1 -D_POSIX_THREAD_SAFE_FUNCTIONS=200112L -I$M/include" \
        LDFLAGS="-lm -static-libgcc -Wl,--stack,8388608 -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic" \
        HAVE_RTLSDR=1 HAVE_AIRSPY=0 HAVE_PLUTO=0 HAVE_HACKRF=0 \
        BACKEND_LIBS="-L$M/lib -lrtlsdr -lws2_32 -Wl,-Bstatic -lpthread" \
        /b/bin/dec406_scan /b/bin/dec406_iq /b/bin/dec406_hex
    for p in dec406_scan dec406_iq dec406_hex; do
        if [ -f "/b/bin/$p.exe" ]; then cp "/b/bin/$p.exe" "$d/"; else cp "/b/bin/$p" "$d/$p.exe"; fi
    done
    x86_64-w64-mingw32-strip "$d"/*.exe
    cp $M/bin/librtlsdr.dll $M/bin/libusb-1.0.dll "$d/"
    cp LICENSE docs/json_events.schema.json "$d/"
    cp $M/share/licenses/libusb/COPYING "$d/LICENSE-libusb.txt"
    { cat packaging/windows/README.txt; echo; echo "version : $VERSION"; } | sed "s/\$/\r/" > "$d/README.txt"
    missing=$(x86_64-w64-mingw32-objdump -p "$d"/*.exe "$d"/*.dll | sed -n "s/.*DLL Name: //p" | sort -u |
        grep -viE "^(kernel32|msvcrt|ws2_32|user32|advapi32|librtlsdr|libusb-1\.0)\.dll$" || true)
    [ -z "$missing" ] || { echo "ERROR: DLLs not in the archive: $missing"; exit 1; }
    cd /b && rm -f /out/*windows-x86_64.zip* && zip -qr "/out/$name.zip" "$name"
    cd /out && sha256sum "$name.zip" > "$name.zip.sha256" && chown "$OWNER" "$name.zip" "$name.zip.sha256"
    echo "Built: build-dist-docker/$name.zip"
'
