package main

import (
	"strings"
	"testing"
)

func TestParseCookieHeaderAndNetscape(t *testing.T) {
	raw := "Cookie: SID=abc123; SAPISID=my_sapi_val; HSID=xyz\n"
	hdr, sapi := parseCookieContent(raw)
	if sapi != "my_sapi_val" {
		t.Fatalf("expected SAPISID my_sapi_val, got %q", sapi)
	}
	if !strings.Contains(hdr, "SID=abc123") || !strings.Contains(hdr, "SAPISID=my_sapi_val") {
		t.Fatalf("unexpected header: %q", hdr)
	}

	netscape := "# Netscape HTTP Cookie File\n" +
		".youtube.com\tTRUE\t/\tTRUE\t1999999999\t__Secure-3PAPISID\tsec_sapi\n" +
		".youtube.com\tTRUE\t/\tTRUE\t1999999999\tSID\tnet_sid\n" +
		".example.com\tTRUE\t/\tFALSE\t1999999999\tOTHER\tignore\n"
	hdr2, sapi2 := parseCookieContent(netscape)
	if sapi2 != "sec_sapi" {
		t.Fatalf("expected netscape fallback SAPISID sec_sapi, got %q", sapi2)
	}
	if strings.Contains(hdr2, "OTHER=ignore") || !strings.Contains(hdr2, "SID=net_sid") {
		t.Fatalf("unexpected netscape header: %q", hdr2)
	}
}

func TestComputeSAPISIDHash(t *testing.T) {
	got := computeSAPISIDHash(1700000000, "test_sapisid", "https://music.youtube.com")
	if !strings.HasPrefix(got, "SAPISIDHASH 1700000000_") || len(got) != len("SAPISIDHASH 1700000000_")+40 {
		t.Fatalf("unexpected SAPISIDHASH format: %q", got)
	}
}

func TestParseYTMusicBrowseTracksAndCollections(t *testing.T) {
	sample := []byte(`{
		"contents": {
			"items": [
				{
					"musicResponsiveListItemRenderer": {
						"playlistItemData": {"videoId": "2TEAh5SHZGs"},
						"thumbnail": {"musicThumbnailRenderer": {"thumbnail": {"thumbnails": [{"url": "https://lh3.googleusercontent.com/abc=w60-h60"}]}}},
						"flexColumns": [
							{"musicResponsiveListItemFlexColumnRenderer": {"text": {"runs": [{"text": "Kangen"}]}}},
							{"musicResponsiveListItemFlexColumnRenderer": {"text": {"runs": [{"text": "Dewa 19"}, {"text": " • "}, {"text": "5:30"}]}}}
						]
					}
				},
				{
					"musicTwoRowItemRenderer": {
						"title": {"runs": [{"text": "Malam Santai"}]},
						"subtitle": {"runs": [{"text": "Playlist • 24 lagu"}]},
						"navigationEndpoint": {"browseEndpoint": {"browseId": "VLPL123456"}},
						"thumbnailRenderer": {"musicThumbnailRenderer": {"thumbnail": {"thumbnails": [{"url": "https://lh3.googleusercontent.com/pl=w120-h120"}]}}}
					}
				}
			]
		}
	}`)

	tracks, err := parseYTMusicBrowseTracks(sample, 10)
	if err != nil {
		t.Fatalf("parse tracks error: %v", err)
	}
	if len(tracks) != 1 || tracks[0].ID != "2TEAh5SHZGs" || tracks[0].Title != "Kangen" || tracks[0].Artist != "Dewa 19" || tracks[0].DurationSec != 330 {
		t.Fatalf("unexpected tracks: %+v", tracks)
	}
	if !strings.Contains(tracks[0].ThumbURL, "=w360-h360") {
		t.Fatalf("expected upgraded thumb url, got %q", tracks[0].ThumbURL)
	}

	cols, err := parseYTMusicBrowseCollections(sample, "playlists", 10)
	if err != nil {
		t.Fatalf("parse collections error: %v", err)
	}
	if len(cols) != 1 || cols[0].BrowseID != "VLPL123456" || cols[0].Title != "Malam Santai" {
		t.Fatalf("unexpected collections: %+v", cols)
	}

	albSample := []byte(`{"contents":{"items":[
		{"musicTwoRowItemRenderer":{"title":{"runs":[{"text":"Album A"}]},"subtitle":{"runs":[{"text":"Artist"}]},"navigationEndpoint":{"browseEndpoint":{"browseId":"MPREb_abc123"}}}},
		{"musicTwoRowItemRenderer":{"title":{"runs":[{"text":"Album B"}]},"subtitle":{"runs":[{"text":"Artist"}]},"navigationEndpoint":{"browseEndpoint":{"browseId":"FEmusic_library_privately_owned_release_detail_xyz"}}}},
		{"musicTwoRowItemRenderer":{"title":{"runs":[{"text":"Album C"}]},"subtitle":{"runs":[{"text":"Artist"}]},"navigationEndpoint":{"browseEndpoint":{"browseId":"VLOLAK5uy_test"}}}},
		{"musicTwoRowItemRenderer":{"title":{"runs":[{"text":"Skip Hub"}]},"subtitle":{"runs":[{"text":"Hub"}]},"navigationEndpoint":{"browseEndpoint":{"browseId":"FEmusic_liked_albums"}}}}
	]}}`)
	albs, err := parseYTMusicBrowseCollections(albSample, "albums", 10)
	if err != nil {
		t.Fatalf("parse albums error: %v", err)
	}
	if len(albs) != 3 {
		t.Fatalf("expected 3 albums, got %d: %+v", len(albs), albs)
	}

	contSample := []byte(`{"contents":{"section":[
		{"musicResponsiveListItemRenderer":{
			"playlistItemData":{"videoId":"2TEAh5SHZGs"},
			"flexColumns":[{"musicResponsiveListItemFlexColumnRenderer":{"text":{"runs":[{"text":"Song 1"}]}}}]
		}},
		{"continuationItemRenderer":{"continuationEndpoint":{"continuationCommand":{"token":"TOK_PAGE_2"}}}}
	]}}`)
	seen := make(map[string]bool)
	var paged []Track
	added, tok, err := parseYTMusicBrowseTracksPage(contSample, seen, 600, &paged)
	if err != nil || added != 1 || tok != "TOK_PAGE_2" {
		t.Fatalf("unexpected continuation parse: added=%d tok=%q err=%v", added, tok, err)
	}
}

func TestIsYTMusicLoggedOut(t *testing.T) {
	out := []byte(`{"responseContext":{"serviceTrackingParams":[{"service":"GFEEDBACK","params":[{"key":"logged_in","value":"0"}]}]}}`)
	in := []byte(`{"responseContext":{"serviceTrackingParams":[{"service":"GFEEDBACK","params":[{"key":"logged_in","value":"1"}]}]}}`)
	if !isYTMusicLoggedOut(out) {
		t.Fatal("expected logged_in=0 to be detected")
	}
	if isYTMusicLoggedOut(in) {
		t.Fatal("expected logged_in=1 not to be flagged")
	}
	if isYTMusicLoggedOut([]byte(`{}`)) {
		t.Fatal("expected empty response not to be flagged")
	}
}
