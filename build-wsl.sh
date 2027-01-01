#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"

SDK_COMMIT="${SDK_COMMIT:-f07d73cf53cc8dfded18adace614bf0d843d3d6a}"
SDK_DIR="$PWD/build/sdk-$SDK_COMMIT"

if [[ ! -d "$SDK_DIR/toolchain" ]]; then
    mkdir -p "$PWD/build"
    rm -rf "$SDK_DIR"
    git clone --depth 1 https://github.com/GoldMinerFangFish/snowsky_disc_third_party_application.git "$SDK_DIR"
fi

cc1="$SDK_DIR/toolchain/usr/lib/gcc-cross/mipsel-linux-gnu/8/cc1"
if [[ -d "$PWD/build/host/usr/lib/x86_64-linux-gnu" ]]; then
    export LD_LIBRARY_PATH="$PWD/build/host/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
if ldd "$cc1" | grep -q 'libisl.so.19 => not found'; then
    mkdir -p "$PWD/build/host"
    curl -fLSs --max-time 30 https://archive.debian.org/debian/pool/main/i/isl/libisl19_0.20-2_amd64.deb -o "$PWD/build/libisl19.deb"
    dpkg-deb -x "$PWD/build/libisl19.deb" "$PWD/build/host"
    export LD_LIBRARY_PATH="$PWD/build/host/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

make SDK_ROOT="$SDK_DIR" test
make -j2 SDK_ROOT="$SDK_DIR" package
"$SDK_DIR/toolchain/bin/mips-linux-gnu-readelf" -l build/bitdisc | grep 'program interpreter'
"$SDK_DIR/toolchain/bin/mips-linux-gnu-readelf" -V build/bitdisc | grep GLIBC || true
echo "Done! Copy build/tfcard/apps/bitdisc to <TF_CARD>/apps/bitdisc"
