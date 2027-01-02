package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

type CacheStore struct {
	mu      sync.Mutex
	dir     string
	tracks  map[string]Track
	ordered []string
}

func newCacheStore(dir string) *CacheStore {
	cs := &CacheStore{
		dir:    dir,
		tracks: make(map[string]Track),
	}
	cs.load()
	return cs
}

func (c *CacheStore) indexPath() string {
	return filepath.Join(c.dir, "index.json")
}

func (c *CacheStore) load() {
	c.mu.Lock()
	defer c.mu.Unlock()
	raw, err := os.ReadFile(c.indexPath())
	if err != nil {
		return
	}
	var list []Track
	if err := json.Unmarshal(raw, &list); err != nil {
		return
	}
	for _, t := range list {
		if t.ID == "" || t.Path == "" {
			continue
		}
		if _, err := os.Stat(t.Path); err == nil {
			c.tracks[t.ID] = t
			c.ordered = append(c.ordered, t.ID)
		}
	}
}

func (c *CacheStore) saveLocked() {
	_ = os.MkdirAll(c.dir, 0755)
	list := make([]Track, 0, len(c.ordered))
	for _, id := range c.ordered {
		if t, ok := c.tracks[id]; ok {
			list = append(list, t)
		}
	}
	if raw, err := json.MarshalIndent(list, "", "  "); err == nil {
		_ = writeAtomic(c.indexPath(), raw)
	}
}

func (c *CacheStore) removeOrderedLocked(id string) {
	dst := c.ordered[:0]
	for _, x := range c.ordered {
		if x != id {
			dst = append(dst, x)
		}
	}
	c.ordered = dst
}

func (c *CacheStore) Get(id string) (Track, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	t, ok := c.tracks[id]
	if !ok {
		return Track{}, false
	}
	if _, err := os.Stat(t.Path + ".downloading"); err == nil {
		return Track{}, false
	}
	if _, err := os.Stat(t.Path); err != nil {
		delete(c.tracks, id)
		c.removeOrderedLocked(id)
		return Track{}, false
	}
	return t, true
}

func (c *CacheStore) Put(t Track) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.removeOrderedLocked(t.ID)
	c.ordered = append([]string{t.ID}, c.ordered...)
	c.tracks[t.ID] = t
	c.saveLocked()
}

func (c *CacheStore) Prune(maxTracks int, keepID string) {
	if maxTracks <= 0 {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if len(c.ordered) <= maxTracks {
		return
	}
	changed := false
	for i := len(c.ordered) - 1; i >= 0 && len(c.ordered) > maxTracks; i-- {
		id := c.ordered[i]
		if id == keepID {
			continue
		}
		if t, ok := c.tracks[id]; ok {
			if _, err := os.Stat(t.Path + ".downloading"); err == nil {
				continue
			}
			_ = os.Remove(t.Path)
			delete(c.tracks, id)
		}
		c.ordered = append(c.ordered[:i], c.ordered[i+1:]...)
		changed = true
	}
	if changed {
		c.saveLocked()
	}
}

func (c *CacheStore) PruneOlderThan(maxAge time.Duration, keepID string) (audioRemoved, coversRemoved int) {
	if maxAge <= 0 {
		return 0, 0
	}
	cutoff := time.Now().Add(-maxAge)
	keepKey := ""
	if keepID != "" {
		keepKey = safeCoverKey(keepID)
	}
	c.mu.Lock()
	keepPath := ""
	if keepID != "" {
		if kt, ok := c.tracks[keepID]; ok {
			keepPath = filepath.Clean(kt.Path)
		}
	}
	changed := false
	newOrdered := c.ordered[:0]
	for _, id := range c.ordered {
		t, ok := c.tracks[id]
		if !ok {
			changed = true
			continue
		}
		if id == keepID {
			newOrdered = append(newOrdered, id)
			continue
		}
		if _, err := os.Stat(t.Path + ".downloading"); err == nil {
			newOrdered = append(newOrdered, id)
			continue
		}
		fi, err := os.Stat(t.Path)
		if err != nil {
			delete(c.tracks, id)
			changed = true
			continue
		}
		if fi.ModTime().Before(cutoff) {
			if os.Remove(t.Path) == nil {
				audioRemoved++
			}
			delete(c.tracks, id)
			changed = true
			continue
		}
		newOrdered = append(newOrdered, id)
	}
	c.ordered = newOrdered
	if changed {
		c.saveLocked()
	}
	c.mu.Unlock()

	if entries, err := os.ReadDir(c.dir); err == nil {
		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			name := e.Name()
			ext := strings.ToLower(filepath.Ext(name))
			if ext != ".m4a" && ext != ".mp3" && ext != ".ogg" && ext != ".flac" {
				continue
			}
			full := filepath.Clean(filepath.Join(c.dir, name))
			if keepPath != "" && full == keepPath {
				continue
			}
			if keepID != "" && strings.HasPrefix(name, spotifySafeFileID(keepID)+".") {
				continue
			}
			if _, err := os.Stat(full + ".downloading"); err == nil {
				continue
			}
			if fi, err := e.Info(); err == nil && fi.ModTime().Before(cutoff) {
				if os.Remove(full) == nil {
					audioRemoved++
				}
			}
		}
	}

	covDir := filepath.Join(c.dir, "covers")
	if entries, err := os.ReadDir(covDir); err == nil {
		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			name := e.Name()
			if strings.HasSuffix(name, ".part") {
				continue
			}
			if keepKey != "" && strings.HasPrefix(name, keepKey+".") {
				continue
			}
			if fi, err := e.Info(); err == nil && fi.ModTime().Before(cutoff) {
				if os.Remove(filepath.Join(covDir, name)) == nil {
					coversRemoved++
				}
			}
		}
	}
	return audioRemoved, coversRemoved
}

func (c *CacheStore) List() []Track {
	c.mu.Lock()
	defer c.mu.Unlock()
	out := make([]Track, 0, len(c.ordered))
	for _, id := range c.ordered {
		if t, ok := c.tracks[id]; ok {
			if _, err := os.Stat(t.Path + ".downloading"); err == nil {
				continue
			}
			if _, err := os.Stat(t.Path); err == nil {
				out = append(out, t)
			}
		}
	}
	return out
}

type emitter struct {
	mu sync.Mutex
	w  *bufio.Writer
}

func (e *emitter) send(fields ...string) {
	e.mu.Lock()
	defer e.mu.Unlock()
	for i, f := range fields {
		if i > 0 {
			_ = e.w.WriteByte('\t')
		}
		_, _ = e.w.WriteString(sanitizeField(f))
	}
	_ = e.w.WriteByte('\n')
	_ = e.w.Flush()
}

var logMu sync.Mutex

func logEvent(format string, args ...any) {
	logMu.Lock()
	defer logMu.Unlock()
	f, err := os.OpenFile("/tmp/sdcard/bitdisc.log", os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0644)
	if err != nil {
		return
	}
	defer f.Close()
	fmt.Fprintf(f, "[%s] %s\n", time.Now().Format("15:04:05"), fmt.Sprintf(format, args...))
}

func getWlanIP() string {
	ifaces, err := net.Interfaces()
	if err != nil {
		return "none"
	}
	for _, iface := range ifaces {
		if iface.Flags&net.FlagUp == 0 || iface.Flags&net.FlagLoopback != 0 {
			continue
		}
		addrs, err := iface.Addrs()
		if err != nil {
			continue
		}
		for _, a := range addrs {
			if ipnet, ok := a.(*net.IPNet); ok && ipnet.IP.To4() != nil {
				return iface.Name + " " + ipnet.IP.String()
			}
		}
	}
	return "offline"
}

func readLastLogLine() string {
	f, err := os.Open("/tmp/sdcard/bitdisc.log")
	if err != nil {
		return "no log"
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil || fi.Size() == 0 {
		return "empty"
	}
	const tailMax int64 = 8192
	start := fi.Size() - tailMax
	if start < 0 {
		start = 0
	}
	buf := make([]byte, fi.Size()-start)
	n, err := f.ReadAt(buf, start)
	if n == 0 {
		return "empty"
	}
	lines := strings.Split(strings.TrimSpace(string(buf[:n])), "\n")
	if len(lines) == 0 {
		return "empty"
	}
	return sanitizeField(lines[len(lines)-1])
}

func cacheStats(dir string) string {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return "0 tracks"
	}
	var count int
	var bytes int64
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		if info, err := e.Info(); err == nil {
			bytes += info.Size()
			ext := strings.ToLower(filepath.Ext(e.Name()))
			if ext == ".m4a" || ext == ".mp3" || ext == ".ogg" || ext == ".flac" {
				count++
			}
		}
	}
	return fmt.Sprintf("%d tracks (%.1f MB)", count, float64(bytes)/(1024*1024))
}

func serveLoop(appDir string) int {
	cfg := loadConfig(appDir)
	cache := newCacheStore(cfg.CacheDir)
	sdLib := newSDLibrary(defaultSDCardRoot, defaultStockDB)
	apiClient := newHTTPClient(appDir, cfg, 45*time.Second)
	dlClient := newHTTPClient(appDir, cfg, 180*time.Second)
	var busyNet atomic.Int32
	var activeTrackID atomic.Value
	activeTrackID.Store("")
	logEvent("serve start appDir=%s proxy=%q dns=%v time=%s", appDir, cfg.ProxyURL, readResolvNameservers(), time.Now().Format(time.RFC3339))

	var metaMu sync.Mutex
	lastResults := make(map[string]Track)
	getMeta := func(id string) Track {
		metaMu.Lock()
		defer metaMu.Unlock()
		if t, ok := lastResults[id]; ok && t.ID != "" {
			return t
		}
		return Track{ID: id, Title: id, Artist: "YouTube Music"}
	}

	out := &emitter{w: bufio.NewWriter(os.Stdout)}
	var cookieMu sync.Mutex
	ytCookie := loadYTCookie(appDir)
	spAuth := newSpotifyAuth(appDir)
	sourcePrefPath := "/tmp/sdcard/bitdisc_profile/source.txt"
	activeSource := "ytm"
	if raw, err := os.ReadFile(sourcePrefPath); err == nil {
		s := strings.TrimSpace(string(raw))
		if s == "spotify" || s == "ytm" {
			activeSource = s
		}
	} else {
		spOK, _ := spAuth.Status()
		if !ytCookie.Valid && spOK {
			activeSource = "spotify"
		}
	}

	getSource := func() string {
		cookieMu.Lock()
		defer cookieMu.Unlock()
		return activeSource
	}
	setSource := func(src string) string {
		if src != "spotify" {
			src = "ytm"
		}
		cookieMu.Lock()
		activeSource = src
		cookieMu.Unlock()
		_ = writeAtomic(sourcePrefPath, []byte(src+"\n"))
		return src
	}
	getCookie := func() YTCookie {
		cookieMu.Lock()
		defer cookieMu.Unlock()
		return ytCookie
	}
	reloadCookie := func() YTCookie {
		c := loadYTCookie(appDir)
		cookieMu.Lock()
		ytCookie = c
		cookieMu.Unlock()
		return c
	}
	var spPremiumBlocked atomic.Bool
	emitAccountStatus := func(c YTCookie) {
		ok := "0"
		if c.Valid {
			ok = "1"
		}
		out.send("COOKIE", ok, c.Detail)
		spOK, spDetail := spAuth.Status()
		pubRefs, pubPath := loadSpotifyPublicRefs(appDir)
		spFlag := "0"
		if spOK {
			spFlag = "1"
			if len(pubRefs) > 0 {
				spDetail = fmt.Sprintf("Aktif + %d link publik", len(pubRefs))
			}
		} else if len(pubRefs) > 0 {
			spFlag = "1"
			spDetail = fmt.Sprintf("Publik: %d link (%s)", len(pubRefs), filepath.Base(pubPath))
		} else {
			spDetail = "Taruh sp_playlists.txt / sp_token.json"
		}
		out.send("SPOTIFY", spFlag, spDetail)
		out.send("SOURCE", getSource())
	}
	emitAccountStatus(ytCookie)

	type spMatch struct {
		ytID     string
		thumbURL string
	}
	var spMatchMu sync.Mutex
	spToYT := make(map[string]spMatch)
	getCachedSPMatch := func(id string) (spMatch, bool) {
		spMatchMu.Lock()
		defer spMatchMu.Unlock()
		m, ok := spToYT[id]
		return m, ok
	}
	resolveVideoIDForTrack := func(id string) (string, string, error) {
		if !isSpotifyTrackID(id) {
			return id, getMeta(id).ThumbURL, nil
		}
		if m, ok := getCachedSPMatch(id); ok {
			return m.ytID, m.thumbURL, nil
		}
		matched, err := matchSpotifyToYouTubeTrack(apiClient, getMeta(id))
		if err != nil {
			return "", "", err
		}
		turl := matched.ThumbURL
		if turl == "" {
			turl = "https://i.ytimg.com/vi/" + matched.ID + "/hqdefault.jpg"
		}
		spMatchMu.Lock()
		spToYT[id] = spMatch{ytID: matched.ID, thumbURL: turl}
		spMatchMu.Unlock()
		if turl != "" {
			metaMu.Lock()
			if cur, ok := lastResults[id]; ok && !isSpotifyAlbumArtURL(cur.ThumbURL) {
				cur.ThumbURL = turl
				lastResults[id] = cur
			}
			metaMu.Unlock()
		}
		return matched.ID, turl, nil
	}
	emitPlayerCover := func(trackID, fallbackThumb string) {
		coverKey := trackID
		turl := fallbackThumb
		if isSpotifyTrackID(trackID) {
			if isSpotifyAlbumArtURL(turl) {
				coverKey = "spart_" + strings.TrimPrefix(trackID, "sp:")
			} else if spURL, serr := fetchSpotifyTrackThumbURL(apiClient, trackID); serr == nil && spURL != "" {
				coverKey = "spart_" + strings.TrimPrefix(trackID, "sp:")
				turl = spURL
			} else if m, ok := getCachedSPMatch(trackID); ok {
				coverKey = m.ytID
				turl = m.thumbURL
			} else if strings.Contains(turl, "mosaic.scdn.co") || turl == "" {
				// Replace playlist cover with the matched song's own album art.
				if ytID, ytThumb, err := resolveVideoIDForTrack(trackID); err == nil && ytID != "" {
					coverKey = ytID
					turl = ytThumb
				}
			}
		}
		if cov, cerr := fetchAndRenderPlayerCover(apiClient, cfg.CacheDir, coverKey, turl); cerr == nil {
			out.send("COVER", trackID, cov.FullPath, cov.DotPath, cov.WashHex, cov.AccentHex)
		} else {
			logEvent("COVER %s err=%v", trackID, cerr)
		}
	}

	var fetchMu sync.Mutex
	var fetchCancel context.CancelFunc
	var prefetchCancel context.CancelFunc
	var prefetchID string
	var prefetchDone chan struct{}
	var prefetchReady chan struct{}
	var prefetchPath string
	var lyricsCancel context.CancelFunc
	var browseCancel context.CancelFunc
	var searchCancel context.CancelFunc
	thumbSem := make(chan struct{}, 2)
	localThumbSem := make(chan struct{}, 1)
	var wg sync.WaitGroup
	cleanerDone := make(chan struct{})
	if !cfg.OfflineCache {
		wg.Add(1)
		go func() {
			defer wg.Done()
			const cleanEvery = 10 * time.Minute
			tk := time.NewTicker(cleanEvery)
			defer tk.Stop()
			for {
				select {
				case <-cleanerDone:
					return
				case <-tk.C:
					keep, _ := activeTrackID.Load().(string)
					a, cv := cache.PruneOlderThan(cleanEvery, keep)
					if a > 0 || cv > 0 {
						logEvent("CACHE auto-clean audio=%d covers=%d keep=%s", a, cv, keep)
					}
				}
			}
		}()
	}

	cancelActiveFetch := func(keepPrefetchID string) (bool, chan struct{}, chan struct{}, string) {
		fetchMu.Lock()
		defer fetchMu.Unlock()
		if fetchCancel != nil {
			fetchCancel()
			fetchCancel = nil
		}
		if prefetchCancel != nil {
			if keepPrefetchID != "" && prefetchID == keepPrefetchID && prefetchDone != nil {
				// Keep the in-flight prefetch of the exact song user just skipped to!
				return true, prefetchDone, prefetchReady, prefetchPath
			}
			prefetchCancel()
			prefetchCancel = nil
			prefetchID = ""
			prefetchDone = nil
			prefetchReady = nil
			prefetchPath = ""
		}
		return false, nil, nil, ""
	}

	in := bufio.NewScanner(os.Stdin)
	in.Buffer(make([]byte, 4096), 65536)

	for in.Scan() {
		parts := strings.Split(in.Text(), "\t")
		if len(parts) == 0 {
			continue
		}
		switch parts[0] {
		case "COOKIE_CHECK":
			c := reloadCookie()
			spPremiumBlocked.Store(false)
			spAuth.Reload(appDir)
			emitAccountStatus(c)

		case "SOURCE":
			if len(parts) < 2 {
				continue
			}
			src := setSource(strings.TrimSpace(parts[1]))
			out.send("SOURCE", src)

		case "BROWSE":
			if len(parts) < 2 {
				continue
			}
			kind := strings.TrimSpace(parts[1])
			browseID := ""
			if len(parts) >= 3 {
				browseID = strings.TrimSpace(parts[2])
			}
			forceSource := ""
			if strings.HasPrefix(kind, "sp_") {
				forceSource = "spotify"
				kind = strings.TrimPrefix(kind, "sp_")
			} else if strings.HasPrefix(kind, "yt_") {
				forceSource = "ytm"
				kind = strings.TrimPrefix(kind, "yt_")
			}
			useSpotify := strings.HasPrefix(browseID, "sp_pl:") ||
				strings.HasPrefix(browseID, "sp_alb:") ||
				strings.HasPrefix(browseID, "sp_art:") ||
				strings.HasPrefix(browseID, "sp_pub_") ||
				forceSource == "spotify" ||
				(forceSource == "" && browseID == "" && getSource() == "spotify")
			if !useSpotify {
				switch kind {
				case "liked":
					browseID = "FEmusic_liked_videos"
				case "playlists":
					browseID = "FEmusic_liked_playlists"
				case "albums":
					browseID = "FEmusic_liked_albums"
				case "artists":
					browseID = "FEmusic_library_corpus_track_artists"
				case "home":
					browseID = "FEmusic_home"
				case "history":
					browseID = "FEmusic_history"
				}
			}
			fetchMu.Lock()
			if browseCancel != nil {
				browseCancel()
			}
			bctx, bcancel := context.WithCancel(context.Background())
			browseCancel = bcancel
			fetchMu.Unlock()

			wg.Add(1)
			go func(ctx context.Context, k, bid string, spMode bool) {
				busyNet.Add(1)
				defer busyNet.Add(-1)
				defer wg.Done()
				if spMode {
					// 1. Public Spotify embed detail (zero auth / zero Premium required)
					if pubRef, isPub := parsePublicBrowseID(bid); isPub {
						if ctx.Err() != nil {
							return
						}
						out.send("BROWSE_CLEAR", k, bid)
						_, tracks, err := fetchSpotifyPublicEntity(apiClient, pubRef)
						if ctx.Err() != nil {
							return
						}
						if err != nil {
							logEvent("SP_PUB detail %s err=%v", bid, err)
							out.send("BROWSE_ERR", k, shortError(err))
							return
						}
						logEvent("SP_PUB detail %s ok count=%d", bid, len(tracks))
						for _, t := range tracks {
							metaMu.Lock()
							lastResults[t.ID] = t
							metaMu.Unlock()
							cached := "0"
							if _, ok := cache.Get(t.ID); ok {
								cached = "1"
							}
							out.send("BROWSE_TRACK", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), cached, t.ThumbURL)
						}
						out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(tracks)))
						go func() {
							_ = ensureVisionOSVisitorData(apiClient)
						}()
						return
					}

					pubRefs, _ := loadSpotifyPublicRefs(appDir)
					spOK, spDetail := spAuth.Status()
					if !spOK {
						spOK, spDetail = spAuth.Reload(appDir)
					}
					emitAccountStatus(getCookie())

					// 2. Public Spotify playlists/albums from sp_playlists.txt (works on Free accounts!)
					if k == "playlists" || k == "albums" {
						wantType := "playlist"
						if k == "albums" {
							wantType = "album"
						}
						hasMatchingPub := false
						for _, r := range pubRefs {
							if r.Type == wantType {
								hasMatchingPub = true
								break
							}
						}
						if hasMatchingPub && (!spOK || spPremiumBlocked.Load()) {
							if ctx.Err() != nil {
								return
							}
							out.send("BROWSE_CLEAR", k, bid)
							items, err := fetchAllSpotifyPublicCollections(appDir, apiClient, wantType)
							if ctx.Err() != nil {
								return
							}
							if err != nil {
								out.send("BROWSE_ERR", k, shortError(err))
								return
							}
							logEvent("SP_PUB %s ok count=%d", k, len(items))
							for _, it := range items {
								out.send("BROWSE_ITEM", it.BrowseID, it.Title, it.Subtitle, it.ThumbURL)
							}
							out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(items)))
							return
						}
					}

					if !spOK {
						if k == "playlists" || k == "albums" {
							out.send("BROWSE_ERR", k, "Taruh sp_playlists.txt (link Spotify publik) di kartu TF")
						} else {
							out.send("BROWSE_ERR", k, spDetail+" (atau isi sp_playlists.txt)")
						}
						return
					}
					if ctx.Err() != nil {
						return
					}
					out.send("BROWSE_CLEAR", k, bid)
					if k == "playlists" || k == "albums" || k == "artists" {
						items, err := spAuth.BrowseCollections(apiClient, k)
						if ctx.Err() != nil {
							return
						}
						if err != nil {
							if strings.Contains(strings.ToLower(err.Error()), "premium") {
								spPremiumBlocked.Store(true)
							}
							// Auto-fallback to public embed list if Spotify Web API returns 403
							if (k == "playlists" || k == "albums") && len(pubRefs) > 0 {
								wantType := "playlist"
								if k == "albums" {
									wantType = "album"
								}
								if pubItems, perr := fetchAllSpotifyPublicCollections(appDir, apiClient, wantType); perr == nil && len(pubItems) > 0 {
									for _, it := range pubItems {
										out.send("BROWSE_ITEM", it.BrowseID, it.Title, it.Subtitle, it.ThumbURL)
									}
									out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(pubItems)))
									return
								}
							}
							logEvent("SP BROWSE %s err=%v", k, err)
							out.send("BROWSE_ERR", k, shortError(err))
							return
						}
						logEvent("SP BROWSE %s ok count=%d", k, len(items))
						for _, it := range items {
							out.send("BROWSE_ITEM", it.BrowseID, it.Title, it.Subtitle, it.ThumbURL)
						}
						out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(items)))
						return
					}
					tracks, err := spAuth.BrowseTracks(apiClient, k, bid)
					if ctx.Err() != nil {
						return
					}
					if err != nil {
						if strings.Contains(strings.ToLower(err.Error()), "premium") {
							spPremiumBlocked.Store(true)
						}
						logEvent("SP BROWSE %s (%s) err=%v", k, bid, err)
						out.send("BROWSE_ERR", k, shortError(err))
						return
					}
					logEvent("SP BROWSE %s (%s) ok count=%d", k, bid, len(tracks))
					for _, t := range tracks {
						metaMu.Lock()
						lastResults[t.ID] = t
						metaMu.Unlock()
						cached := "0"
						if _, ok := cache.Get(t.ID); ok {
							cached = "1"
						}
						out.send("BROWSE_TRACK", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), cached, t.ThumbURL)
					}
					out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(tracks)))
					go func() {
						_ = ensureVisionOSVisitorData(apiClient)
					}()
					return
				}

				c := getCookie()
				if !c.Valid {
					c = reloadCookie()
				}
				emitAccountStatus(c)
				if !c.Valid {
					out.send("BROWSE_ERR", k, c.Detail)
					return
				}
				if ctx.Err() != nil {
					return
				}
				out.send("BROWSE_CLEAR", k, bid)
				if k == "playlists" || k == "albums" || k == "artists" {
					items, err := ytMusicBrowseCollections(apiClient, c, k, bid)
					if ctx.Err() != nil {
						return
					}
					if err != nil {
						logEvent("BROWSE %s (%s) err=%v", k, bid, err)
						out.send("BROWSE_ERR", k, shortError(err))
						return
					}
					logEvent("BROWSE %s ok count=%d", k, len(items))
					for _, it := range items {
						out.send("BROWSE_ITEM", it.BrowseID, it.Title, it.Subtitle, it.ThumbURL)
					}
					out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(items)))
					return
				}
				tracks, err := ytMusicBrowseTracks(apiClient, c, bid)
				if ctx.Err() != nil {
					return
				}
				if err != nil {
					logEvent("BROWSE %s (%s) err=%v", k, bid, err)
					out.send("BROWSE_ERR", k, shortError(err))
					return
				}
				logEvent("BROWSE %s (%s) ok count=%d", k, bid, len(tracks))
				for _, t := range tracks {
					metaMu.Lock()
					lastResults[t.ID] = t
					metaMu.Unlock()
					cached := "0"
					if _, ok := cache.Get(t.ID); ok {
						cached = "1"
					}
					out.send("BROWSE_TRACK", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), cached, t.ThumbURL)
				}
				out.send("BROWSE_DONE", k, fmt.Sprintf("%d", len(tracks)))
				go func() {
					_ = ensureVisionOSVisitorData(apiClient)
				}()
			}(bctx, kind, browseID, useSpotify)

		case "ADD_TO_PL":
			if len(parts) < 3 {
				continue
			}
			pid := strings.TrimSpace(parts[1])
			vid := strings.TrimSpace(parts[2])
			wg.Add(1)
			go func(p, v string) {
				defer wg.Done()
				c := loadYTCookie(appDir)
				if !c.Valid {
					out.send("PL_ERR", "Cookie YT Music tidak valid")
					return
				}
				if err := ytMusicAddToPlaylist(apiClient, c, p, v); err != nil {
					logEvent("ADD_TO_PL pl=%s vid=%s err=%v", p, v, err)
					out.send("PL_ERR", shortError(err))
					return
				}
				logEvent("ADD_TO_PL pl=%s vid=%s ok", p, v)
				out.send("PL_ADDED", p, v)
			}(pid, vid)

		case "TRACK_META":
			if len(parts) < 2 {
				continue
			}
			vid := strings.TrimSpace(parts[1])
			wg.Add(1)
			go func(v string) {
				defer wg.Done()
				c := loadYTCookie(appDir)
				meta, err := ytMusicTrackMeta(apiClient, c, v)
				if err != nil {
					logEvent("TRACK_META %s err=%v", v, err)
					return
				}
				out.send("TRACK_META", v, meta.AlbumName, meta.AlbumID, meta.ArtistName, meta.ArtistID)
			}(vid)

		case "LIKE":
			if len(parts) < 3 {
				continue
			}
			vid := strings.TrimSpace(parts[1])
			wantLike := strings.TrimSpace(parts[2]) == "1"
			wg.Add(1)
			go func(id string, like bool) {
				defer wg.Done()
				var err error
				if isSpotifyTrackID(id) {
					err = spAuth.SetLike(apiClient, id, like)
				} else {
					c := getCookie()
					if !c.Valid {
						c = reloadCookie()
					}
					err = ytMusicSetLike(apiClient, c, id, like)
				}
				if err != nil {
					logEvent("LIKE %s=%v err=%v", id, like, err)
					out.send("LIKE_ERR", id, shortError(err))
					return
				}
				flag := "0"
				if like {
					flag = "1"
				}
				out.send("LIKED", id, flag)
			}(vid, wantLike)

		case "THUMB":
			if len(parts) < 4 {
				continue
			}
			key := strings.TrimSpace(parts[1])
			vid := strings.TrimSpace(parts[2])
			turl := strings.TrimSpace(parts[3])
			needMid := len(parts) >= 5 && strings.TrimSpace(parts[4]) == "1"
			wg.Add(1)
			go func(k, v, u string, mid bool) {
				defer wg.Done()
				if isLocalTrackID(v) {
					select {
					case localThumbSem <- struct{}{}:
					default:
						// Avoid stacking 18 concurrent SD-card reads while user browses folders.
						return
					}
					defer func() { <-localThumbSem }()
					tr, ok := sdLib.GetByID(v)
					if !ok {
						sdLib.EnsureScanned()
						tr, ok = sdLib.GetByID(v)
					}
					if ok {
						if cov, err := renderLocalThumb(cfg.CacheDir, k, tr.Path, mid); err == nil {
							out.send("THUMB", k, cov.ThumbPath, cov.MidPath, cov.WashHex)
						} else {
							logEvent("LOCAL_THUMB miss id=%s path=%s err=%v", v, tr.Path, err)
						}
					}
					return
				}
				thumbSem <- struct{}{}
				defer func() { <-thumbSem }()
				cacheKey := k
				if isSpotifyTrackID(v) {
					tid := strings.TrimPrefix(v, "sp:")
					cacheKey = "spart_" + tid
					if !isSpotifyAlbumArtURL(u) {
						spURL, oerr := fetchSpotifyTrackThumbURL(apiClient, v)
						if oerr != nil {
							logEvent("SP_THUMB %s err=%v", v, oerr)
							// Never cache a playlist mosaic under spart_<tid>.
							return
						}
						u = spURL
						metaMu.Lock()
						if cur, ok := lastResults[v]; ok {
							cur.ThumbURL = spURL
							lastResults[v] = cur
						}
						metaMu.Unlock()
					}
				}
				if cov, err := fetchAndRenderThumb(apiClient, cfg.CacheDir, cacheKey, v, u, mid); err == nil {
					out.send("THUMB", k, cov.ThumbPath, cov.MidPath, cov.WashHex)
				} else {
					logEvent("THUMB key=%s vid=%s err=%v", k, v, err)
					out.send("THUMB_ERR", k)
				}
			}(key, vid, turl, needMid)

		case "SEARCH":
			if len(parts) < 2 || strings.TrimSpace(parts[1]) == "" {
				continue
			}
			query := strings.TrimSpace(parts[1])
			fetchMu.Lock()
			if searchCancel != nil {
				searchCancel()
			}
			sctx, scancel := context.WithCancel(context.Background())
			searchCancel = scancel
			fetchMu.Unlock()
			wg.Add(1)
			go func(ctx context.Context, q string) {
				busyNet.Add(1)
				defer busyNet.Add(-1)
				defer wg.Done()
				if ctx.Err() != nil {
					return
				}
				out.send("SEARCH_CLEAR", "")
				type artistHit struct{ name, bid, thumb string }
				artCh := make(chan artistHit, 1)
				go func() {
					n, b, u := searchInnertubeArtist(apiClient, q)
					artCh <- artistHit{name: n, bid: b, thumb: u}
				}()
				var tracks []Track
				var err error
				if spOK, _ := spAuth.Status(); getSource() == "spotify" && spOK {
					tracks, err = spAuth.SearchTracks(apiClient, q)
				} else {
					tracks, err = searchTracks(appDir, apiClient, cfg, q)
					if err != nil && ctx.Err() == nil && strings.Contains(err.Error(), "deadline exceeded") {
						tracks, err = searchTracks(appDir, apiClient, cfg, q)
					}
				}
				if ctx.Err() != nil {
					return
				}
				if err != nil {
					logEvent("SEARCH %q err=%v", q, err)
					out.send("SEARCH_ERR", shortError(err))
					return
				}
				logEvent("SEARCH %q ok count=%d", q, len(tracks))
				select {
				case ah := <-artCh:
					if ah.name != "" && ah.thumb != "" {
						out.send("SEARCH_ARTIST", ah.name, ah.thumb, ah.bid)
					}
				case <-time.After(800 * time.Millisecond):
				case <-ctx.Done():
					return
				}
				for _, t := range tracks {
					if ctx.Err() != nil {
						return
					}
					metaMu.Lock()
					lastResults[t.ID] = t
					metaMu.Unlock()
					cached := "0"
					if _, ok := cache.Get(t.ID); ok {
						cached = "1"
					}
					out.send("TRACK", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), cached, t.ThumbURL)
				}
				out.send("SEARCH_DONE", fmt.Sprintf("%d", len(tracks)))
				// Pre-warm VISIONOS visitor_id in background so first tap skips an extra RTT
				go func() {
					_ = ensureVisionOSVisitorData(apiClient)
				}()
			}(sctx, query)

		case "FETCH":
			if len(parts) < 2 {
				continue
			}
			id := strings.TrimSpace(parts[1])
			activeTrackID.Store(id)
			genStr := "0"
			if len(parts) >= 3 && strings.TrimSpace(parts[2]) != "" {
				genStr = strings.TrimSpace(parts[2])
			}
			promoted, doneCh, readyCh, actualPath := cancelActiveFetch(id)

			if t, ok := cache.Get(id); ok {
				out.send("PLAY_READY", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), t.Path, genStr)
				out.send("DOWNLOAD_DONE", t.ID, t.Path)
				wg.Add(1)
				go func(vid, turl string) {
					defer wg.Done()
					emitPlayerCover(vid, turl)
				}(id, getMeta(id).ThumbURL)
				continue
			}

			if promoted && doneCh != nil {
				t := getMeta(id)
				ctx, cancel := context.WithCancel(context.Background())
				fetchMu.Lock()
				fetchCancel = cancel
				fetchMu.Unlock()
				wg.Add(1)
				go func(ctx context.Context, vid, turl, g string, ch, rch chan struct{}, initPath string) {
					defer wg.Done()
					select {
					case <-ctx.Done():
						return
					case <-ch:
						if cached, ok := cache.Get(vid); ok {
							out.send("PLAY_READY", cached.ID, cached.Title, cached.Artist, fmt.Sprintf("%d", cached.DurationSec), cached.Path, g)
							out.send("DOWNLOAD_DONE", cached.ID, cached.Path)
							emitPlayerCover(vid, turl)
							return
						}
						out.send("PLAY_ERR", "Prefetch failed")
						return
					case <-rch:
						fetchMu.Lock()
						p := prefetchPath
						fetchMu.Unlock()
						if p == "" {
							p = initPath
						}
						if p != "" {
							out.send("PLAY_READY", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), p, g)
							emitPlayerCover(vid, turl)
							select {
							case <-ctx.Done():
								return
							case <-ch:
								if cached, ok := cache.Get(vid); ok {
									out.send("DOWNLOAD_DONE", cached.ID, cached.Path)
								}
							}
							return
						}
					}
					select {
					case <-ctx.Done():
						return
					case <-ch:
						if cached, ok := cache.Get(vid); ok {
							out.send("PLAY_READY", cached.ID, cached.Title, cached.Artist, fmt.Sprintf("%d", cached.DurationSec), cached.Path, g)
							out.send("DOWNLOAD_DONE", cached.ID, cached.Path)
							emitPlayerCover(vid, turl)
							return
						}
						out.send("PLAY_ERR", "Prefetch failed")
					}
				}(ctx, id, t.ThumbURL, genStr, doneCh, readyCh, actualPath)
				continue
			}

			ctx, cancel := context.WithCancel(context.Background())
			fetchMu.Lock()
			fetchCancel = cancel
			fetchMu.Unlock()

			wg.Add(1)
			go func(vid, turl string) {
				defer wg.Done()
				emitPlayerCover(vid, turl)
			}(id, getMeta(id).ThumbURL)

			wg.Add(1)
			go func(ctx context.Context, trackID, g string) {
				busyNet.Add(1)
				defer busyNet.Add(-1)
				defer wg.Done()
				ytID, _, merr := resolveVideoIDForTrack(trackID)
				if ctx.Err() != nil {
					return
				}
				if merr != nil {
					logEvent("FETCH match %s err=%v", trackID, merr)
					out.send("PLAY_ERR", "Match: "+shortError(merr))
					return
				}
				c := getCookie()
				choice, err := resolveStreamURL(ctx, appDir, apiClient, cfg, ytID, &c)
				if ctx.Err() != nil {
					return
				}
				if err != nil {
					logEvent("FETCH resolve %s (%s) err=%v", trackID, ytID, err)
					out.send("PLAY_ERR", "Stream: "+shortError(err))
					return
				}
				logEvent("FETCH resolved %s (%s) via=%s clen=%d", trackID, ytID, choice.Source, choice.ContentLength)
				dst := filepath.Join(cfg.CacheDir, spotifySafeFileID(trackID)+"."+choice.Ext)
				t := getMeta(trackID)
				t.Path = dst
				started := false
				err = downloadToFileProgressive(ctx, dlClient, choice, dst, func() {
					if ctx.Err() == nil {
						started = true
						out.send("PLAY_READY", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), t.Path, g)
					}
				}, nil)
				if err != nil && !started && ctx.Err() == nil && strings.Contains(err.Error(), "HTTP 403") && cfg.ProxyURL == "" {
					logEvent("FETCH 403 retry %s (%s)", trackID, ytID)
					resetVisionOSVisitorData()
					if fresh, ferr := resolveInnertubeVisionOS(ctx, apiClient, ytID, &c); ferr == nil && ctx.Err() == nil {
						err = downloadToFileProgressive(ctx, dlClient, fresh, dst, func() {
							if ctx.Err() == nil {
								started = true
								out.send("PLAY_READY", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), t.Path, g)
							}
						}, nil)
					}
				}
				if ctx.Err() != nil || errors.Is(err, context.Canceled) {
					return
				}
				if err != nil {
					logEvent("FETCH dl %s err=%v", trackID, err)
					if !started {
						out.send("PLAY_ERR", "DL: "+shortError(err))
					}
					return
				}
				logEvent("FETCH ok %s -> %s", trackID, dst)
				cache.Put(t)
				if cfg.CacheMaxTracks > 0 && !cfg.OfflineCache {
					cache.Prune(cfg.CacheMaxTracks, t.ID)
				}
				out.send("DOWNLOAD_DONE", t.ID, t.Path)
			}(ctx, id, genStr)

		case "PREFETCH":
			if len(parts) < 2 {
				continue
			}
			id := strings.TrimSpace(parts[1])
			if !validVideoID.MatchString(id) && !isSpotifyTrackID(id) {
				continue
			}
			if _, ok := cache.Get(id); ok {
				continue
			}
			fetchMu.Lock()
			if prefetchID == id && prefetchCancel != nil {
				fetchMu.Unlock()
				continue
			}
			if prefetchCancel != nil {
				prefetchCancel()
			}
			pctx, pcancel := context.WithCancel(context.Background())
			doneCh := make(chan struct{})
			readyCh := make(chan struct{})
			prefetchCancel = pcancel
			prefetchID = id
			prefetchDone = doneCh
			prefetchReady = readyCh
			prefetchPath = ""
			fetchMu.Unlock()

			wg.Add(1)
			go func(ctx context.Context, trackID string, done, ready chan struct{}) {
				defer wg.Done()
				var readyOnce sync.Once
				defer func() {
					fetchMu.Lock()
					if prefetchID == trackID {
						prefetchID = ""
						prefetchCancel = nil
						prefetchDone = nil
						prefetchReady = nil
						prefetchPath = ""
					}
					fetchMu.Unlock()
					close(done)
				}()
				ytID, _, merr := resolveVideoIDForTrack(trackID)
				if merr != nil || ctx.Err() != nil {
					return
				}
				c := getCookie()
				choice, err := resolveStreamURL(ctx, appDir, apiClient, cfg, ytID, &c)
				if err != nil || ctx.Err() != nil {
					return
				}
				dst := filepath.Join(cfg.CacheDir, spotifySafeFileID(trackID)+"."+choice.Ext)
				fetchMu.Lock()
				if prefetchID == trackID {
					prefetchPath = dst
				}
				fetchMu.Unlock()
				err = downloadToFileProgressive(ctx, dlClient, choice, dst, func() {
					readyOnce.Do(func() { close(ready) })
				}, nil)
				if err != nil || ctx.Err() != nil {
					return
				}
				t := getMeta(trackID)
				t.Path = dst
				cache.Put(t)
				if cfg.CacheMaxTracks > 0 && !cfg.OfflineCache {
					cache.Prune(cfg.CacheMaxTracks, t.ID)
				}
				out.send("DOWNLOAD_DONE", trackID, dst)
				emitPlayerCover(trackID, t.ThumbURL)
				logEvent("PREFETCH ok %s", trackID)
			}(pctx, id, doneCh, readyCh)

		case "COVER":
			if len(parts) < 2 {
				continue
			}
			id := strings.TrimSpace(parts[1])
			wg.Add(1)
			go func(vid, turl string) {
				defer wg.Done()
				if isLocalTrackID(vid) {
					tr, ok := sdLib.GetByID(vid)
					if !ok {
						sdLib.EnsureScanned()
						tr, ok = sdLib.GetByID(vid)
					}
					if ok {
						if cov, cerr := renderLocalPlayerCover(cfg.CacheDir, vid, tr.Path); cerr == nil {
							out.send("COVER", vid, cov.FullPath, cov.DotPath, cov.WashHex, cov.AccentHex)
						} else {
							logEvent("LOCAL_COVER miss id=%s path=%s err=%v", vid, tr.Path, cerr)
						}
					} else {
						logEvent("LOCAL_COVER unknown id=%s", vid)
					}
					return
				}
				emitPlayerCover(vid, turl)
			}(id, getMeta(id).ThumbURL)

		case "SD_SCAN":
			wg.Add(1)
			go func() {
				defer wg.Done()
				songs, folders, artists, albums, playlists := sdLib.Scan()
				logEvent("SD_SCAN songs=%d folders=%d artists=%d albums=%d playlists=%d", songs, folders, artists, albums, playlists)
				out.send("SD_STATS",
					fmt.Sprintf("%d", songs),
					fmt.Sprintf("%d", folders),
					fmt.Sprintf("%d", artists),
					fmt.Sprintf("%d", albums),
					fmt.Sprintf("%d", playlists))
			}()

		case "SD_BROWSE":
			if len(parts) < 2 {
				continue
			}
			kind := strings.TrimSpace(parts[1])
			key := ""
			if len(parts) >= 3 {
				key = parts[2]
			}
			wg.Add(1)
			go func(k, itemKey string) {
				defer wg.Done()
				sdLib.EnsureScanned()
				s, fo, ar, al, pl := sdLib.Stats()
				out.send("SD_STATS",
					fmt.Sprintf("%d", s),
					fmt.Sprintf("%d", fo),
					fmt.Sprintf("%d", ar),
					fmt.Sprintf("%d", al),
					fmt.Sprintf("%d", pl))
				if k == "stats" {
					return
				}
				out.send("SD_CLEAR", k)
				if k == "folders" || k == "artists" || k == "albums" || k == "playlists" {
					items := sdLib.ListCollections(k)
					for _, it := range items {
						out.send("SD_ITEM", it.Key, it.Title, it.Subtitle, it.SampleID)
					}
					out.send("SD_LIST_DONE", k, fmt.Sprintf("%d", len(items)))
					return
				}
				tracks := sdLib.ListTracks(k, itemKey)
				for _, tr := range tracks {
					out.send("SD_TRACK", tr.ID, tr.Title, tr.Artist, tr.Album, fmt.Sprintf("%d", tr.DurationSec), tr.Path)
				}
				out.send("SD_LIST_DONE", k, fmt.Sprintf("%d", len(tracks)))
			}(kind, key)

		case "CACHE":
			out.send("CACHE_CLEAR", "")
			list := cache.List()
			for _, t := range list {
				out.send("CACHE_ITEM", t.ID, t.Title, t.Artist, fmt.Sprintf("%d", t.DurationSec), t.Path)
			}
			out.send("CACHE_DONE", fmt.Sprintf("%d", len(list)))

		case "LYRICS":
			if len(parts) < 3 {
				continue
			}
			artist, title := parts[1], parts[2]
			durSec := 0
			if len(parts) >= 4 {
				_, _ = fmt.Sscanf(parts[3], "%d", &durSec)
			}
			trackID := ""
			if len(parts) >= 5 {
				trackID = strings.TrimSpace(parts[4])
			}
			fetchMu.Lock()
			if lyricsCancel != nil {
				lyricsCancel()
			}
			lctx, lcancel := context.WithCancel(context.Background())
			lyricsCancel = lcancel
			fetchMu.Unlock()

			wg.Add(1)
			go func(ctx context.Context, a, ti string, dur int, tid string) {
				defer wg.Done()
				if ctx.Err() != nil {
					return
				}
				out.send("LYRIC_CLEAR", tid)
				if isLocalTrackID(tid) {
					tr, ok := sdLib.GetByID(tid)
					if !ok {
						sdLib.EnsureScanned()
						tr, ok = sdLib.GetByID(tid)
					}
					if ok {
						if lines, synced := readLocalLRC(tr.Path); len(lines) > 0 {
							logEvent("LOCAL_LYRICS ok id=%s lines=%d synced=%v", tid, len(lines), synced)
							syncFlag := "0"
							if synced {
								syncFlag = "1"
							}
							for i, l := range lines {
								if i >= 160 || ctx.Err() != nil {
									break
								}
								out.send("LYRIC", fmt.Sprintf("%d", l.TimeMS), l.Text, tid)
							}
							if ctx.Err() == nil {
								out.send("LYRIC_DONE", fmt.Sprintf("%d", len(lines)), syncFlag, tid)
							}
							return
						}
						logEvent("LOCAL_LYRICS miss id=%s path=%s", tid, tr.Path)
					} else {
						logEvent("LOCAL_LYRICS unknown id=%s", tid)
					}
				}
				lines, synced, err := fetchLyrics(apiClient, cfg, a, ti, dur)
				if ctx.Err() != nil {
					return
				}
				if err != nil || len(lines) == 0 {
					out.send("LYRIC_DONE", "0", "0", tid)
					return
				}
				syncFlag := "0"
				if synced {
					syncFlag = "1"
				}
				for i, l := range lines {
					if i >= 160 || ctx.Err() != nil {
						break
					}
					out.send("LYRIC", fmt.Sprintf("%d", l.TimeMS), l.Text, tid)
				}
				if ctx.Err() == nil {
					out.send("LYRIC_DONE", fmt.Sprintf("%d", len(lines)), syncFlag, tid)
				}
			}(lctx, artist, title, durSec, trackID)

		case "DIAG":
			wg.Add(1)
			go func() {
				defer wg.Done()
				ip := getWlanIP()
				dnsList := readResolvNameservers()
				dns := dnsList[0]
				proxyStatus := "Off"
				if cfg.ProxyURL != "" {
					start := time.Now()
					resp, perr := doGet(apiClient, strings.TrimRight(cfg.ProxyURL, "/")+"/health")
					if perr != nil {
						proxyStatus = "ERR " + shortError(perr)
					} else {
						resp.Body.Close()
						proxyStatus = fmt.Sprintf("HTTP %d (%dms)", resp.StatusCode, time.Since(start).Milliseconds())
					}
				}
				ytmStatus := "ERR"
				start := time.Now()
				if tracks, yerr := searchInnertube(apiClient, "lofi"); yerr != nil {
					ytmStatus = shortError(yerr)
				} else {
					ytmStatus = fmt.Sprintf("OK %d (%dms)", len(tracks), time.Since(start).Milliseconds())
				}
				out.send("DIAG_INFO", ip, dns, proxyStatus, ytmStatus, cacheStats(cfg.CacheDir), readLastLogLine())
			}()
		}
	}
	close(cleanerDone)
	fetchMu.Lock()
	if fetchCancel != nil {
		fetchCancel()
	}
	if prefetchCancel != nil {
		prefetchCancel()
	}
	if lyricsCancel != nil {
		lyricsCancel()
	}
	if browseCancel != nil {
		browseCancel()
	}
	if searchCancel != nil {
		searchCancel()
	}
	fetchMu.Unlock()
	wg.Wait()
	return 0
}

func main() {
	exe, _ := os.Executable()
	appDir := filepath.Dir(exe)
	if ca := filepath.Join(appDir, "cacert.pem"); os.Getenv("SSL_CERT_FILE") == "" {
		if _, err := os.Stat(ca); err == nil {
			_ = os.Setenv("SSL_CERT_FILE", ca)
		}
	}

	if len(os.Args) == 3 && (os.Args[1] == "--derive" || os.Args[1] == "--remember" ||
		os.Args[1] == "--recall" || os.Args[1] == "--forget") {
		os.Exit(handleWifiCLI(os.Args[1], os.Args[2]))
	}
	if len(os.Args) == 2 && os.Args[1] == "--serve" {
		os.Exit(serveLoop(appDir))
	}
	fmt.Fprintln(os.Stderr, "Usage: bitdisc-backend --serve | --derive|--remember|--recall|--forget <ssid_hex>")
	os.Exit(2)
}
