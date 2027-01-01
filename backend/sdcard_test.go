package main

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

func TestSDLibraryScanAndCategories(t *testing.T) {
	root := t.TempDir()
	// Create audio folders + skip folders
	indDir := filepath.Join(root, "Indonesia")
	jpDir := filepath.Join(root, "Japanese")
	skipDir := filepath.Join(root, "bitdisc_cache")
	for _, d := range []string{indDir, jpDir, skipDir} {
		if err := os.MkdirAll(d, 0755); err != nil {
			t.Fatal(err)
		}
	}

	song1 := filepath.Join(indDir, "Dewa 19 - Kangen.mp3")
	song2 := filepath.Join(indDir, "Hindia - Secukupnya.flac")
	song3 := filepath.Join(jpDir, "RADWIMPS - Sparkle.m4a")
	ignored := filepath.Join(skipDir, "cached.m4a")
	for _, p := range []string{song1, song2, song3, ignored} {
		if err := os.WriteFile(p, []byte("dummy"), 0644); err != nil {
			t.Fatal(err)
		}
	}

	// M3U playlist referencing relative and absolute paths
	m3u := filepath.Join(root, "Favorit.m3u8")
	content := "#EXTM3U\nIndonesia/Dewa 19 - Kangen.mp3\n" + song3 + "\n"
	if err := os.WriteFile(m3u, []byte(content), 0644); err != nil {
		t.Fatal(err)
	}

	lib := newSDLibrary(root, filepath.Join(root, "no_stock.db"))
	songs, folders, artists, albums, playlists := lib.Scan()
	if songs != 3 || folders != 2 || artists != 3 || albums != 2 || playlists != 1 {
		t.Fatalf("unexpected stats: songs=%d folders=%d artists=%d albums=%d playlists=%d",
			songs, folders, artists, albums, playlists)
	}

	plCols := lib.ListCollections("playlists")
	if len(plCols) != 1 || plCols[0].Title != "Favorit" {
		t.Fatalf("unexpected playlists: %+v", plCols)
	}
	plTracks := lib.ListTracks("playlist", "Favorit")
	if len(plTracks) != 2 {
		t.Fatalf("expected 2 tracks in Favorit, got %d", len(plTracks))
	}

	indTracks := lib.ListTracks("folder", "Indonesia")
	if len(indTracks) != 2 || indTracks[0].Artist != "Dewa 19" || indTracks[0].Title != "Kangen" {
		t.Fatalf("unexpected folder tracks: %+v", indTracks)
	}
}

func TestEmbeddedLyricsMetadata(t *testing.T) {
	tmp := t.TempDir()

	// 1. FLAC with VORBIS_COMMENT LYRICS (synced LRC)
	var vc bytes.Buffer
	writeLE32 := func(v uint32) {
		var b [4]byte
		binary.LittleEndian.PutUint32(b[:], v)
		vc.Write(b[:])
	}
	vendor := "test"
	writeLE32(uint32(len(vendor)))
	vc.WriteString(vendor)
	writeLE32(1)
	entry := "LYRICS=[00:01.00]Halo dunia\n[00:04.50]Cek lirik"
	writeLE32(uint32(len(entry)))
	vc.WriteString(entry)

	var flac bytes.Buffer
	flac.WriteString("fLaC")
	blen := vc.Len()
	flac.Write([]byte{0x84, byte(blen >> 16), byte(blen >> 8), byte(blen)}) // isLast=1, type=4
	flac.Write(vc.Bytes())
	flacPath := filepath.Join(tmp, "song.flac")
	if err := os.WriteFile(flacPath, flac.Bytes(), 0644); err != nil {
		t.Fatal(err)
	}
	lines, synced := readLocalLRC(flacPath)
	if !synced || len(lines) != 2 || lines[0].TimeMS != 1000 || lines[0].Text != "Halo dunia" {
		t.Fatalf("unexpected FLAC lyrics: synced=%v lines=%+v", synced, lines)
	}

	// 2. MP3 with ID3v2.3 USLT frame (unsynced plain text)
	usltBody := append([]byte{3, 'e', 'n', 'g', 0}, []byte("Baris satu\nBaris dua")...)
	var mp3 bytes.Buffer
	tagLen := 10 + len(usltBody)
	mp3.Write([]byte{'I', 'D', '3', 3, 0, 0, byte((tagLen >> 21) & 0x7f), byte((tagLen >> 14) & 0x7f), byte((tagLen >> 7) & 0x7f), byte(tagLen & 0x7f)})
	mp3.WriteString("USLT")
	var sz4 [4]byte
	binary.BigEndian.PutUint32(sz4[:], uint32(len(usltBody)))
	mp3.Write(sz4[:])
	mp3.Write([]byte{0, 0})
	mp3.Write(usltBody)
	mp3Path := filepath.Join(tmp, "song.mp3")
	if err := os.WriteFile(mp3Path, mp3.Bytes(), 0644); err != nil {
		t.Fatal(err)
	}
	mlines, msynced := readLocalLRC(mp3Path)
	if msynced || len(mlines) != 2 || mlines[0].Text != "Baris satu" || mlines[1].Text != "Baris dua" {
		t.Fatalf("unexpected MP3 USLT lyrics: synced=%v lines=%+v", msynced, mlines)
	}
}

func TestID3ExtendedHeaderAPIC(t *testing.T) {
	tmp := t.TempDir()
	// Minimal ID3v2.3 tag with 10-byte extended header (flags=0x40) followed by APIC frame (front cover = 3)
	fakeImg := []byte{0xFF, 0xD8, 0xFF, 0xE0, 1, 2, 3, 4, 5, 6, 7, 8}
	apicBody := append([]byte{0}, []byte("image/jpeg")...)
	apicBody = append(apicBody, 0, 3, 0) // null + picType=3 + empty desc null
	apicBody = append(apicBody, fakeImg...)

	extHdr := make([]byte, 10)
	binary.BigEndian.PutUint32(extHdr[0:4], 6) // ext header size excluding these 4 bytes

	frameHdr := make([]byte, 10)
	copy(frameHdr[0:4], "APIC")
	binary.BigEndian.PutUint32(frameHdr[4:8], uint32(len(apicBody)))

	tagLen := len(extHdr) + len(frameHdr) + len(apicBody)
	var mp3 bytes.Buffer
	mp3.Write([]byte{'I', 'D', '3', 3, 0, 0x40,
		byte((tagLen >> 21) & 0x7f), byte((tagLen >> 14) & 0x7f),
		byte((tagLen >> 7) & 0x7f), byte(tagLen & 0x7f)})
	mp3.Write(extHdr)
	mp3.Write(frameHdr)
	mp3.Write(apicBody)

	p := filepath.Join(tmp, "ext.mp3")
	if err := os.WriteFile(p, mp3.Bytes(), 0644); err != nil {
		t.Fatal(err)
	}
	got := extractID3Picture(p)
	if !bytes.Equal(got, fakeImg) {
		t.Fatalf("expected APIC bytes %x, got %x", fakeImg, got)
	}
}
