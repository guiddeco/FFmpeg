#!/bin/sh
# Build libpostproc and the pp filter with AddressSanitizer and run
# tests/filter/temporal_noise_history.c.
#
# Exit status is the test program's status. On the unfixed reducer the
# wide-frame cases abort under AddressSanitizer, so the script exits
# non-zero. After the history buffer is large enough for the frame, or
# the wide frame is refused before any out-of-bounds access, it exits 0.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
BUILD=${BUILD_DIR:-/tmp/ffmpeg-temporal-noise-history-asan}
SRC="$ROOT/tests/filter/temporal_noise_history.c"

mkdir -p "$BUILD"
if ! grep -q 'asan-globals=0' "$BUILD/config.h" 2>/dev/null; then
    (cd "$BUILD" && "$ROOT/configure" \
        --toolchain=gcc-asan \
        --enable-gpl \
        --disable-everything \
        --disable-autodetect \
        --disable-doc \
        --disable-programs \
        --disable-avdevice \
        --disable-avcodec \
        --disable-avformat \
        --disable-swscale \
        --disable-swresample \
        --disable-network \
        --disable-stripping \
        --disable-x86asm \
        --enable-avfilter \
        --enable-postproc \
        --enable-filter=pp \
        --extra-cflags='-fno-omit-frame-pointer -g -O1 --param=asan-globals=0')
fi

make -C "$BUILD" -j"$(nproc)" \
    libavfilter/libavfilter.a \
    libpostproc/libpostproc.a \
    libavutil/libavutil.a

gcc -fsanitize=address -fno-omit-frame-pointer -g -O1 \
    -I"$BUILD" -I"$ROOT" \
    "$SRC" \
    -L"$BUILD/libavfilter" -L"$BUILD/libpostproc" -L"$BUILD/libavutil" \
    -lavfilter -lpostproc -lavutil -pthread -lm -latomic \
    -o "$BUILD/temporal_noise_history"

ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1:abort_on_error=1:detect_leaks=0}" \
    "$BUILD/temporal_noise_history"
