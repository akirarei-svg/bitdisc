<p align="center"><img src="icon.png" alt="YouTube Music" width="150"></p>

# YouTube Music (Snowsky Disc)

Aplikasi pemutar musik **YouTube Music** standalone native Linux MIPS untuk **FiiO Snowsky Disc** (firmware v2.73+ App Management, layar bulat 360×360, dual DAC CS43131).

Berbasis tata letak dan engine [Rimakata](https://github.com/devarify/rimakata) (`1.12.5`, lisensi MIT) dengan backend Go (`bitdisc-backend`) untuk autentikasi cookie YouTube Music, paginasi library, cover art, pencarian, dan streaming audio.

## Fitur Utama

- **Beranda YouTube Music (`S_HOME`)**:
  - Bar atas: **Recently played** (`IC_HISTORY`), **Search** (`IC_SEARCH`), dan **Settings** (`IC_SETTINGS`).
  - Chip tab sejajar dengan baris list: **Playlists**, **Albums**, **Artists**, **For You** (4 tab pas dalam 1 baris tanpa terpotong).
  - Cache lokal `playlists_cache.tsv` & `recent_yt.tsv` untuk pemuatan instan saat dibuka.
- **Library & Pemutaran**:
  - Paginasi `continuation` hingga **`600` lagu** (`15` halaman) di **Musik yang Disukai**, playlist, album, dan artist.
  - Header setiap playlist, album, artist, dan hasil search memakai gradasi vertikal dari warna dominan cover (`Musik yang Disukai` tetap ungu `#6D42AE`).
  - Kontrol **Sort** (`Terbaru → Terlama → Judul → Artis`), **Shuffle**, dan **Play** seragam `40×40` di samping kiri header.
  - Menu `...` pada player: **Sleep timer**, **Play next**, **Add to queue**, **Add to playlist** (`browse/edit_playlist`), **Go to album**, dan **Go to artist** (nama album/artist di subtitle agar tidak terpotong).
  - Cover full-bleed dengan fade seimbang (atas `0.58`, floor `0.32`, bawah `0.84`) untuk player & lock screen yang sinkron ke lagu aktif.
- **Quick Menu (`S_QUICK`, tarik dari atas)** & **Settings**:
  - Slider kecerahan putih ala BitDisc/Rimakata.
  - 6 tombol bulat netral (`Wi-Fi`, `BT`, `USB`, `EQ`, `Timer`, `Night`) dengan label putih di bawahnya.
  - Saat ON hanya simbol logonya yang berubah warna (Wi-Fi hijau hanya setelah connect jaringan, BT biru, USB teal, EQ oranye, Timer kuning-oranye + ring & hitung mundur detik, Night ungu).
  - **Tap**: toggle ON/OFF (`Wi-Fi`, `BT`, `EQ`, `Night`); **Long-press**: langsung masuk ke halaman setting tanpa perlu lepas jari.
  - Halaman **Bluetooth** memakai tata letak kartu yang sama jelasnya dengan **Wi-Fi** (`< Judul ↻`, status + spinner, list rounded, tombol pill `On/Off`).
  - 3 pintasan atas di **Settings** memakai tombol bulat kompak `56×56` (`BT`, `USB`, `EQ`).

## Pasang

1. Unduh **`YouTubeMusic-TF.zip`** dari halaman **[Releases](https://github.com/akirarei-svg/bitdisc/releases)** (jangan memakai **Code → Download ZIP** karena hanya berisi source code).
2. Ekstrak zip dan salin folder `apps/ytmusic/` ke root kartu TF:
   ```text
   <TF_CARD>/apps/ytmusic/
   ├── app.json
   ├── bd_wifi.sh
   ├── bitdisc-backend
   ├── bt.sh
   ├── cacert.pem
   ├── config.json
   ├── icon.png
   ├── libdisc_hw.so.1
   ├── LISENSI.txt
   ├── wifi.sh
   └── ytmusic
   ```
3. Di Snowsky Disc (firmware v2.73+), buka **Browse files → `apps/ytmusic` → `app.json` → OK**.
4. Saat memperbarui binary, timpa minimal `ytmusic` dan `bitdisc-backend` di `<TF_CARD>/apps/ytmusic/`.

## Menambahkan Cookie YouTube Music (`yt_cookie.txt`)

1. Buka [https://music.youtube.com](https://music.youtube.com) di browser lalu login.
2. Ambil cookie dalam **salah satu** format:
   - **Header `Cookie:`** — buka DevTools (`F12`) → **Network** → refresh → klik request ke `music.youtube.com` → salin nilai `Cookie` di **Request Headers**.
   - **Netscape cookies** (`# Netscape HTTP Cookie File`, mendukung `#HttpOnly_`).
3. Simpan sebagai teks biasa UTF-8 bernama **`yt_cookie.txt`** di root kartu TF (`<TF_CARD>/yt_cookie.txt`).

> Jangan pernah commit atau bagikan `yt_cookie.txt`, `sp_token.json`, `*.log`, atau `bitdisc_profile/`.

## Build dari Source

Membutuhkan toolchain MIPS32LE Snowsky Disc SDK, `mbedtls`, dan Go `1.22+` (lihat [build_ytmusic.sh](build_ytmusic.sh)):

```bash
cd backend
go vet ./... && go test -count=1 ./...
CGO_ENABLED=0 GOOS=linux GOARCH=mipsle GOMIPS=softfloat go build -buildvcs=false -trimpath -ldflags='-s -w' -o ../bitdisc-backend .
cd ..
bash build_ytmusic.sh
```

## Lisensi & Atribusi

Kode UI & engine dasar berasal dari [Rimakata](https://github.com/devarify/rimakata) (`MIT`, Copyright © 2026 Arif Yulianto). Detail lisensi komponen pihak ketiga ada di [LISENSI.txt](LISENSI.txt) dan [LICENSE](LICENSE).
