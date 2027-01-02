#!/usr/bin/env bash
set -euo pipefail
SRC_WIN="/mnt/c/Users/LOQ/.gemini/antigravity/scratch/YouTube Music"
DST="/root/ytmusic-src"
DEV="/root/rimakata-dev"
SDK="$DEV/sdk"
OUT="$DEV/pkg_ytmusic/apps/ytmusic"
WIN_DIST="$SRC_WIN/dist"

if [[ ! -d "$DST" ]]; then
    cp -a /root/rimakata-src "$DST"
fi

# Rebrand splash label cleanly in ytmusic-src copy only
sed -i 's/"BitDisc"/"YouTube Music"/g' "$DST/src/splash.c"

cp "$SRC_WIN/src/Makefile" "$DST/Makefile"
for f in main.c wifi.h wifi.c roll.h roll.c ui.c yt_liked_cover.h bd_wifi.h bd_wifi.c stream.h stream.c; do
    cp "$SRC_WIN/src/$f" "$DST/src/$f"
done
cp "$SRC_WIN/app.json" "$DST/assets/app.json"
cp "$SRC_WIN/icon.png" "$DST/assets/icon.png"
cp /mnt/c/Users/LOQ/.gemini/antigravity/scratch/bitdisc/wifi.sh "$DST/src/bd_wifi.sh"
chmod 0755 "$DST/src/bd_wifi.sh"

cd "$DST"
make -j4 DEPS="$DEV" BUILD=/root/ytmusic-build

rm -rf "$DEV/pkg_ytmusic"
mkdir -p "$OUT"
"$SDK/toolchain/bin/mips-linux-gnu-strip" --strip-unneeded -o "$OUT/ytmusic" /root/ytmusic-build/disc/rimakata
install -m 0755 /root/bitdisc/build/bitdisc-backend "$OUT/bitdisc-backend"
install -m 0755 "$SDK/lib/libdisc_hw.so.1" "$OUT/libdisc_hw.so.1"
install -m 0755 "$DST/src/wifi.sh" "$OUT/wifi.sh"
install -m 0755 "$DST/src/bd_wifi.sh" "$OUT/bd_wifi.sh"
install -m 0755 "$DST/src/bt.sh" "$OUT/bt.sh"
install -m 0644 "$DST/assets/app.json" "$OUT/app.json"
install -m 0644 "$DST/assets/icon.png" "$OUT/icon.png"
install -m 0644 "$DST/LISENSI.txt" "$OUT/LISENSI.txt"
install -m 0644 /root/bitdisc/config.json "$OUT/config.json"
install -m 0644 /etc/ssl/certs/ca-certificates.crt "$OUT/cacert.pem"

rm -rf "$WIN_DIST/apps/ytmusic" "$WIN_DIST/YouTubeMusic-TF.zip"
mkdir -p "$WIN_DIST/apps"
cp -r "$OUT" "$WIN_DIST/apps/ytmusic"
cd "$DEV/pkg_ytmusic"
zip -r "$WIN_DIST/YouTubeMusic-TF.zip" apps/ytmusic
"$SDK/toolchain/bin/mips-linux-gnu-readelf" -l /root/ytmusic-build/disc/rimakata | grep interpreter
ls -lh "$WIN_DIST/YouTubeMusic-TF.zip" "$WIN_DIST/apps/ytmusic/"
sha256sum "$WIN_DIST/apps/ytmusic/icon.png" "$WIN_DIST/YouTubeMusic-TF.zip"
