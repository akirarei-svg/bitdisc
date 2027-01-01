package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"
)

const (
	spotifyAuthURL = "https://accounts.spotify.com/api/token"
	spotifyAPIBase = "https://api.spotify.com/v1"
)

var validSpotifyTrackID = regexp.MustCompile(`^[A-Za-z0-9]{10,32}$`)

type SpotifyTokenFile struct {
	ClientID     string `json:"client_id"`
	RefreshToken string `json:"refresh_token"`
	AccessToken  string `json:"access_token,omitempty"`
	ExpiresAt    int64  `json:"expires_at,omitempty"`
}

type SpotifyAuth struct {
	mu           sync.Mutex
	refreshMu    sync.Mutex
	path         string
	data         SpotifyTokenFile
	sessionToken bool
	valid        bool
	detail       string
}

func spotifyTokenSearchPaths(appDir string) []string {
	paths := []string{
		"/tmp/sdcard/sp_token.json",
		"/tmp/sdcard/bitdisc_profile/sp_token.json",
	}
	if appDir != "" {
		paths = append(paths, filepath.Join(appDir, "sp_token.json"))
	}
	return paths
}

func newSpotifyAuth(appDir string) *SpotifyAuth {
	sa := &SpotifyAuth{}
	sa.Reload(appDir)
	return sa
}

func (s *SpotifyAuth) Reload(appDir string) (bool, string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.valid = false
	s.path = ""
	s.data = SpotifyTokenFile{}
	s.sessionToken = false
	s.detail = "Taruh sp_token.json di kartu TF"

	for _, p := range spotifyTokenSearchPaths(appDir) {
		raw, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		var tf SpotifyTokenFile
		if err := json.Unmarshal(raw, &tf); err != nil {
			s.path = p
			s.detail = "JSON tidak valid: " + filepath.Base(p)
			return false, s.detail
		}
		tf.ClientID = strings.TrimSpace(tf.ClientID)
		tf.RefreshToken = strings.TrimSpace(tf.RefreshToken)
		if tf.ClientID == "" || tf.RefreshToken == "" {
			s.path = p
			s.detail = "client_id / refresh_token kosong"
			return false, s.detail
		}
		tf.ExpiresAt = 0
		s.path = p
		s.data = tf
		s.sessionToken = false
		s.valid = true
		s.detail = "Aktif (" + filepath.Base(p) + ")"
		return true, s.detail
	}
	return false, s.detail
}

func (s *SpotifyAuth) Status() (bool, string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.valid, s.detail
}

func (s *SpotifyAuth) AccessToken(client *http.Client) (string, error) {
	s.mu.Lock()
	if !s.valid {
		msg := s.detail
		s.mu.Unlock()
		return "", errors.New(msg)
	}
	now := time.Now().Unix()
	if s.sessionToken && s.data.AccessToken != "" && s.data.ExpiresAt > now+60 {
		tok := s.data.AccessToken
		s.mu.Unlock()
		return tok, nil
	}
	s.mu.Unlock()

	s.refreshMu.Lock()
	defer s.refreshMu.Unlock()

	s.mu.Lock()
	if !s.valid {
		msg := s.detail
		s.mu.Unlock()
		return "", errors.New(msg)
	}
	now = time.Now().Unix()
	if s.sessionToken && s.data.AccessToken != "" && s.data.ExpiresAt > now+60 {
		tok := s.data.AccessToken
		s.mu.Unlock()
		return tok, nil
	}
	cid := s.data.ClientID
	rt := s.data.RefreshToken
	path := s.path
	s.mu.Unlock()

	form := url.Values{}
	form.Set("grant_type", "refresh_token")
	form.Set("refresh_token", rt)
	form.Set("client_id", cid)

	req, err := http.NewRequest(http.MethodPost, spotifyAuthURL, strings.NewReader(form.Encode()))
	if err != nil {
		return "", err
	}
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	req.Header.Set("User-Agent", ytWebUA)

	resp, err := client.Do(req)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if err != nil {
		return "", err
	}
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("Spotify auth HTTP %d", resp.StatusCode)
	}
	var tokResp struct {
		AccessToken  string `json:"access_token"`
		RefreshToken string `json:"refresh_token"`
		ExpiresIn    int64  `json:"expires_in"`
	}
	if err := json.Unmarshal(raw, &tokResp); err != nil || tokResp.AccessToken == "" {
		return "", errors.New("Spotify token response invalid")
	}
	if tokResp.ExpiresIn <= 0 {
		tokResp.ExpiresIn = 3600
	}

	s.mu.Lock()
	if s.valid && s.path == path && s.data.ClientID == cid {
		s.data.AccessToken = tokResp.AccessToken
		s.data.ExpiresAt = time.Now().Unix() + tokResp.ExpiresIn
		s.sessionToken = true
		if tokResp.RefreshToken != "" && tokResp.RefreshToken != s.data.RefreshToken {
			s.data.RefreshToken = tokResp.RefreshToken
			// Persist rotated refresh_token back to sp_token.json (best effort)
			if out, merr := json.MarshalIndent(SpotifyTokenFile{
				ClientID:     s.data.ClientID,
				RefreshToken: s.data.RefreshToken,
			}, "", "  "); merr == nil && path != "" {
				_ = writeAtomic(path, out)
			}
		}
	}
	tok := tokResp.AccessToken
	s.mu.Unlock()
	return tok, nil
}

func (s *SpotifyAuth) apiRequest(client *http.Client, method, pathAndQuery string) ([]byte, error) {
	tok, err := s.AccessToken(client)
	if err != nil {
		return nil, err
	}
	doReq := func(bearer string) (*http.Response, []byte, error) {
		req, err := http.NewRequest(method, spotifyAPIBase+pathAndQuery, nil)
		if err != nil {
			return nil, nil, err
		}
		req.Header.Set("Authorization", "Bearer "+bearer)
		req.Header.Set("Accept", "application/json")
		req.Header.Set("User-Agent", ytWebUA)
		resp, err := client.Do(req)
		if err != nil {
			return nil, nil, err
		}
		defer resp.Body.Close()
		body, err := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
		return resp, body, err
	}

	resp, body, err := doReq(tok)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode == http.StatusUnauthorized {
		// Force refresh once only if no other goroutine already replaced tok.
		s.mu.Lock()
		if s.data.AccessToken == tok {
			s.data.AccessToken = ""
			s.data.ExpiresAt = 0
			s.sessionToken = false
		}
		s.mu.Unlock()
		tok2, terr := s.AccessToken(client)
		if terr != nil {
			return nil, terr
		}
		resp, body, err = doReq(tok2)
		if err != nil {
			return nil, err
		}
	}
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		msg := extractSpotifyErrorMessage(body)
		if resp.StatusCode == http.StatusForbidden && strings.Contains(strings.ToLower(msg), "premium subscription required") {
			return nil, errors.New("Spotify 403: Owner app wajib Premium (kebijakan Spotify 2026). Gunakan YouTube Music atau aktifkan Premium.")
		}
		if msg != "" {
			return nil, fmt.Errorf("Spotify %d: %s", resp.StatusCode, msg)
		}
		return nil, fmt.Errorf("Spotify API HTTP %d", resp.StatusCode)
	}
	return body, nil
}

func extractSpotifyErrorMessage(body []byte) string {
	var e struct {
		Error struct {
			Message string `json:"message"`
		} `json:"error"`
	}
	if err := json.Unmarshal(body, &e); err == nil && strings.TrimSpace(e.Error.Message) != "" {
		return sanitizeField(e.Error.Message)
	}
	s := sanitizeField(string(body))
	if len(s) > 100 {
		s = s[:100]
	}
	return s
}

type spImage struct {
	URL    string `json:"url"`
	Width  int    `json:"width"`
	Height int    `json:"height"`
}

type spArtist struct {
	ID     string    `json:"id"`
	Name   string    `json:"name"`
	Images []spImage `json:"images"`
}

type spAlbum struct {
	ID      string     `json:"id"`
	Name    string     `json:"name"`
	Images  []spImage  `json:"images"`
	Artists []spArtist `json:"artists"`
}

type spTrack struct {
	ID         string     `json:"id"`
	Name       string     `json:"name"`
	DurationMS int        `json:"duration_ms"`
	Artists    []spArtist `json:"artists"`
	Album      spAlbum    `json:"album"`
}

func pickSpotifyImage(imgs []spImage) string {
	if len(imgs) == 0 {
		return ""
	}
	// Prefer ~300px square cover for fast download & sharp 360x360 display
	best := imgs[0].URL
	bestDiff := math.Abs(float64(imgs[0].Width) - 360.0)
	for _, im := range imgs[1:] {
		if im.URL == "" {
			continue
		}
		d := math.Abs(float64(im.Width) - 360.0)
		if d < bestDiff {
			best = im.URL
			bestDiff = d
		}
	}
	return best
}

func joinSpotifyArtists(arts []spArtist) string {
	if len(arts) == 0 {
		return "Spotify"
	}
	names := make([]string, 0, len(arts))
	for _, a := range arts {
		if n := sanitizeField(a.Name); n != "" {
			names = append(names, n)
		}
	}
	if len(names) == 0 {
		return "Spotify"
	}
	return strings.Join(names, ", ")
}

func spTrackToBitDisc(st spTrack, fallbackThumb string) (Track, bool) {
	if st.ID == "" || strings.TrimSpace(st.Name) == "" {
		return Track{}, false
	}
	thumb := pickSpotifyImage(st.Album.Images)
	if thumb == "" {
		thumb = fallbackThumb
	}
	return Track{
		ID:          "sp:" + st.ID,
		Title:       sanitizeField(st.Name),
		Artist:      joinSpotifyArtists(st.Artists),
		DurationSec: (st.DurationMS + 500) / 1000,
		ThumbURL:    thumb,
	}, true
}

func isSpotifyTrackID(id string) bool {
	return strings.HasPrefix(id, "sp:") && validSpotifyTrackID.MatchString(strings.TrimPrefix(id, "sp:"))
}

func spotifySafeFileID(id string) string {
	if strings.HasPrefix(id, "sp:") {
		return "sp_" + strings.TrimPrefix(id, "sp:")
	}
	return id
}

func (s *SpotifyAuth) BrowseCollections(client *http.Client, kind string) ([]CollectionItem, error) {
	switch kind {
	case "playlists":
		raw, err := s.apiRequest(client, http.MethodGet, "/me/playlists?limit=50")
		if err != nil {
			return nil, err
		}
		return parseSpotifyPlaylistsJSON(raw)
	case "albums":
		raw, err := s.apiRequest(client, http.MethodGet, "/me/albums?limit=50")
		if err != nil {
			return nil, err
		}
		return parseSpotifyAlbumsJSON(raw)
	case "artists":
		raw, err := s.apiRequest(client, http.MethodGet, "/me/following?type=artist&limit=50")
		if err != nil {
			return nil, err
		}
		return parseSpotifyArtistsJSON(raw)
	default:
		return nil, errors.New("unknown spotify collection kind")
	}
}

func (s *SpotifyAuth) BrowseTracks(client *http.Client, kind, browseID string) ([]Track, error) {
	switch kind {
	case "liked":
		raw, err := s.apiRequest(client, http.MethodGet, "/me/tracks?limit=50")
		if err != nil {
			return nil, err
		}
		return parseSpotifySavedTracksJSON(raw)
	case "home":
		raw, err := s.apiRequest(client, http.MethodGet, "/me/top/tracks?limit=30&time_range=short_term")
		if err != nil {
			return nil, err
		}
		tracks, perr := parseSpotifyTrackListJSON(raw)
		if perr == nil && len(tracks) == 0 {
			if raw2, err2 := s.apiRequest(client, http.MethodGet, "/me/top/tracks?limit=30&time_range=medium_term"); err2 == nil {
				return parseSpotifyTrackListJSON(raw2)
			}
		}
		return tracks, perr
	case "history":
		raw, err := s.apiRequest(client, http.MethodGet, "/me/player/recently-played?limit=40")
		if err != nil {
			return nil, err
		}
		return parseSpotifySavedTracksJSON(raw)
	case "detail":
		if strings.HasPrefix(browseID, "sp_pl:") {
			pid := strings.TrimPrefix(browseID, "sp_pl:")
			raw, err := s.apiRequest(client, http.MethodGet, "/playlists/"+url.PathEscape(pid)+"/items?additional_types=track&limit=50")
			if err != nil {
				// Fallback to legacy /tracks if older app/proxy
				if raw2, err2 := s.apiRequest(client, http.MethodGet, "/playlists/"+url.PathEscape(pid)+"/tracks?additional_types=track&limit=50"); err2 == nil {
					return parseSpotifySavedTracksJSON(raw2)
				}
				return nil, err
			}
			return parseSpotifySavedTracksJSON(raw)
		}
		if strings.HasPrefix(browseID, "sp_alb:") {
			aid := strings.TrimPrefix(browseID, "sp_alb:")
			raw, err := s.apiRequest(client, http.MethodGet, "/albums/"+url.PathEscape(aid))
			if err != nil {
				return nil, err
			}
			return parseSpotifyAlbumDetailJSON(raw)
		}
		if strings.HasPrefix(browseID, "sp_art:") {
			arid := strings.TrimPrefix(browseID, "sp_art:")
			raw, err := s.apiRequest(client, http.MethodGet, "/artists/"+url.PathEscape(arid)+"/top-tracks")
			if err != nil {
				return nil, err
			}
			return parseSpotifyArtistTopJSON(raw)
		}
		return nil, errors.New("unknown spotify browse id")
	default:
		return nil, errors.New("unknown spotify browse kind")
	}
}

func (s *SpotifyAuth) SearchTracks(client *http.Client, query string) ([]Track, error) {
	u := "/search?type=track&limit=25&q=" + url.QueryEscape(strings.TrimSpace(query))
	raw, err := s.apiRequest(client, http.MethodGet, u)
	if err != nil {
		return nil, err
	}
	var resp struct {
		Tracks struct {
			Items []spTrack `json:"items"`
		} `json:"tracks"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	out := make([]Track, 0, len(resp.Tracks.Items))
	for _, st := range resp.Tracks.Items {
		if t, ok := spTrackToBitDisc(st, ""); ok {
			out = append(out, t)
		}
	}
	return out, nil
}

func (s *SpotifyAuth) SetLike(client *http.Client, trackID string, like bool) error {
	rawID := strings.TrimPrefix(trackID, "sp:")
	if !validSpotifyTrackID.MatchString(rawID) {
		return errors.New("invalid spotify track id")
	}
	method := http.MethodDelete
	if like {
		method = http.MethodPut
	}
	_, err := s.apiRequest(client, method, "/me/tracks?ids="+url.QueryEscape(rawID))
	return err
}

func parseSpotifyPlaylistsJSON(raw []byte) ([]CollectionItem, error) {
	var resp struct {
		Items []struct {
			ID     string    `json:"id"`
			Name   string    `json:"name"`
			Images []spImage `json:"images"`
			Tracks struct {
				Total int `json:"total"`
			} `json:"tracks"`
		} `json:"items"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	out := make([]CollectionItem, 0, len(resp.Items))
	for _, p := range resp.Items {
		if p.ID == "" || strings.TrimSpace(p.Name) == "" {
			continue
		}
		out = append(out, CollectionItem{
			BrowseID: "sp_pl:" + p.ID,
			Title:    sanitizeField(p.Name),
			Subtitle: fmt.Sprintf("%d lagu", p.Tracks.Total),
			ThumbURL: pickSpotifyImage(p.Images),
		})
	}
	return out, nil
}

func parseSpotifyAlbumsJSON(raw []byte) ([]CollectionItem, error) {
	var resp struct {
		Items []struct {
			Album spAlbum `json:"album"`
		} `json:"items"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	out := make([]CollectionItem, 0, len(resp.Items))
	for _, it := range resp.Items {
		a := it.Album
		if a.ID == "" || strings.TrimSpace(a.Name) == "" {
			continue
		}
		out = append(out, CollectionItem{
			BrowseID: "sp_alb:" + a.ID,
			Title:    sanitizeField(a.Name),
			Subtitle: joinSpotifyArtists(a.Artists),
			ThumbURL: pickSpotifyImage(a.Images),
		})
	}
	return out, nil
}

func parseSpotifyArtistsJSON(raw []byte) ([]CollectionItem, error) {
	var resp struct {
		Artists struct {
			Items []spArtist `json:"items"`
		} `json:"artists"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	out := make([]CollectionItem, 0, len(resp.Artists.Items))
	for _, a := range resp.Artists.Items {
		if a.ID == "" || strings.TrimSpace(a.Name) == "" {
			continue
		}
		out = append(out, CollectionItem{
			BrowseID: "sp_art:" + a.ID,
			Title:    sanitizeField(a.Name),
			Subtitle: "Artis",
			ThumbURL: pickSpotifyImage(a.Images),
		})
	}
	return out, nil
}

func parseSpotifySavedTracksJSON(raw []byte) ([]Track, error) {
	var resp struct {
		Items []struct {
			Track *spTrack `json:"track"`
			Item  *spTrack `json:"item"`
		} `json:"items"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	seen := make(map[string]bool)
	out := make([]Track, 0, len(resp.Items))
	for _, it := range resp.Items {
		tr := it.Track
		if tr == nil {
			tr = it.Item
		}
		if tr == nil {
			continue
		}
		if t, ok := spTrackToBitDisc(*tr, ""); ok && !seen[t.ID] {
			seen[t.ID] = true
			out = append(out, t)
		}
	}
	return out, nil
}

func parseSpotifyTrackListJSON(raw []byte) ([]Track, error) {
	var resp struct {
		Items []spTrack `json:"items"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	out := make([]Track, 0, len(resp.Items))
	for _, st := range resp.Items {
		if t, ok := spTrackToBitDisc(st, ""); ok {
			out = append(out, t)
		}
	}
	return out, nil
}

func parseSpotifyAlbumDetailJSON(raw []byte) ([]Track, error) {
	var alb struct {
		Images []spImage `json:"images"`
		Tracks struct {
			Items []spTrack `json:"items"`
		} `json:"tracks"`
	}
	if err := json.Unmarshal(raw, &alb); err != nil {
		return nil, err
	}
	thumb := pickSpotifyImage(alb.Images)
	out := make([]Track, 0, len(alb.Tracks.Items))
	for _, st := range alb.Tracks.Items {
		if t, ok := spTrackToBitDisc(st, thumb); ok {
			out = append(out, t)
		}
	}
	return out, nil
}

func parseSpotifyArtistTopJSON(raw []byte) ([]Track, error) {
	var resp struct {
		Tracks []spTrack `json:"tracks"`
	}
	if err := json.Unmarshal(raw, &resp); err != nil {
		return nil, err
	}
	out := make([]Track, 0, len(resp.Tracks))
	for _, st := range resp.Tracks {
		if t, ok := spTrackToBitDisc(st, ""); ok {
			out = append(out, t)
		}
	}
	return out, nil
}

// matchSpotifyToYouTubeTrack finds the best matching YouTube Music track (ID + cover URL)
// for a Spotify track using title + artist search and closest duration match.
func matchSpotifyToYouTubeTrack(client *http.Client, sp Track) (Track, error) {
	query := strings.TrimSpace(sp.Title + " " + sp.Artist)
	if query == "" {
		return Track{}, errors.New("empty spotify metadata")
	}
	cands, err := searchInnertube(client, query)
	if err != nil || len(cands) == 0 {
		if err != nil {
			return Track{}, err
		}
		return Track{}, errors.New("lagu tidak ditemukan di YT Music")
	}
	best := cands[0]
	if sp.DurationSec <= 0 {
		return best, nil
	}
	bestDiff := 1 << 30
	limit := len(cands)
	if limit > 8 {
		limit = 8
	}
	for i := 0; i < limit; i++ {
		c := cands[i]
		if c.DurationSec <= 0 {
			continue
		}
		diff := c.DurationSec - sp.DurationSec
		if diff < 0 {
			diff = -diff
		}
		if diff < bestDiff {
			bestDiff = diff
			best = c
		}
	}
	return best, nil
}

// matchSpotifyToYouTube returns only the matched YouTube Music video ID for a Spotify track.
func matchSpotifyToYouTube(client *http.Client, sp Track) (string, error) {
	t, err := matchSpotifyToYouTubeTrack(client, sp)
	if err != nil {
		return "", err
	}
	return t.ID, nil
}
