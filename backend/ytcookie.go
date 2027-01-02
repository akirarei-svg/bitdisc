package main

import (
	"bytes"
	"crypto/sha1"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

const ytmOrigin = "https://music.youtube.com"

type YTCookie struct {
	Raw       string
	SAPISID   string
	Path      string
	Valid     bool
	Detail    string
}

type CollectionItem struct {
	BrowseID string
	Title    string
	Subtitle string
	ThumbURL string
}

var (
	serverTimeMu     sync.Mutex
	serverTimeOffset time.Duration
	serverTimeSynced bool
)

func ensureServerTimeOffset(client *http.Client) {
	serverTimeMu.Lock()
	synced := serverTimeSynced
	serverTimeMu.Unlock()
	if synced {
		return
	}
	req, err := http.NewRequest(http.MethodHead, ytmOrigin+"/", nil)
	if err != nil {
		return
	}
	req.Header.Set("User-Agent", ytWebUA)
	resp, err := client.Do(req)
	if err != nil {
		return
	}
	defer resp.Body.Close()
	if dateHdr := resp.Header.Get("Date"); dateHdr != "" {
		if serverNow, perr := http.ParseTime(dateHdr); perr == nil {
			serverTimeMu.Lock()
			serverTimeOffset = time.Until(serverNow)
			serverTimeSynced = true
			serverTimeMu.Unlock()
		}
	}
}

func currentYTMUnixTime(client *http.Client) int64 {
	now := time.Now().Unix()
	if now >= 1700000000 {
		return now
	}
	ensureServerTimeOffset(client)
	serverTimeMu.Lock()
	off := serverTimeOffset
	serverTimeMu.Unlock()
	return time.Now().Add(off).Unix()
}

func cookieSearchPaths(appDir string) []string {
	paths := []string{
		"/tmp/sdcard/yt_cookie.txt",
		"/tmp/sdcard/bitdisc_profile/yt_cookie.txt",
		"/tmp/sdcard/cookies.txt",
		"/tmp/sdcard/bitdisc_profile/cookies.txt",
	}
	if appDir != "" {
		paths = append(paths,
			filepath.Join(appDir, "yt_cookie.txt"),
			filepath.Join(appDir, "cookies.txt"),
		)
	}
	return paths
}

// parseCookieContent accepts either a raw "Cookie: ..." header string or Netscape cookies.txt format.
func parseCookieContent(content string) (rawHeader string, sapisid string) {
	content = strings.TrimSpace(content)
	if content == "" {
		return "", ""
	}
	kv := make(map[string]string)
	var ordered []string
	setPair := func(k, v string) {
		k = strings.TrimSpace(k)
		v = strings.TrimSpace(v)
		if k == "" || v == "" {
			return
		}
		if _, exists := kv[k]; !exists {
			ordered = append(ordered, k)
		}
		kv[k] = v
	}

	lines := strings.Split(strings.ReplaceAll(content, "\r\n", "\n"), "\n")
	isNetscape := false
	for _, line := range lines {
		t := strings.TrimSpace(line)
		if len(t) >= 10 && strings.EqualFold(t[:10], "#HttpOnly_") {
			t = strings.TrimSpace(t[10:])
		}
		if t == "" || strings.HasPrefix(t, "#") {
			continue
		}
		fields := strings.Split(t, "\t")
		if len(fields) >= 7 {
			isNetscape = true
			dom := strings.ToLower(strings.TrimSpace(fields[0]))
			if strings.Contains(dom, "youtube.com") || strings.Contains(dom, "google.com") {
				setPair(fields[5], fields[6])
			}
		}
	}

	if !isNetscape {
		joined := strings.Join(lines, "; ")
		if idx := strings.Index(strings.ToLower(joined), "cookie:"); idx == 0 {
			joined = strings.TrimSpace(joined[7:])
		}
		for _, part := range strings.Split(joined, ";") {
			eq := strings.IndexByte(part, '=')
			if eq <= 0 {
				continue
			}
			setPair(part[:eq], part[eq+1:])
		}
	}

	if len(ordered) == 0 {
		return "", ""
	}
	var b strings.Builder
	for i, k := range ordered {
		if i > 0 {
			b.WriteString("; ")
		}
		b.WriteString(k)
		b.WriteByte('=')
		b.WriteString(kv[k])
	}
	sapi := kv["SAPISID"]
	if sapi == "" {
		sapi = kv["__Secure-3PAPISID"]
	}
	if sapi == "" {
		sapi = kv["__Secure-1PAPISID"]
	}
	return b.String(), sapi
}

func loadYTCookie(appDir string) YTCookie {
	for _, p := range cookieSearchPaths(appDir) {
		rawBytes, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		hdr, sapi := parseCookieContent(string(rawBytes))
		if hdr == "" {
			return YTCookie{Path: p, Valid: false, Detail: "Cookie kosong: " + filepath.Base(p)}
		}
		if sapi == "" {
			return YTCookie{Raw: hdr, Path: p, Valid: false, Detail: "SAPISID tidak ada di " + filepath.Base(p)}
		}
		return YTCookie{
			Raw:     hdr,
			SAPISID: sapi,
			Path:    p,
			Valid:   true,
			Detail:  "Aktif (" + filepath.Base(p) + ")",
		}
	}
	return YTCookie{
		Valid:  false,
		Detail: "Taruh yt_cookie.txt di kartu TF",
	}
}

func computeSAPISIDHash(ts int64, sapisid, origin string) string {
	h := sha1.Sum([]byte(fmt.Sprintf("%d %s %s", ts, sapisid, origin)))
	return fmt.Sprintf("SAPISIDHASH %d_%s", ts, hex.EncodeToString(h[:]))
}

func postYTMusicAuth(client *http.Client, cookie YTCookie, endpoint string, payload map[string]any) ([]byte, error) {
	if !cookie.Valid {
		return nil, errors.New("yt_cookie.txt belum ada / tidak valid")
	}
	if payload == nil {
		payload = map[string]any{}
	}
	payload["context"] = map[string]any{
		"client": map[string]any{
			"clientName":    "WEB_REMIX",
			"clientVersion": "1.20250101.01.00",
			"hl":            "id",
			"gl":            "ID",
		},
	}
	bodyBytes, err := json.Marshal(payload)
	if err != nil {
		return nil, err
	}
	req, err := http.NewRequest(http.MethodPost, ytmOrigin+"/youtubei/v1/"+endpoint+"?prettyPrint=false", bytes.NewReader(bodyBytes))
	if err != nil {
		return nil, err
	}
	ts := currentYTMUnixTime(client)
	req.Header.Set("User-Agent", ytWebUA)
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Origin", ytmOrigin)
	req.Header.Set("Referer", ytmOrigin+"/")
	req.Header.Set("X-Origin", ytmOrigin)
	req.Header.Set("X-Goog-AuthUser", "0")
	req.Header.Set("X-YouTube-Client-Name", "67")
	req.Header.Set("X-YouTube-Client-Version", "1.20250101.01.00")
	req.Header.Set("Cookie", cookie.Raw)
	req.Header.Set("Authorization", computeSAPISIDHash(ts, cookie.SAPISID, ytmOrigin))

	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 8<<20))
	if err != nil {
		return nil, err
	}
	if resp.StatusCode == http.StatusUnauthorized || resp.StatusCode == http.StatusForbidden {
		return nil, fmt.Errorf("cookie kadaluarsa / ditolak (HTTP %d)", resp.StatusCode)
	}
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("YT Music HTTP %d", resp.StatusCode)
	}
	if isYTMusicLoggedOut(raw) {
		logEvent("COOKIE logged_in=0 endpoint=%s", endpoint)
		return nil, errors.New("Cookie kadaluarsa / logout — perbarui yt_cookie.txt")
	}
	return raw, nil
}

func isYTMusicLoggedOut(raw []byte) bool {
	var root struct {
		ResponseContext struct {
			ServiceTrackingParams []struct {
				Service string `json:"service"`
				Params  []struct {
					Key   string `json:"key"`
					Value string `json:"value"`
				} `json:"params"`
			} `json:"serviceTrackingParams"`
		} `json:"responseContext"`
	}
	if err := json.Unmarshal(raw, &root); err != nil {
		return false
	}
	for _, st := range root.ResponseContext.ServiceTrackingParams {
		if st.Service != "GFEEDBACK" {
			continue
		}
		for _, p := range st.Params {
			if p.Key == "logged_in" {
				return p.Value == "0"
			}
		}
	}
	return false
}

func extractBestThumbURL(m map[string]any) string {
	var best string
	var walk func(n any)
	walk = func(n any) {
		switch v := n.(type) {
		case map[string]any:
			if thumbs, ok := v["thumbnails"].([]any); ok && len(thumbs) > 0 {
				if last, ok := thumbs[len(thumbs)-1].(map[string]any); ok {
					if u, _ := last["url"].(string); u != "" {
						best = u
						return
					}
				}
			}
			for _, child := range v {
				if best != "" {
					return
				}
				walk(child)
			}
		case []any:
			for _, child := range v {
				if best != "" {
					return
				}
				walk(child)
			}
		}
	}
	walk(m)
	if best != "" && strings.HasPrefix(best, "//") {
		best = "https:" + best
	}
	// Upgrade tiny lh3.googleusercontent.com square thumbs (w60-h60 -> w360-h360) for sharp full-bleed art
	if strings.Contains(best, "googleusercontent.com") {
		if idx := strings.Index(best, "=w"); idx > 0 {
			best = best[:idx] + "=w360-h360-l90-rj"
		}
	}
	return best
}

func joinRunsText(node any) string {
	m, ok := node.(map[string]any)
	if !ok {
		return ""
	}
	runs, ok := m["runs"].([]any)
	if !ok {
		return ""
	}
	var b strings.Builder
	for _, r := range runs {
		if rm, ok := r.(map[string]any); ok {
			if t, ok := rm["text"].(string); ok {
				b.WriteString(t)
			}
		}
	}
	return strings.TrimSpace(b.String())
}

func extractWatchVideoID(m map[string]any) string {
	if pd, ok := m["playlistItemData"].(map[string]any); ok {
		if vid, _ := pd["videoId"].(string); validVideoID.MatchString(vid) {
			return vid
		}
	}
	// Check explicit item navigationEndpoint / title link before walking nested maps.
	for _, cand := range []any{m["navigationEndpoint"], m["title"]} {
		if cm, ok := cand.(map[string]any); ok {
			if we, ok := cm["watchEndpoint"].(map[string]any); ok {
				if vid, _ := we["videoId"].(string); validVideoID.MatchString(vid) {
					return vid
				}
			}
			if runs, ok := cm["runs"].([]any); ok && len(runs) > 0 {
				if r0, ok := runs[0].(map[string]any); ok {
					if ne, ok := r0["navigationEndpoint"].(map[string]any); ok {
						if we, ok := ne["watchEndpoint"].(map[string]any); ok {
							if vid, _ := we["videoId"].(string); validVideoID.MatchString(vid) {
								return vid
							}
						}
					}
				}
			}
		}
	}
	var found string
	var walk func(n any)
	walk = func(n any) {
		if found != "" {
			return
		}
		switch v := n.(type) {
		case map[string]any:
			if we, ok := v["watchEndpoint"].(map[string]any); ok {
				if vid, _ := we["videoId"].(string); validVideoID.MatchString(vid) {
					found = vid
					return
				}
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(m)
	return found
}

func extractBrowseEndpointID(m map[string]any) string {
	for _, cand := range []any{m["navigationEndpoint"], m["title"]} {
		if cm, ok := cand.(map[string]any); ok {
			if be, ok := cm["browseEndpoint"].(map[string]any); ok {
				if bid, _ := be["browseId"].(string); bid != "" {
					return bid
				}
			}
			if runs, ok := cm["runs"].([]any); ok && len(runs) > 0 {
				if r0, ok := runs[0].(map[string]any); ok {
					if ne, ok := r0["navigationEndpoint"].(map[string]any); ok {
						if be, ok := ne["browseEndpoint"].(map[string]any); ok {
							if bid, _ := be["browseId"].(string); bid != "" {
								return bid
							}
						}
					}
				}
			}
		}
	}
	var found string
	var walk func(n any)
	walk = func(n any) {
		if found != "" {
			return
		}
		switch v := n.(type) {
		case map[string]any:
			if be, ok := v["browseEndpoint"].(map[string]any); ok {
				if bid, _ := be["browseId"].(string); bid != "" {
					found = bid
					return
				}
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(m)
	return found
}

func parseYTMusicBrowseTracksPage(raw []byte, seen map[string]bool, maxItems int, out *[]Track) (int, string, error) {
	var root any
	if err := json.Unmarshal(raw, &root); err != nil {
		return 0, "", err
	}
	if maxItems <= 0 {
		maxItems = 600
	}
	before := len(*out)

	var walk func(node any)
	walk = func(node any) {
		if len(*out) >= maxItems {
			return
		}
		switch v := node.(type) {
		case map[string]any:
			if r, ok := v["musicResponsiveListItemRenderer"].(map[string]any); ok {
				vid := extractWatchVideoID(r)
				if vid != "" && !seen[vid] {
					title, artist, dur := parseResponsiveListItem(r)
					if title != "" {
						seen[vid] = true
						*out = append(*out, Track{
							ID:          vid,
							Title:       title,
							Artist:      artist,
							DurationSec: dur,
							ThumbURL:    extractBestThumbURL(r),
						})
					}
				}
				return
			}
			if r, ok := v["musicTwoRowItemRenderer"].(map[string]any); ok {
				vid := extractWatchVideoID(r)
				if vid != "" && !seen[vid] {
					title := sanitizeField(joinRunsText(r["title"]))
					artist, dur := parseInnertubeMeta(joinRunsText(r["subtitle"]))
					if title != "" {
						seen[vid] = true
						*out = append(*out, Track{
							ID:          vid,
							Title:       title,
							Artist:      artist,
							DurationSec: dur,
							ThumbURL:    extractBestThumbURL(r),
						})
					}
				}
				return
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(root)
	return len(*out) - before, extractBrowseContinuation(root), nil
}

func extractBrowseContinuation(root any) string {
	var tok string
	var walk func(node any)
	walk = func(node any) {
		if tok != "" {
			return
		}
		switch v := node.(type) {
		case map[string]any:
			if ncd, ok := v["nextContinuationData"].(map[string]any); ok {
				if t, _ := ncd["continuation"].(string); t != "" {
					tok = t
					return
				}
			}
			if cir, ok := v["continuationItemRenderer"].(map[string]any); ok {
				if ep, ok := cir["continuationEndpoint"].(map[string]any); ok {
					if cc, ok := ep["continuationCommand"].(map[string]any); ok {
						if t, _ := cc["token"].(string); t != "" {
							tok = t
							return
						}
					}
				}
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(root)
	return tok
}

func parseYTMusicBrowseTracks(raw []byte, maxItems int) ([]Track, error) {
	seen := make(map[string]bool)
	var out []Track
	_, _, err := parseYTMusicBrowseTracksPage(raw, seen, maxItems, &out)
	return out, err
}

func parseResponsiveListItem(r map[string]any) (title, artist string, dur int) {
	if cols, ok := r["flexColumns"].([]any); ok {
		for idx, c := range cols {
			cm, ok := c.(map[string]any)
			if !ok {
				continue
			}
			inner, ok := cm["musicResponsiveListItemFlexColumnRenderer"].(map[string]any)
			if !ok {
				continue
			}
			txt := joinRunsText(inner["text"])
			if txt == "" {
				continue
			}
			if idx == 0 {
				title = sanitizeField(txt)
			} else {
				a, d := parseInnertubeMeta(txt)
				if artist == "" && a != "" && a != "YouTube Music" {
					artist = a
				}
				if dur == 0 && d > 0 {
					dur = d
				}
			}
		}
	}
	if dur == 0 {
		if fcols, ok := r["fixedColumns"].([]any); ok {
			for _, c := range fcols {
				cm, ok := c.(map[string]any)
				if !ok {
					continue
				}
				inner, ok := cm["musicResponsiveListItemFixedColumnRenderer"].(map[string]any)
				if !ok {
					continue
				}
				if d := parseDurationText(joinRunsText(inner["text"])); d > 0 {
					dur = d
					break
				}
			}
		}
	}
	if artist == "" {
		artist = "YouTube Music"
	}
	return title, artist, dur
}

func parseYTMusicBrowseCollections(raw []byte, kind string, maxItems int) ([]CollectionItem, error) {
	var root any
	if err := json.Unmarshal(raw, &root); err != nil {
		return nil, err
	}
	if maxItems <= 0 {
		maxItems = 60
	}
	seen := make(map[string]bool)
	var out []CollectionItem

	acceptBrowseID := func(bid string) bool {
		if bid == "" || seen[bid] {
			return false
		}
		// Skip YT Music "New playlist" / generic hub links (keep privately owned album/artist detail IDs)
		if strings.HasPrefix(bid, "FEmusic_") &&
			bid != "FEmusic_liked_videos" &&
			!strings.HasPrefix(bid, "FEmusic_library_privately_owned_release_detail") &&
			!strings.HasPrefix(bid, "FEmusic_library_privately_owned_artist_detail") {
			return false
		}
		switch kind {
		case "playlists":
			return strings.HasPrefix(bid, "VL") || strings.HasPrefix(bid, "PL") || bid == "FEmusic_liked_videos"
		case "albums":
			return strings.HasPrefix(bid, "MPREb_") ||
				strings.HasPrefix(bid, "VLMPREb_") ||
				strings.HasPrefix(bid, "OLAK") ||
				strings.HasPrefix(bid, "VLOLAK") ||
				strings.HasPrefix(bid, "FEmusic_library_privately_owned_release_detail")
		case "artists":
			return strings.HasPrefix(bid, "UC") || strings.HasPrefix(bid, "MPLAUC") || strings.HasPrefix(bid, "FEmusic_library_privately_owned_artist_detail")
		default:
			return true
		}
	}

	var walk func(node any)
	walk = func(node any) {
		if len(out) >= maxItems {
			return
		}
		switch v := node.(type) {
		case map[string]any:
			if r, ok := v["musicTwoRowItemRenderer"].(map[string]any); ok {
				bid := extractBrowseEndpointID(r)
				if acceptBrowseID(bid) {
					title := sanitizeField(joinRunsText(r["title"]))
					sub := sanitizeField(joinRunsText(r["subtitle"]))
					if title != "" {
						seen[bid] = true
						out = append(out, CollectionItem{
							BrowseID: bid,
							Title:    title,
							Subtitle: sub,
							ThumbURL: extractBestThumbURL(r),
						})
					}
				}
				return
			}
			if r, ok := v["musicResponsiveListItemRenderer"].(map[string]any); ok {
				bid := extractBrowseEndpointID(r)
				if acceptBrowseID(bid) {
					title, sub, _ := parseResponsiveListItem(r)
					if title != "" {
						seen[bid] = true
						out = append(out, CollectionItem{
							BrowseID: bid,
							Title:    title,
							Subtitle: sub,
							ThumbURL: extractBestThumbURL(r),
						})
					}
				}
				return
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(root)
	return out, nil
}

func ytMusicBrowseTracks(client *http.Client, cookie YTCookie, browseID string) ([]Track, error) {
	const maxItems = 600
	const maxPages = 15
	seen := make(map[string]bool)
	usedTok := make(map[string]bool)
	var out []Track
	var nextTok string
	pages := 0
	for page := 1; page <= maxPages && len(out) < maxItems; page++ {
		var payload map[string]any
		if page == 1 {
			payload = map[string]any{"browseId": browseID}
		} else {
			if nextTok == "" || usedTok[nextTok] {
				break
			}
			usedTok[nextTok] = true
			payload = map[string]any{"continuation": nextTok}
		}
		raw, err := postYTMusicAuth(client, cookie, "browse", payload)
		if err != nil {
			if page == 1 {
				return nil, err
			}
			logEvent("BROWSE tracks cont bid=%s page=%d err=%v", browseID, page, err)
			break
		}
		added, tok, perr := parseYTMusicBrowseTracksPage(raw, seen, maxItems, &out)
		if perr != nil {
			if page == 1 {
				return nil, perr
			}
			break
		}
		pages = page
		nextTok = tok
		if tok == "" || (page > 1 && added == 0) {
			break
		}
	}
	logEvent("BROWSE tracks bid=%s pages=%d total=%d more=%v", browseID, pages, len(out), nextTok != "")
	return out, nil
}

func debugSampleBrowseIDs(raw []byte, limit int) string {
	var root any
	if err := json.Unmarshal(raw, &root); err != nil {
		return "unmarshal-err"
	}
	seen := make(map[string]bool)
	var ids []string
	var walk func(node any)
	walk = func(node any) {
		if len(ids) >= limit {
			return
		}
		switch v := node.(type) {
		case map[string]any:
			if be, ok := v["browseEndpoint"].(map[string]any); ok {
				if bid, _ := be["browseId"].(string); bid != "" && !seen[bid] {
					seen[bid] = true
					ids = append(ids, bid)
				}
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(root)
	return strings.Join(ids, ",")
}

func ytMusicBrowseCollections(client *http.Client, cookie YTCookie, kind, browseID string) ([]CollectionItem, error) {
	raw, err := postYTMusicAuth(client, cookie, "browse", map[string]any{
		"browseId": browseID,
	})
	if err != nil {
		return nil, err
	}
	items, err := parseYTMusicBrowseCollections(raw, kind, 60)
	if err == nil && len(items) == 0 && kind == "artists" && browseID == "FEmusic_library_corpus_track_artists" {
		if raw2, err2 := postYTMusicAuth(client, cookie, "browse", map[string]any{
			"browseId": "FEmusic_library_corpus_artists",
		}); err2 == nil {
			return parseYTMusicBrowseCollections(raw2, kind, 60)
		}
	}
	if err == nil && len(items) == 0 && kind == "albums" {
		logEvent("BROWSE albums empty bid=%s sample_bids=[%s]", browseID, debugSampleBrowseIDs(raw, 10))
	}
	return items, err
}

func ytMusicSetLike(client *http.Client, cookie YTCookie, videoID string, like bool) error {
	if !validVideoID.MatchString(videoID) {
		return errors.New("invalid video id")
	}
	ep := "like/removelike"
	if like {
		ep = "like/like"
	}
	_, err := postYTMusicAuth(client, cookie, ep, map[string]any{
		"target": map[string]any{"videoId": videoID},
	})
	return err
}

func ytMusicAddToPlaylist(client *http.Client, cookie YTCookie, playlistID, videoID string) error {
	pid := strings.TrimPrefix(strings.TrimSpace(playlistID), "VL")
	if pid == "" || !validVideoID.MatchString(videoID) {
		return errors.New("invalid playlist or video id")
	}
	_, err := postYTMusicAuth(client, cookie, "browse/edit_playlist", map[string]any{
		"playlistId": pid,
		"actions": []map[string]any{
			{"action": "ACTION_ADD_VIDEO", "addedVideoId": videoID},
		},
	})
	return err
}

type TrackMeta struct {
	AlbumName  string
	AlbumID    string
	ArtistName string
	ArtistID   string
}

func parseTrackMetaJSON(raw []byte, videoID string) TrackMeta {
	var root any
	if err := json.Unmarshal(raw, &root); err != nil {
		return TrackMeta{}
	}
	var meta TrackMeta
	inspectRuns := func(node any) {
		m, ok := node.(map[string]any)
		if !ok {
			return
		}
		runs, ok := m["runs"].([]any)
		if !ok {
			return
		}
		for _, r := range runs {
			rm, ok := r.(map[string]any)
			if !ok {
				continue
			}
			txt, _ := rm["text"].(string)
			txt = sanitizeField(txt)
			nav, ok := rm["navigationEndpoint"].(map[string]any)
			if !ok {
				continue
			}
			be, ok := nav["browseEndpoint"].(map[string]any)
			if !ok {
				continue
			}
			bid, _ := be["browseId"].(string)
			bid = sanitizeField(bid)
			if bid == "" {
				continue
			}
			if meta.ArtistID == "" && (strings.HasPrefix(bid, "UC") || strings.HasPrefix(bid, "MPLAUC")) {
				meta.ArtistID = bid
				meta.ArtistName = txt
			} else if meta.AlbumID == "" && (strings.HasPrefix(bid, "MPREb_") || strings.HasPrefix(bid, "OLAK")) {
				meta.AlbumID = bid
				meta.AlbumName = txt
			}
		}
	}
	var walk func(node any)
	walk = func(node any) {
		if meta.ArtistID != "" && meta.AlbumID != "" {
			return
		}
		switch v := node.(type) {
		case map[string]any:
			if pv, ok := v["playlistPanelVideoRenderer"].(map[string]any); ok {
				vid, _ := pv["videoId"].(string)
				if videoID == "" || vid == videoID {
					inspectRuns(pv["longBylineText"])
					if menu, ok := pv["menu"].(map[string]any); ok {
						walk(menu)
					}
				}
				return
			}
			if mi, ok := v["menuNavigationItemRenderer"].(map[string]any); ok {
				if nav, ok := mi["navigationEndpoint"].(map[string]any); ok {
					if be, ok := nav["browseEndpoint"].(map[string]any); ok {
						bid, _ := be["browseId"].(string)
						bid = sanitizeField(bid)
						if meta.AlbumID == "" && (strings.HasPrefix(bid, "MPREb_") || strings.HasPrefix(bid, "OLAK")) {
							meta.AlbumID = bid
						} else if meta.ArtistID == "" && (strings.HasPrefix(bid, "UC") || strings.HasPrefix(bid, "MPLAUC")) {
							meta.ArtistID = bid
						}
					}
				}
				return
			}
			for _, child := range v {
				walk(child)
			}
		case []any:
			for _, elem := range v {
				walk(elem)
			}
		}
	}
	walk(root)
	return meta
}

func ytMusicTrackMeta(client *http.Client, cookie YTCookie, videoID string) (TrackMeta, error) {
	if !validVideoID.MatchString(videoID) {
		return TrackMeta{}, errors.New("invalid video id")
	}
	var raw []byte
	var err error
	if cookie.Valid {
		raw, err = postYTMusicAuth(client, cookie, "next", map[string]any{"videoId": videoID})
	} else {
		payload := map[string]any{
			"context": map[string]any{
				"client": map[string]any{
					"clientName":    "WEB_REMIX",
					"clientVersion": "1.20250101.00.00",
					"hl":            "en",
					"gl":            "US",
				},
			},
			"videoId": videoID,
		}
		body, merr := json.Marshal(payload)
		if merr != nil {
			return TrackMeta{}, merr
		}
		req, rerr := http.NewRequest(http.MethodPost, ytmOrigin+"/youtubei/v1/next?prettyPrint=false", bytes.NewReader(body))
		if rerr != nil {
			return TrackMeta{}, rerr
		}
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("Origin", ytmOrigin)
		req.Header.Set("User-Agent", ytWebUA)
		resp, derr := client.Do(req)
		if derr != nil {
			return TrackMeta{}, derr
		}
		defer resp.Body.Close()
		raw, err = io.ReadAll(io.LimitReader(resp.Body, 2<<20))
	}
	if err != nil {
		return TrackMeta{}, err
	}
	return parseTrackMetaJSON(raw, videoID), nil
}
