#!/bin/bash
# Security property: an SRT endpoint started the way FFmpeg's srt:// protocol
# starts one (srt_startup, srt_listen/srt_accept or srt_connect, no passphrase)
# must keep running after a remote peer sends an oversized KMREQ or KMRSP.
#
# The library under test is the libsrt version docker/Dockerfile installs.
# An unpinned libsrt1.4-openssl on ubuntu:22.04 is 1.4.4-4, which is upstream
# 1.4.4. That package's Debian patches do not change the KM handlers.
#
# The test fails while that library is in use: the process is aborted by a
# stack buffer overflow. It passes once the endpoint survives the same packets.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
DOCKERFILE="$ROOT/docker/Dockerfile"
SRC_C="$ROOT/tests/security/srt_km_overflow.c"
CACHE=${SRT_BUILD_CACHE:-/tmp/srt-km-overflow-cache}

version=$(python3 - "$DOCKERFILE" <<'PY'
import re, sys
text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
srt_lines = [ln for ln in text.splitlines() if re.search(r"srt", ln, re.I)]
found = [tuple(int(x) for x in m) for m in re.findall(r"(\d+)\.(\d+)\.(\d+)", "\n".join(srt_lines))]
if not found:
    if re.search(r"libsrt1\.4", text) or re.search(r"ubuntu:22\.04", text):
        # jammy universe binary package libsrt1.4-openssl version 1.4.4-4
        found = [(1, 4, 4)]
    else:
        sys.exit("cannot tell which libsrt version docker/Dockerfile installs")
chosen = max(found)
print("%d.%d.%d" % chosen)
PY
)
echo "libsrt version under test: $version"

libdir="$CACHE/srt-$version"
stamp="$libdir/build-asan/libsrt.a"
if [ ! -f "$stamp" ]; then
    mkdir -p "$CACHE"
    tarball="$CACHE/srt-$version.tar.gz"
    if [ ! -f "$tarball" ]; then
        curl -fsSL -o "$tarball" "https://github.com/Haivision/srt/archive/refs/tags/v$version.tar.gz"
    fi
    rm -rf "$libdir"
    tar -xzf "$tarball" -C "$CACHE"
    # GitHub archives unpack to srt-<version>/
    if [ ! -d "$libdir" ]; then
        echo "unexpected archive layout for $version" >&2
        exit 2
    fi
    export CC=${CC:-gcc} CXX=${CXX:-g++}
    cmake -S "$libdir" -B "$libdir/build-asan" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DENABLE_ENCRYPTION=ON \
        -DENABLE_SHARED=OFF \
        -DENABLE_STATIC=ON \
        -DENABLE_UNITTESTS=OFF \
        -DENABLE_APPS=OFF \
        -DENABLE_LOGGING=OFF \
        -DCMAKE_C_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g -O1" \
        -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g -O1" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    cmake --build "$libdir/build-asan" -j"$(nproc)"
fi

bin="$CACHE/srt-km-overflow-$version"
g++ -fsanitize=address -fno-omit-frame-pointer -g -O1 \
    -I"$libdir/build-asan" -I"$libdir/srtcore" \
    "$SRC_C" "$stamp" -lssl -lcrypto -lpthread -ldl -o "$bin"

export ASAN_OPTIONS=${ASAN_OPTIONS:-halt_on_error=1:abort_on_error=1:detect_leaks=0}
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT
fail=0

# A case fails when the endpoint process is killed by a signal.
run_case() {
    name=$1
    victim_mode=$2
    attack_mode=$3
    port=$4
    order=$5
    vlog="$workdir/$name.victim"
    alog="$workdir/$name.attack"
    if [ "$order" = "victim-first" ]; then
        "$bin" "$victim_mode" 127.0.0.1 "$port" >"$vlog" 2>&1 &
        vpid=$!
        i=0
        while [ "$i" -lt 50 ]; do
            if grep -q READY "$vlog"; then
                break
            fi
            if ! kill -0 "$vpid" 2>/dev/null; then
                break
            fi
            i=$((i + 1))
            sleep 0.1
        done
        "$bin" "$attack_mode" 127.0.0.1 "$port" >"$alog" 2>&1 || true
    else
        "$bin" "$attack_mode" "$port" >"$alog" 2>&1 &
        apid=$!
        i=0
        while [ "$i" -lt 50 ]; do
            if grep -q READY "$alog"; then
                break
            fi
            if ! kill -0 "$apid" 2>/dev/null; then
                break
            fi
            i=$((i + 1))
            sleep 0.1
        done
        "$bin" "$victim_mode" 127.0.0.1 "$port" >"$vlog" 2>&1 &
        vpid=$!
    fi
    sleep 1
    if kill -0 "$vpid" 2>/dev/null; then
        kill "$vpid" 2>/dev/null || true
        wait "$vpid" 2>/dev/null || true
        echo "PASS $name (endpoint still running)"
    else
        set +e
        wait "$vpid"
        status=$?
        set -e
        if [ "$status" -gt 128 ] || [ "$status" -eq 134 ] || [ "$status" -eq 139 ]; then
            echo "FAIL $name (endpoint died with status $status)"
            fail=1
        else
            echo "PASS $name (endpoint exited $status without a signal)"
        fi
    fi
    if [ "$order" != "victim-first" ]; then
        kill "$apid" 2>/dev/null || true
        wait "$apid" 2>/dev/null || true
    fi
}

# Default listener, no passphrase. After an ordinary handshake the peer sends
# an oversized KMREQ and an oversized KMRSP as user-defined control packets.
run_case kmreq-refresh listener attack-refresh 28111 victim-first
run_case kmrsp-refresh listener attack-refresh-kmrsp 28112 victim-first
# enforced_encryption=0, the FFmpeg srt:// option. Oversized KMREQ/KMRSP ride
# in the handshake itself, before the connection is accepted.
run_case kmreq-handshake listener-open attack-listener 28113 victim-first
run_case kmrsp-handshake caller-open attack-caller 28114 attack-first

if [ "$fail" -ne 0 ]; then
    echo "endpoint crashed while processing an oversized KM control packet"
    exit 1
fi
echo "endpoint survived oversized KMREQ and KMRSP packets"
exit 0
