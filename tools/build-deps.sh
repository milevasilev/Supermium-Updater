#!/bin/sh
# Builds BearSSL and zlib as static 32-bit libraries for Windows XP (MinGW-w64).
# Expects the sources in ext/bearssl (BearSSL 0.6) and ext/zlib (zlib 1.2.11).
set -e
cd "$(dirname "$0")/.."
CC=i686-w64-mingw32-gcc
AR=i686-w64-mingw32-ar
OUT=build/obj
rm -rf "$OUT"; mkdir -p "$OUT/bear" "$OUT/z"
XP="-O2 -march=i586 -mtune=generic -D_WIN32_WINNT=0x0501 -DWINVER=0x0501"

for f in $(find ext/bearssl/src -name '*.c'); do
  $CC $XP -Iext/bearssl/inc -Iext/bearssl/src \
    -DBR_AES_X86NI=0 -DBR_SSE2=0 -DBR_RDRAND=0 -DBR_POWER8=0 \
    -DBR_USE_UNIX_TIME=0 -DBR_USE_URANDOM=0 -DBR_USE_GETENTROPY=0 \
    -DBR_USE_WIN32_TIME=1 -DBR_USE_WIN32_RAND=1 \
    -c "$f" -o "$OUT/bear/$(echo "$f" | tr '/' '_').o"
done
$AR rcs build/libbearssl_w32.a "$OUT"/bear/*.o

for f in adler32 compress crc32 deflate inffast inflate inftrees trees uncompr zutil; do
  $CC $XP -DNO_GZIP -Iext/zlib -c ext/zlib/$f.c -o "$OUT/z/$f.o"
done
$AR rcs build/libz_w32.a "$OUT"/z/*.o
echo "built build/libbearssl_w32.a and build/libz_w32.a"
