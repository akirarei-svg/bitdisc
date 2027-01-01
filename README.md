<p align="center"><img src="icon.png" alt="BitDisc" width="150"></p>

# BitDisc

Aplikasi pemutar musik streaming dan lokal native Linux MIPS untuk **FiiO Snowsky Disc** (firmware v2.73+ App Management, layar bulat 360×360, dual DAC CS43131).

Terinspirasi dari tata letak [Rimakata](https://github.com/devarify/rimakata), BitDisc memfokuskan alur pemakaian pada tiga sumber langsung dari beranda: **Spotify** (playlist/album publik tanpa perlu token API), **YouTube Music** (sinkronisasi akun via cookie), dan **Local** (file musik di kartu TF beserta cover dan lirik dari metadata).

> **Status 0.2.0:** pemutaran lokal SD card, streaming YouTube Music, daftar playlist publik Spotify dengan cover per lagu (oEmbed), lirik tersinkronisasi (LRCLIB & metadata embedded), manajemen Wi-Fi bawaan, dan navigasi gesture swipe di beranda sudah berjalan di Snowsky Disc. Catatan lengkap instalasi, konfigurasi cookie/playlist, dan pemecahan masalah ada di [docs/panduan-pasang.md](docs/panduan-pasang.md).

## Tampilan & Navigasi UI

Antarmuka BitDisc memakai tema gelap monokrom (charcoal, silver, putih) yang selaras dengan ikon aplikasi `150×150` bergaya frosted-glass bertumpuk Snowsky Disc, dengan logo resmi hanya pada kartu **Spotify** (`#1DB954`) dan **YT Music** (`#FF0000`).

- **Beranda (`Home`)**:
  - **Bar atas**: ikon **Search** (pencarian lagu), **Wi-Fi** (berubah hijau `#34D399` saat terhubung; langsung membuka daftar jaringan tanpa masuk ke Pengaturan), dan **Pengaturan**.
  - **3 kartu utama**: **Spotify** (`sp_playlists.txt`), **YT Music** (masuk ke `Disukai`, `Playlist`, `Artis`, `Album`, `Untukmu`), dan **Local** (baca kartu TF: `All Song`, `Artist`, `Album`, `Playlist`).
  - **Mini player**: sinkron status Play/Pause setiap tick pemutaran.
- **Header halaman dalam**: memakai pola `< Judul` sejajar horizontal seperti aplikasi sistem Snowsky Disc (ditambah tombol muat ulang di kanan pada `Local` dan `Wi-Fi`).
- **Keyboard flat terpadu**: halaman **Search** dan input password **Wi-Fi** memakai keyboard 4 baris bergaya flat transparan (`ABC`/`abc`/`1#`, spasi, hapus, tahan hapus untuk bersihkan; mode kapital otomatis kembali ke huruf kecil setelah 1 huruf di Search).
- **Layar Putar & Lirik**: kontrol play/pause/next/prev, shuffle, repeat, seekbar, antrean, dan lirik tersinkronisasi di tengah layar (dari LRCLIB atau metadata file lokal).
- **Keluar dari aplikasi**: geser (**swipe**) dari kiri ke kanan **hanya di beranda utama**; pada halaman dalam, swipe kiri→kanan berfungsi sebagai **Kembali**. Area seekbar pada layar pemutar dilindungi agar tidak memicu swipe keluar.

## Pasang

1. Unduh **`BitDisc-TF.zip`** dari halaman **[Releases](https://github.com/akirarei-svg/bitdisc/releases/latest)** (jangan memakai tombol **Code → Download ZIP** karena hanya berisi kode sumber).
2. Ekstrak zip, lalu salin folder `apps/bitdisc/` ke bagian paling luar kartu TF sehingga strukturnya menjadi:
   ```text
   <TF_CARD>/apps/bitdisc/
   ├── app.json
   ├── bitdisc
   ├── bitdisc-backend
   ├── cacert.pem
   ├── config.json
   ├── icon.png
   ├── libdisc_hw.so.1
   └── wifi.sh
   ```
3. Di Snowsky Disc (firmware v2.73+), buka **Browse files → `apps/bitdisc` → ketuk `app.json` → OK**.
4. Kembali ke layar utama, geser ke **BitDisc**, lalu ketuk untuk membuka.

### Memperbarui

- Timpa isi `<TF_CARD>/apps/bitdisc/` dengan file rilis terbaru.
- **Penting untuk perubahan ukuran ikon (misal `144×144` → `150×150`)**: setelah menimpa file, **uninstall lalu install ulang** BitDisc lewat **Settings → App management** di Disc. Jika hanya ditimpa, cache stride ikon lama di firmware bisa menampilkan garis miring.

Panduan lengkap langkah demi langkah dan pemecahan masalah ada di **[docs/panduan-pasang.md](docs/panduan-pasang.md)**.

## Menambahkan Cookie YouTube Music (`yt_cookie.txt`)

Cookie YouTube Music dipakai untuk memuat menu **YT Music** (`Disukai`, `Playlist`, `Artis`, `Album`, `Untukmu`) dan menjaga resolusi streaming tetap stabil.

1. Buka [https://music.youtube.com](https://music.youtube.com) di browser PC lalu login ke akunmu.
2. Ambil cookie dalam **salah satu** format berikut:
   - **Format header `Cookie:`**: buka DevTools (`F12`) → tab **Network** → refresh halaman → klik salah satu request ke `music.youtube.com` → di **Request Headers**, salin seluruh nilai `Cookie` (contoh: `Cookie: SID=...; SAPISID=...; ...`).
   - **Format Netscape**: gunakan ekstensi browser ekspor cookies (`# Netscape HTTP Cookie File`, mendukung awalan `#HttpOnly_`).
3. Simpan teks tersebut ke file bernama **`yt_cookie.txt`** (UTF-8, teks biasa).
4. Salin **`yt_cookie.txt`** ke **root kartu TF** (`<TF_CARD>/yt_cookie.txt`). Backend akan mencari berurutan di:
   1. `/tmp/sdcard/yt_cookie.txt` (root kartu TF)
   2. `/tmp/sdcard/bitdisc_profile/yt_cookie.txt`
   3. `/tmp/sdcard/cookies.txt`
   4. `/tmp/sdcard/bitdisc_profile/cookies.txt`
   5. `<TF_CARD>/apps/bitdisc/yt_cookie.txt`
5. Buka ulang **BitDisc** (atau buka **Pengaturan** untuk memeriksa status cookie).

> **Keamanan:** jangan pernah mengunggah atau membagikan `yt_cookie.txt` ke publik/GitHub karena berisi sesi login akun Google kamu.

## Menambahkan Playlist Spotify (`sp_playlists.txt`)

Menu **Spotify** memakai daftar tautan **playlist atau album publik** tanpa memerlukan Client ID maupun login OAuth (metadata diambil dari halaman embed publik, cover tiap lagu diambil dari oEmbed `ab67616d`, lalu audio diputar lewat pencarian YouTube Music).

1. Di aplikasi atau web Spotify, buka playlist/album yang ingin ditambahkan (**pastikan statusnya Publik**).
2. Klik **Bagikan → Salin link** (contoh `https://open.spotify.com/playlist/...`, `https://open.spotify.com/album/...`, atau URI `spotify:playlist:...`).
3. Buat file teks biasa bernama **`sp_playlists.txt`**, isi **1 link per baris** (baris diawali `#` diabaikan):
   ```text
   # Daftar playlist & album Spotify publik untuk BitDisc
   https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M
   https://open.spotify.com/album/4aawyAB9vmqN3uQ7FjRGTy
   spotify:playlist:37i9dQZF1DX0XUsuxWHRQd
   ```
4. Salin **`sp_playlists.txt`** ke **root kartu TF** (`<TF_CARD>/sp_playlists.txt`). Lokasi pencarian backend:
   1. `/tmp/sdcard/sp_playlists.txt` (root kartu TF)
   2. `/tmp/sdcard/bitdisc_profile/sp_playlists.txt`
   3. `<TF_CARD>/apps/bitdisc/sp_playlists.txt`
5. Buka **BitDisc → Spotify**; daftar playlist akan di-cache selama 6 jam di `/tmp/sdcard/bitdisc_profile/sp_embed_cache.json` (tetap bisa dipakai saat jaringan bermasalah).

### Opsi tambahan: `sp_token.json` (OAuth PKCE)

Jika suatu saat ingin memakai helper OAuth resmi untuk akun Spotify sendiri (memerlukan aplikasi dari Spotify Developer Dashboard dengan Redirect URI `http://127.0.0.1:8888/callback`), jalankan di PC:

```powershell
tools\spotify_login.bat
```
atau:
```bash
node tools/spotify_login.mjs <CLIENT_ID>
```

Salin file `sp_token.json` yang dihasilkan ke root kartu TF (`<TF_CARD>/sp_token.json`). **File `sp_token.json` bersifat rahasia** (sudah diabaikan oleh `.gitignore`); catatan bahwa sebagian endpoint Web API Spotify bisa mengembalikan HTTP `403` pada akun tanpa akses khusus, sehingga mode **`sp_playlists.txt`** adalah jalur yang direkomendasikan.

## Lagu Local (SD Card)

Menu **Local** memindai file audio di kartu TF ke kategori **All Song**, **Artist**, **Album**, dan **Playlist**, serta membaca cover dan lirik langsung dari metadata file (ID3v2, Vorbis/FLAC, MP4). Gunakan ikon muat ulang di kanan atas header **Local** bila baru menambahkan lagu ke kartu.

## Companion Proxy (Opsional)

Jika ingin mengurangi rate-limit atau mempercepat resolusi streaming di jaringan tertentu, jalankan server Node.js zero-dependency di PC/Termux/VPS (disarankan memasang `yt-dlp`):

```bash
cd proxy
npm start
```

Lalu isi `"proxy_url": "http://<IP_PC_KAMU>:8787"` di `<TF_CARD>/apps/bitdisc/config.json`.

## Arsitektur

- **Frontend (`src/`)**: C + LVGL 8.4 (360×360 circular UI), kontrol hardware (`libdisc_hw.so.1`), output DAC dual CS43131 (`tinyalsa hw:0,3` + `/usr/lib/libfiio_decoder.so`).
- **Backend (`backend/`)**: Pure Go static binary (`GOOS=linux GOARCH=mipsle GOMIPS=softfloat`) untuk HTTPS/TLS 1.3, fallback DNS paralel (`udp4` → `tcp4` + DoH), sinkronisasi akun YT Music & Spotify publik/oEmbed, pemindai SD card, lirik LRCLIB, dan cache `/tmp/sdcard/bitdisc_cache/`.
- **Wi-Fi (`wifi.sh`)**: integrasi koneksi/scan WPA2-PSK langsung dari bar atas beranda.
- **Companion Proxy (`proxy/`)**: proxy Node.js opsional berbasis `yt-dlp`.

## Membangun Sendiri

### Opsi 1: GitHub Actions (Tanpa WSL/Docker)
1. Fork atau push repositori ini ke GitHub.
2. Buka tab **Actions → Build BitDisc MIPS Package → Run workflow**.
3. Unduh artifact **`BitDisc-TF`**.

### Opsi 2: WSL2 Ubuntu / Linux (x86_64)
```bash
sudo apt update && sudo apt install -y make git curl golang-go ca-certificates zip dpkg libgmp10 libmpfr6 libmpc3 zlib1g libstdc++6
bash build-wsl.sh
```
Hasil siap salin berada di `build/tfcard/apps/bitdisc/`.

## Kredit & Catatan

- SDK Snowsky Disc: [GoldMinerFangFish/snowsky_disc_third_party_application](https://github.com/GoldMinerFangFish/snowsky_disc_third_party_application) (`libdisc_hw.so.1` disertakan sesuai panduan SDK).
- Inspirasi antarmuka dan struktur dokumentasi: [devarify/rimakata](https://github.com/devarify/rimakata).
- BitDisc bukan produk resmi FiiO, Spotify, maupun Google/YouTube. Pastikan seluruh penggunaan cookie dan konten mematuhi ketentuan masing-masing layanan.
