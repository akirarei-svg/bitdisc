package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"
)

var (
	spotifyURLPattern = regexp.MustCompile(`(?:https?://open\.spotify\.com/(?:intl-[a-z-]+/)?(playlist|album)/|spotify:(playlist|album):)([A-Za-z0-9]{15,30})`)
	validSpotifyRefID = regexp.MustCompile(`^[A-Za-z0-9]{15,30}$`)
)

type SpotifyPublicRef struct {
	Type string // "playlist" or "album"
	ID   string
}

type cachedEmbedEntity struct {
	Item      CollectionItem `json:"item"`
	Tracks    []Track        `json:"tracks"`
	FetchedAt int64          `json:"fetched_at,omitempty"`
}

const embedCacheTTLSec int64 = 6 * 3600

const (
	defaultEmbedCachePath = "/tmp/sdcard/bitdisc_profile/sp_embed_cache.json"
	defaultThumbCachePath = "/tmp/sdcard/bitdisc_profile/sp_thumb_cache.json"
)

var (
	embedCacheMu     sync.Mutex
	embedCache       = make(map[string]cachedEmbedEntity)
	embedCachePath   = defaultEmbedCachePath
	embedCacheLoaded bool

	spThumbCacheMu     sync.Mutex
	spThumbCache       = make(map[string]string)
	spThumbCachePath   = defaultThumbCachePath
	spThumbCacheLoaded bool
)

func ensureEmbedCacheLoadedLocked() {
	if embedCacheLoaded {
		return
	}
	embedCacheLoaded = true
	raw, err := os.ReadFile(embedCachePath)
	if err != nil {
		return
	}
	var disk map[string]cachedEmbedEntity
	if err := json.Unmarshal(raw, &disk); err != nil {
		return
	}
	for k, v := range disk {
		if len(v.Tracks) > 0 {
			embedCache[k] = v
		}
	}
}

func saveEmbedCacheLocked() {
	raw, err := json.Marshal(embedCache)
	if err != nil {
		return
	}
	_ = writeAtomic(embedCachePath, raw)
}

func spotifyPublicListPaths(appDir string) []string {
	paths := []string{
		"/tmp/sdcard/sp_playlists.txt",
		"/tmp/sdcard/bitdisc_profile/sp_playlists.txt",
	}
	if appDir != "" {
		paths = append(paths, filepath.Join(appDir, "sp_playlists.txt"))
	}
	return paths
}

func parseSpotifyPublicRefs(content string) []SpotifyPublicRef {
	seen := make(map[string]bool)
	var out []SpotifyPublicRef
	for _, line := range strings.Split(strings.ReplaceAll(content, "\r\n", "\n"), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		m := spotifyURLPattern.FindStringSubmatch(line)
		if m == nil {
			continue
		}
		typ := m[1]
		if typ == "" {
			typ = m[2]
		}
		id := m[3]
		key := typ + ":" + id
		if seen[key] {
			continue
		}
		seen[key] = true
		out = append(out, SpotifyPublicRef{Type: typ, ID: id})
	}
	return out
}

func loadSpotifyPublicRefs(appDir string) ([]SpotifyPublicRef, string) {
	for _, p := range spotifyPublicListPaths(appDir) {
		raw, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		refs := parseSpotifyPublicRefs(string(raw))
		if len(refs) > 0 {
			return refs, p
		}
	}
	return nil, ""
}

func parseSpotifyEmbedHTML(html string, ref SpotifyPublicRef) (CollectionItem, []Track, error) {
	const marker = `<script id="__NEXT_DATA__" type="application/json">`
	start := strings.Index(html, marker)
	if start < 0 {
		return CollectionItem{}, nil, errors.New("format embed Spotify tidak ditemukan")
	}
	rest := html[start+len(marker):]
	end := strings.Index(rest, "</script>")
	if end < 0 {
		return CollectionItem{}, nil, errors.New("data embed Spotify terpotong")
	}
	rawJSON := rest[:end]

	var doc struct {
		Props struct {
			PageProps struct {
				State struct {
					Data struct {
						Entity struct {
							Type     string `json:"type"`
							Name     string `json:"name"`
							Title    string `json:"title"`
							Subtitle string `json:"subtitle"`
							CoverArt struct {
								Sources []struct {
									URL string `json:"url"`
								} `json:"sources"`
							} `json:"coverArt"`
							TrackList []struct {
								URI      string `json:"uri"`
								Title    string `json:"title"`
								Subtitle string `json:"subtitle"`
								Duration int    `json:"duration"`
							} `json:"trackList"`
						} `json:"entity"`
					} `json:"data"`
				} `json:"state"`
			} `json:"pageProps"`
		} `json:"props"`
	}
	if err := json.Unmarshal([]byte(rawJSON), &doc); err != nil {
		return CollectionItem{}, nil, err
	}
	ent := doc.Props.PageProps.State.Data.Entity
	name := cleanSpotifyText(ent.Name)
	if name == "" {
		name = cleanSpotifyText(ent.Title)
	}
	if name == "" {
		return CollectionItem{}, nil, errors.New("playlist/album Spotify tidak ditemukan atau privat")
	}
	thumb := ""
	if len(ent.CoverArt.Sources) > 0 {
		thumb = ent.CoverArt.Sources[0].URL
	}

	trackThumb := ""
	if ref.Type == "album" {
		trackThumb = thumb
	}
	tracks := make([]Track, 0, len(ent.TrackList))
	for _, t := range ent.TrackList {
		tid := strings.TrimPrefix(t.URI, "spotify:track:")
		title := cleanSpotifyText(t.Title)
		if tid == "" || tid == t.URI || title == "" {
			continue
		}
		artist := cleanSpotifyText(t.Subtitle)
		if artist == "" {
			artist = cleanSpotifyText(ent.Subtitle)
		}
		if artist == "" {
			artist = "Spotify"
		}
		tracks = append(tracks, Track{
			ID:          "sp:" + tid,
			Title:       title,
			Artist:      artist,
			DurationSec: (t.Duration + 500) / 1000,
			ThumbURL:    trackThumb,
		})
	}

	sub := fmt.Sprintf("%d lagu", len(tracks))
	if ref.Type == "album" {
		if art := cleanSpotifyText(ent.Subtitle); art != "" {
			sub = fmt.Sprintf("%s • %d lagu", art, len(tracks))
		}
	}
	browseID := fmt.Sprintf("sp_pub_%s:%s", ref.Type, ref.ID)
	item := CollectionItem{
		BrowseID: browseID,
		Title:    name,
		Subtitle: sub,
		ThumbURL: thumb,
	}
	return item, tracks, nil
}

func ensureSPThumbCacheLoadedLocked() {
	if spThumbCacheLoaded {
		return
	}
	spThumbCacheLoaded = true
	raw, err := os.ReadFile(spThumbCachePath)
	if err != nil {
		return
	}
	var disk map[string]string
	if err := json.Unmarshal(raw, &disk); err != nil {
		return
	}
	for k, v := range disk {
		if k != "" && v != "" {
			spThumbCache[k] = v
		}
	}
}

func saveSPThumbCacheLocked() {
	raw, err := json.Marshal(spThumbCache)
	if err != nil {
		return
	}
	_ = writeAtomic(spThumbCachePath, raw)
}

func isSpotifyAlbumArtURL(u string) bool {
	return u != "" && strings.Contains(u, "ab67616d") && !strings.Contains(u, "mosaic.scdn.co")
}

// fetchSpotifyTrackThumbURL resolves an individual Spotify track's official album cover
// via Spotify's public oEmbed endpoint (no auth / no Premium required) with persistent disk cache.
func fetchSpotifyTrackThumbURL(client *http.Client, trackID string) (string, error) {
	tid := strings.TrimPrefix(strings.TrimSpace(trackID), "sp:")
	if tid == "" || strings.ContainsAny(tid, "/?#& \t\n\r") {
		return "", errors.New("invalid spotify track id")
	}

	spThumbCacheMu.Lock()
	ensureSPThumbCacheLoadedLocked()
	if cached, ok := spThumbCache[tid]; ok && cached != "" {
		spThumbCacheMu.Unlock()
		return cached, nil
	}
	spThumbCacheMu.Unlock()

	if client == nil {
		return "", errors.New("nil http client")
	}
	oembedURL := "https://open.spotify.com/oembed?url=" + url.QueryEscape("https://open.spotify.com/track/"+tid)
	req, err := http.NewRequest(http.MethodGet, oembedURL, nil)
	if err != nil {
		return "", err
	}
	req.Header.Set("User-Agent", ytWebUA)

	resp, err := client.Do(req)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("spotify oembed HTTP %d", resp.StatusCode)
	}
	var payload struct {
		ThumbnailURL string `json:"thumbnail_url"`
	}
	if err := json.NewDecoder(io.LimitReader(resp.Body, 64<<10)).Decode(&payload); err != nil {
		return "", err
	}
	thumb := strings.TrimSpace(payload.ThumbnailURL)
	if thumb == "" {
		return "", errors.New("empty spotify oembed thumbnail")
	}

	spThumbCacheMu.Lock()
	ensureSPThumbCacheLoadedLocked()
	spThumbCache[tid] = thumb
	saveSPThumbCacheLocked()
	spThumbCacheMu.Unlock()
	return thumb, nil
}

func cleanSpotifyText(s string) string {
	s = strings.ReplaceAll(s, "\u00a0", " ")
	return sanitizeField(s)
}

func fetchSpotifyPublicEntity(client *http.Client, ref SpotifyPublicRef) (CollectionItem, []Track, error) {
	if !validSpotifyRefID.MatchString(ref.ID) || (ref.Type != "playlist" && ref.Type != "album") {
		return CollectionItem{}, nil, errors.New("invalid spotify entity ref")
	}
	key := ref.Type + ":" + ref.ID
	now := time.Now().Unix()
	embedCacheMu.Lock()
	ensureEmbedCacheLoadedLocked()
	if cached, ok := embedCache[key]; ok && len(cached.Tracks) > 0 {
		fresh := client == nil || cached.FetchedAt == 0 || (now-cached.FetchedAt < embedCacheTTLSec)
		if fresh {
			embedCacheMu.Unlock()
			return cached.Item, cached.Tracks, nil
		}
	}
	embedCacheMu.Unlock()

	embedURL := fmt.Sprintf("https://open.spotify.com/embed/%s/%s", ref.Type, ref.ID)
	req, err := http.NewRequest(http.MethodGet, embedURL, nil)
	if err != nil {
		return CollectionItem{}, nil, err
	}
	req.Header.Set("User-Agent", ytWebUA)
	req.Header.Set("Accept-Language", "en-US,en;q=0.9,id;q=0.8")

	resp, err := client.Do(req)
	if err != nil {
		embedCacheMu.Lock()
		if cached, ok := embedCache[key]; ok && len(cached.Tracks) > 0 {
			embedCacheMu.Unlock()
			return cached.Item, cached.Tracks, nil
		}
		embedCacheMu.Unlock()
		return CollectionItem{}, nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return CollectionItem{}, nil, fmt.Errorf("Spotify embed HTTP %d", resp.StatusCode)
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
	if err != nil {
		return CollectionItem{}, nil, err
	}
	item, tracks, err := parseSpotifyEmbedHTML(string(raw), ref)
	if err != nil {
		return CollectionItem{}, nil, err
	}
	embedCacheMu.Lock()
	ensureEmbedCacheLoadedLocked()
	embedCache[key] = cachedEmbedEntity{Item: item, Tracks: tracks, FetchedAt: now}
	saveEmbedCacheLocked()
	embedCacheMu.Unlock()
	return item, tracks, nil
}

func parsePublicBrowseID(bid string) (SpotifyPublicRef, bool) {
	if strings.HasPrefix(bid, "sp_pub_playlist:") {
		id := strings.TrimPrefix(bid, "sp_pub_playlist:")
		if validSpotifyRefID.MatchString(id) {
			return SpotifyPublicRef{Type: "playlist", ID: id}, true
		}
	}
	if strings.HasPrefix(bid, "sp_pub_album:") {
		id := strings.TrimPrefix(bid, "sp_pub_album:")
		if validSpotifyRefID.MatchString(id) {
			return SpotifyPublicRef{Type: "album", ID: id}, true
		}
	}
	return SpotifyPublicRef{}, false
}

func fetchAllSpotifyPublicCollections(appDir string, client *http.Client, wantType string) ([]CollectionItem, error) {
	refs, _ := loadSpotifyPublicRefs(appDir)
	if len(refs) == 0 {
		return nil, errors.New("Taruh sp_playlists.txt berisi link Spotify publik di kartu TF")
	}
	var filtered []SpotifyPublicRef
	for _, ref := range refs {
		if wantType != "" && ref.Type != wantType {
			continue
		}
		filtered = append(filtered, ref)
	}
	if len(filtered) == 0 {
		return nil, nil
	}

	type fetchRes struct {
		item CollectionItem
		err  error
	}
	results := make([]fetchRes, len(filtered))
	workers := 4
	if len(filtered) < workers {
		workers = len(filtered)
	}
	jobs := make(chan int, len(filtered))
	for i := range filtered {
		jobs <- i
	}
	close(jobs)

	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := range jobs {
				ref := filtered[i]
				item, _, err := fetchSpotifyPublicEntity(client, ref)
				if err != nil {
					logEvent("SP_PUB %s:%s err=%v", ref.Type, ref.ID, err)
				}
				results[i] = fetchRes{item: item, err: err}
			}
		}()
	}
	wg.Wait()

	var out []CollectionItem
	var lastErr error
	for _, r := range results {
		if r.err != nil {
			lastErr = r.err
			continue
		}
		out = append(out, r.item)
	}
	if len(out) == 0 && lastErr != nil {
		return nil, lastErr
	}
	return out, nil
}
