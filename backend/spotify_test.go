package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestSpotifyAuthReload(t *testing.T) {
	tmp := t.TempDir()
	tokPath := filepath.Join(tmp, "sp_token.json")
	if err := os.WriteFile(tokPath, []byte(`{"client_id":"abc123","refresh_token":"ref_xyz"}`), 0644); err != nil {
		t.Fatal(err)
	}
	sa := newSpotifyAuth(tmp)
	ok, detail := sa.Status()
	if !ok {
		t.Fatalf("expected valid spotify token, got detail=%q", detail)
	}
}

func TestParseSpotifyResponses(t *testing.T) {
	plJSON := []byte(`{"items":[{"id":"pl1","name":"Chill Night","images":[{"url":"https://i.scdn.co/a.jpg","width":300}],"tracks":{"total":18}}]}`)
	pls, err := parseSpotifyPlaylistsJSON(plJSON)
	if err != nil || len(pls) != 1 || pls[0].BrowseID != "sp_pl:pl1" || pls[0].Subtitle != "18 lagu" {
		t.Fatalf("unexpected playlists: %+v err=%v", pls, err)
	}

	albJSON := []byte(`{"items":[{"album":{"id":"alb1","name":"Bintang Lima","images":[{"url":"https://i.scdn.co/b.jpg","width":300}],"artists":[{"name":"Dewa 19"}]}}]}`)
	albs, err := parseSpotifyAlbumsJSON(albJSON)
	if err != nil || len(albs) != 1 || albs[0].BrowseID != "sp_alb:alb1" || albs[0].Subtitle != "Dewa 19" {
		t.Fatalf("unexpected albums: %+v err=%v", albs, err)
	}

	savedJSON := []byte(`{"items":[{"track":{"id":"4cOdK2wGLETKBW3PvgPWqT","name":"Separuh Nafas","duration_ms":298000,"artists":[{"name":"Dewa 19"}],"album":{"images":[{"url":"https://i.scdn.co/c.jpg","width":300}]}}}]}`)
	tracks, err := parseSpotifySavedTracksJSON(savedJSON)
	if err != nil || len(tracks) != 1 || tracks[0].ID != "sp:4cOdK2wGLETKBW3PvgPWqT" || tracks[0].DurationSec != 298 {
		t.Fatalf("unexpected saved tracks: %+v err=%v", tracks, err)
	}
	if !isSpotifyTrackID(tracks[0].ID) || spotifySafeFileID(tracks[0].ID) != "sp_4cOdK2wGLETKBW3PvgPWqT" {
		t.Fatalf("unexpected spotify id helpers for %q", tracks[0].ID)
	}
}
