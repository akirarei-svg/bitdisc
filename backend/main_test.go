package main

import (
	"encoding/hex"
	"image"
	"image/color"
	"testing"
)

func TestDeriveWPAPSK(t *testing.T) {
	// IEEE 802.11i test vector: passphrase="password", ssid="IEEE"
	ssidHex := hex.EncodeToString([]byte("IEEE"))
	got, err := deriveWPAPSK(ssidHex, "password")
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	want := "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"
	if got != want {
		t.Fatalf("got %s, want %s", got, want)
	}
}

func TestParseLRC(t *testing.T) {
	raw := "[00:00.00]Intro\n[00:12.50][01:05.00]Chorus line\n[invalid]skip\n"
	lines := parseLRC(raw)
	if len(lines) != 3 {
		t.Fatalf("expected 3 lines, got %d", len(lines))
	}
	if lines[0].TimeMS != 0 || lines[0].Text != "Intro" {
		t.Fatalf("unexpected line 0: %+v", lines[0])
	}
	if lines[1].TimeMS != 12500 || lines[1].Text != "Chorus line" {
		t.Fatalf("unexpected line 1: %+v", lines[1])
	}
	if lines[2].TimeMS != 65000 || lines[2].Text != "Chorus line" {
		t.Fatalf("unexpected line 2: %+v", lines[2])
	}
}

func TestCleanMusicMeta(t *testing.T) {
	a, ti := cleanMusicMeta("Dewa 19 - Topic", "Kangen (Official Music Video)")
	if a != "Dewa 19" || ti != "Kangen" {
		t.Fatalf("got artist=%q title=%q", a, ti)
	}
	a2, ti2 := cleanMusicMeta("Fafa Lyrics", "Dewa 19 - Kangen (Lirik Lagu)")
	if a2 != "Dewa 19" || ti2 != "Kangen" {
		t.Fatalf("got artist=%q title=%q", a2, ti2)
	}
}

func TestExtractVideoID(t *testing.T) {
	if got := extractVideoID("/watch?v=dQw4w9WgXcQ&list=RD1"); got != "dQw4w9WgXcQ" {
		t.Fatalf("got %q", got)
	}
	if got := extractVideoID("dQw4w9WgXcQ"); got != "dQw4w9WgXcQ" {
		t.Fatalf("got %q", got)
	}
	if got := extractVideoID("../etc/passwd"); got != "" {
		t.Fatalf("expected empty for traversal, got %q", got)
	}
}

func TestParseInnertubeSearchJSON(t *testing.T) {
	sample := `{"contents":{"musicResponsiveListItemRenderer":{"playlistItemData":{"videoId":"YKK5_OQiEa4"},"flexColumns":[{"musicResponsiveListItemFlexColumnRenderer":{"text":{"runs":[{"text":"Kangen"}]}}},{"musicResponsiveListItemFlexColumnRenderer":{"text":{"runs":[{"text":"Dewa 19 • Republik Cinta • 5:04"}]}}}]}}}`
	tracks, err := parseInnertubeSearchJSON([]byte(sample))
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if len(tracks) != 1 {
		t.Fatalf("expected 1 track, got %d", len(tracks))
	}
	if tracks[0].ID != "YKK5_OQiEa4" || tracks[0].Title != "Kangen" || tracks[0].Artist != "Dewa 19" || tracks[0].DurationSec != 304 {
		t.Fatalf("unexpected track: %+v", tracks[0])
	}
}

func TestRenderCircularBGRA(t *testing.T) {
	img := image.NewRGBA(image.Rect(0, 0, 200, 200))
	for y := 0; y < 200; y++ {
		for x := 0; x < 200; x++ {
			img.Set(x, y, color.RGBA{R: 40, G: 180, B: 230, A: 255})
		}
	}
	bgra, hex := renderCircularBGRA(img, coverSize)
	if len(bgra) != coverSize*coverSize*4 {
		t.Fatalf("unexpected size %d", len(bgra))
	}
	// Corner (0,0) must be transparent (alpha=0), center must be opaque (alpha=255)
	if bgra[3] != 0 {
		t.Fatalf("expected transparent corner, got alpha=%d", bgra[3])
	}
	centerOff := ((coverSize/2)*coverSize + coverSize/2) * 4
	if bgra[centerOff+3] != 255 {
		t.Fatalf("expected opaque center, got alpha=%d", bgra[centerOff+3])
	}
	if len(hex) != 6 {
		t.Fatalf("expected 6-char hex accent, got %q", hex)
	}
}
