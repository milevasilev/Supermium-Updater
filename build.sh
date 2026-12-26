#!/bin/sh
# Builds SupermiumUpdater.exe (32-bit, runs on Windows XP and newer) with MinGW-w64.
# Run tools/build-deps.sh once first.
set -e
cd "$(dirname "$0")"
mkdir -p build
CC=i686-w64-mingw32-gcc
CF="-O2 -Wall -march=i586 -D_WIN32_WINNT=0x0501 -DWINVER=0x0501 -DUNICODE -D_UNICODE -Iext/bearssl/inc -Isrc -Iext/zlib"
i686-w64-mingw32-windres -O coff -i src/app.rc -o build/app.res.o --include-dir=src
$CC $CF -municode -mwindows -static -s -o build/SupermiumUpdater.exe src/main.c src/core.c src/net.c src/cacerts_wrap.c build/app.res.o \
  build/libbearssl_w32.a build/libz_w32.a -lcomctl32 -lcomdlg32 -lgdi32 -luser32 -lws2_32 -ladvapi32 -lshell32 -lversion -lole32
echo "built build/SupermiumUpdater.exe"
