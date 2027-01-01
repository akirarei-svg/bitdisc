# Panduan Pasang & Konfigurasi BitDisc

Panduan lengkap untuk memasang BitDisc di **FiiO Snowsky Disc** (firmware v2.73+), mengatur Wi-Fi, menambahkan **cookie YouTube Music**, dan menambahkan **playlist Spotify**.

## 1. Pemasangan Pertama Kali

1. Unduh **`BitDisc-TF.zip`** dari halaman **Releases** (bukan tombol **Code → Download ZIP**).
2. Ekstrak file zip tersebut.
3. Salin folder `apps/bitdisc/` ke root (bagian paling luar) kartu TF:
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
4. Pasang kembali kartu TF ke Snowsky Disc.
5. Buka **Browse files → `apps/bitdisc` → ketuk `app.json` → pilih OK**.
6. Kembali ke layar utama, geser sampai ketemu **BitDisc**, lalu ketuk untuk membuka.

> **Catatan ukuran ikon:** `icon.png` versi `0.2.0` berukuran **`150×150`** RGBA (sesuai batas SDK maksimal `180×180`, `256 KiB`). Jika sebelumnya memakai versi dengan ukuran ikon berbeda (`120×120` atau `144×144`), **wajib uninstall lalu install ulang** di **Settings → App management** setelah menimpa file agar cache stride ikon di firmware ikut diperbarui.

## 2. Menghubungkan Wi-Fi

1. Di **Beranda** BitDisc, ketuk ikon **Wi-Fi** di bagian atas (tengah).
2. Pilih jaringan Wi-Fi dan masukkan password menggunakan keyboard flat di layar.
3. Setelah terhubung, ikon **Wi-Fi** di bar atas beranda berubah menjadi **hijau** (`#34D399`). Menu **Pengaturan** tidak lagi memuat menu Wi-Fi ganda.

## 3. Menambahkan Cookie YouTube Music (`yt_cookie.txt`)

1. Login ke [https://music.youtube.com](https://music.youtube.com) di browser desktop.
2. Ekspor cookie:
   - **Cara A (Header `Cookie:`):** Tekan `F12` → tab **Network** → refresh halaman → pilih request ke `music.youtube.com` → pada **Request Headers**, salin nilai `Cookie: ...`.
   - **Cara B (Netscape):** Gunakan ekstensi export cookies ke format Netscape (`# Netscape HTTP Cookie File`, mendukung baris `#HttpOnly_`).
3. Simpan sebagai **`yt_cookie.txt`** (encoding UTF-8).
4. Letakkan di root kartu TF: `<TF_CARD>/yt_cookie.txt` (lokasi alternatif yang juga dibaca: `bitdisc_profile/yt_cookie.txt`, `cookies.txt`, atau `apps/bitdisc/yt_cookie.txt`).
5. Buka ulang BitDisc dan masuk ke kartu **YT Music** (`Disukai`, `Playlist`, `Artis`, `Album`, `Untukmu`).

## 4. Menambahkan Playlist Spotify (`sp_playlists.txt`)

1. Pastikan playlist/album Spotify disetel **Publik**.
2. Salin tautan (`https://open.spotify.com/playlist/...`, `https://open.spotify.com/album/...`, atau URI `spotify:playlist:...`).
3. Buat file **`sp_playlists.txt`** berisi satu link per baris:
   ```text
   # Contoh isi sp_playlists.txt
   https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M
   https://open.spotify.com/album/4aawyAB9vmqN3uQ7FjRGTy
   ```
4. Letakkan di root kartu TF: `<TF_CARD>/sp_playlists.txt` (alternatif: `bitdisc_profile/sp_playlists.txt` atau `apps/bitdisc/sp_playlists.txt`).
5. Buka **BitDisc → Spotify**. Daftar lagu akan di-cache 6 jam dan cover per lagu diambil otomatis dari oEmbed `ab67616d`.

## 5. Pengaturan `config.json` (Opsional)

File `<TF_CARD>/apps/bitdisc/config.json`:

| Field | Default | Fungsi |
| :--- | :--- | :--- |
| `proxy_url` | `""` | URL Companion Proxy (misal `"http://192.168.1.10:8787"`) |
| `cache_dir` | `"/tmp/sdcard/bitdisc_cache"` | Lokasi cache audio sementara |
| `cache_max_tracks` | `3` | Batas maksimum lagu yang disimpan di cache |
| `offline_cache` | `false` | Aktifkan penyimpanan cache lagu offline |
| `prefer_format` | `"m4a"` | Format stream pilihan |
| `default_volume` | `65` | Volume awal aplikasi |

## 6. Pemecahan Masalah

- **Ikon bergaris miring / tampilan rusak di launcher:** ukuran `icon.png` berubah dari versi lama. Uninstall BitDisc di **Settings → App management**, lalu install ulang lewat `Browse files → apps/bitdisc → app.json`.
- **`all dns resolvers timed out`:** cek koneksi Wi-Fi (ikon harus hijau), lalu coba lagi. BitDisc sudah mencoba `udp4` lalu paralel `tcp4` + DoH (`1.0.0.1` / `223.5.5.5`).
- **Playlist Spotify tidak muncul:** pastikan playlist berstatus **Publik**, format URL valid, dan tidak salah nama file (harus `sp_playlists.txt`, bukan `sp_playlists.txt.txt`).
- **YT Music kosong / minta login:** periksa kembali isi `yt_cookie.txt` (harus memuat `SAPISID` / `__Secure-3PAPISID` dari `music.youtube.com` saat sudah login).
- **Lagu baru di kartu TF tidak tampil di Local:** buka menu **Local**, lalu tekan tombol muat ulang di kanan atas header.
- **Melihat log debug:** periksa file log `bitdisc.log` yang dibuat saat aplikasi berjalan bila terjadi kendala pemutaran.
