package main

import (
	"path/filepath"
	"testing"
)

func TestParseSpotifyPublicRefs(t *testing.T) {
	input := `
# Komentar playlist favorit
https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M?si=abcdef
https://open.spotify.com/intl-id/album/4aawyAB9vmqN3uQ7FjRGTy?si=123
spotify:playlist:37i9dQZF1DXcBWIGoYBM5M
https://example.com/not-spotify
`
	refs := parseSpotifyPublicRefs(input)
	if len(refs) != 2 {
		t.Fatalf("expected 2 unique refs, got %d: %+v", len(refs), refs)
	}
	if refs[0].Type != "playlist" || refs[0].ID != "37i9dQZF1DXcBWIGoYBM5M" {
		t.Fatalf("unexpected ref[0]: %+v", refs[0])
	}
	if refs[1].Type != "album" || refs[1].ID != "4aawyAB9vmqN3uQ7FjRGTy" {
		t.Fatalf("unexpected ref[1]: %+v", refs[1])
	}
}

func TestParseSpotifyEmbedHTML(t *testing.T) {
	html := `<html><head></head><body><script id="__NEXT_DATA__" type="application/json">{"props":{"pageProps":{"state":{"data":{"entity":{"type":"playlist","name":"Lagu Santai","subtitle":"REI","coverArt":{"sources":[{"url":"https://i.scdn.co/image/cover1"}]},"trackList":[{"uri":"spotify:track:3h5T5JypYU7huFiVYhv1dr","title":"BbY WOW","subtitle":"KAROL G,\u00a0Judeline","duration":205400}]}}}}}}</script></body></html>`
	item, tracks, err := parseSpotifyEmbedHTML(html, SpotifyPublicRef{Type: "playlist", ID: "37i9dQZF1DXcBWIGoYBM5M"})
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if item.BrowseID != "sp_pub_playlist:37i9dQZF1DXcBWIGoYBM5M" || item.Title != "Lagu Santai" || item.Subtitle != "1 lagu" {
		t.Fatalf("unexpected item: %+v", item)
	}
	if len(tracks) != 1 || tracks[0].ID != "sp:3h5T5JypYU7huFiVYhv1dr" || tracks[0].Artist != "KAROL G, Judeline" || tracks[0].DurationSec != 205 {
		t.Fatalf("unexpected tracks: %+v", tracks)
	}
}

func TestSpotifyEmbedDiskCache(t *testing.T) {
	tmp := t.TempDir()
	origPath := embedCachePath
	defer func() {
		embedCacheMu.Lock()
		embedCachePath = origPath
		embedCache = make(map[string]cachedEmbedEntity)
		embedCacheLoaded = false
		embedCacheMu.Unlock()
	}()

	embedCacheMu.Lock()
	embedCachePath = filepath.Join(tmp, "sp_embed_cache.json")
	embedCache = map[string]cachedEmbedEntity{
		"playlist:abc123456789012": {
			Item:   CollectionItem{BrowseID: "sp_pub_playlist:abc123456789012", Title: "Cached PL", Subtitle: "1 lagu"},
			Tracks: []Track{{ID: "sp:t1", Title: "Song 1", Artist: "Artist 1", DurationSec: 180}},
		},
	}
	embedCacheLoaded = true
	saveEmbedCacheLocked()
	embedCache = make(map[string]cachedEmbedEntity)
	embedCacheLoaded = false
	embedCacheMu.Unlock()

	item, tracks, err := fetchSpotifyPublicEntity(nil, SpotifyPublicRef{Type: "playlist", ID: "abc123456789012"})
	if err != nil {
		t.Fatalf("expected cache hit without network, got err: %v", err)
	}
	if item.Title != "Cached PL" || len(tracks) != 1 || tracks[0].ID != "sp:t1" {
		t.Fatalf("unexpected cached result: item=%+v tracks=%+v", item, tracks)
	}
}

func TestSpotifyTrackThumbCacheAndURLCheck(t *testing.T) {
	if !isSpotifyAlbumArtURL("https://image-cdn-ak.spotifycdn.com/image/ab67616d00001e02255e131abc1410833be95673") {
		t.Fatal("expected album art URL to match")
	}
	if isSpotifyAlbumArtURL("https://mosaic.scdn.co/300/abc") {
		t.Fatal("playlist mosaic must not be treated as track album art")
	}
	if isSpotifyAlbumArtURL("https://image-cdn-fa.spotifycdn.com/image/ab67706c0000da841234") {
		t.Fatal("custom playlist cover must not be treated as track album art")
	}

	tmp := t.TempDir()
	origPath := spThumbCachePath
	defer func() {
		spThumbCacheMu.Lock()
		spThumbCachePath = origPath
		spThumbCache = make(map[string]string)
		spThumbCacheLoaded = false
		spThumbCacheMu.Unlock()
	}()

	spThumbCacheMu.Lock()
	spThumbCachePath = filepath.Join(tmp, "sp_thumb_cache.json")
	spThumbCache = map[string]string{
		"4uLU6hMCjMI75M1A2tKUQC": "https://image-cdn-ak.spotifycdn.com/image/ab67616d00001e02255e131abc1410833be95673",
	}
	spThumbCacheLoaded = true
	saveSPThumbCacheLocked()
	spThumbCache = make(map[string]string)
	spThumbCacheLoaded = false
	spThumbCacheMu.Unlock()

	got, err := fetchSpotifyTrackThumbURL(nil, "sp:4uLU6hMCjMI75M1A2tKUQC")
	if err != nil {
		t.Fatalf("expected thumb cache hit, got err: %v", err)
	}
	if !isSpotifyAlbumArtURL(got) {
		t.Fatalf("unexpected cached thumb url: %q", got)
	}
}
