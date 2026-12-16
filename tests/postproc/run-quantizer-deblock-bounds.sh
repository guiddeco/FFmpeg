#!/bin/sh
# Build libpostproc with bounds checking and run the deblock quantizer tests.
# The tests fail while a deblock index can leave the 64-entry threshold tables.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
BUILD=${PP_BOUNDS_BUILD:-${TMPDIR:-/tmp}/pp-quantizer-deblock-bounds}

mkdir -p "$BUILD"
cd "$BUILD"

if [ ! -f config.h ]; then
    "$ROOT/configure" \
        --disable-all \
        --enable-gpl \
        --enable-postproc \
        --disable-doc \
        --disable-x86asm \
        --disable-autodetect \
        --extra-cflags='-O1 -g -fno-omit-frame-pointer -fsanitize=bounds -fno-sanitize-recover=bounds' \
        --extra-ldflags='-fsanitize=bounds'
fi

if ! grep -q '#define HAVE_SSE2_INLINE 1' config.h; then
    echo "x86 SSE2 inline assembly is required for this test" >&2
    exit 1
fi

make -j"$(nproc)" libpostproc/libpostproc.a libavutil/libavutil.a

gcc -O1 -g -fno-omit-frame-pointer -fPIC \
    -fsanitize=bounds -fno-sanitize-recover=bounds \
    -I"$BUILD" -I"$ROOT" \
    -o "$BUILD/quantizer_deblock_bounds" \
    "$ROOT/tests/postproc/quantizer_deblock_bounds.c" \
    "$BUILD/libpostproc/libpostproc.a" \
    "$BUILD/libavutil/libavutil.a" \
    -lm -lpthread

UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=0} \
    "$BUILD/quantizer_deblock_bounds"
