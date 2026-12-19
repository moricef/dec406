# Cross compiler and Windows receiver libraries for packaging/windows/build.sh
FROM amd64/debian:bookworm-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
        gcc-mingw-w64-x86-64-posix make ca-certificates curl zstd zip \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /deps
RUN set -e; base=https://repo.msys2.org/mingw/mingw64; \
    get() { curl -fsSLO "$base/$1"; echo "$2  $1" | sha256sum -c -; tar --zstd -xf "$1"; rm "$1"; }; \
    get mingw-w64-x86_64-libusb-1.0.30-1-any.pkg.tar.zst 124edc26b009678a4c5e759481a364abf63ed7f2f49a53092e8bd0a47c0c0740; \
    get mingw-w64-x86_64-rtl-sdr-2.0.2-1-any.pkg.tar.zst e359fbce813969bf7ef438927c677d83b31fe81799c319efef4ec13dd28e8274
