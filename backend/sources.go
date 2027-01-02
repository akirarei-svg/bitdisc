package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	ytWebUA      = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
	ytVisionOSUA = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15"
	ytIOSUA      = "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)"
)

type Config struct {
	ProxyURL           string   `json:"proxy_url"`
	PipedInstances     []string `json:"piped_instances"`
	InvidiousInstances []string `json:"invidious_instances"`
	CacheDir           string   `json:"cache_dir"`
	PreferFormat       string   `json:"prefer_format"`
	DefaultVolume      int      `json:"default_volume"`
	InsecureTLS        bool     `json:"insecure_tls"`
	CacheMaxTracks     int      `json:"cache_max_tracks"`
	OfflineCache       bool     `json:"offline_cache"`
}

type Track struct {
	ID          string `json:"id"`
	Title       string `json:"title"`
	Artist      string `json:"artist"`
	DurationSec int    `json:"duration_sec"`
	Path        string `json:"path,omitempty"`
	ThumbURL    string `json:"thumb_url,omitempty"`
}

var validVideoID = regexp.MustCompile(`^[A-Za-z0-9_-]{6,20}$`)

func defaultConfig() Config {
	return Config{
		ProxyURL: "",
		PipedInstances: []string{
			"https://pipedapi.kavin.rocks",
		},
		InvidiousInstances: []string{
			"https://yewtu.be",
		},
		CacheDir:      "/tmp/sdcard/bitdisc_cache",
		PreferFormat:  "m4a",
		DefaultVolume: 65,
	}
}

func loadConfig(appDir string) Config {
	cfg := defaultConfig()
	raw, err := os.ReadFile(filepath.Join(appDir, "config.json"))
	if err != nil {
		return cfg
	}
	_ = json.Unmarshal(raw, &cfg)
	if cfg.CacheDir == "" {
		cfg.CacheDir = "/tmp/sdcard/bitdisc_cache"
	}
	if cfg.PreferFormat == "" {
		cfg.PreferFormat = "m4a"
	}
	return cfg
}

func loadCertPool(appDir string) *x509.CertPool {
	pool := x509.NewCertPool()
	loaded := false
	for _, p := range []string{
		filepath.Join(appDir, "cacert.pem"),
		"/etc/ssl/certs/ca-certificates.crt",
		"/etc/ssl/cert.pem",
	} {
		if pemBytes, err := os.ReadFile(p); err == nil && len(pemBytes) > 0 {
			if pool.AppendCertsFromPEM(pemBytes) {
				loaded = true
				break
			}
		}
	}
	if loaded {
		return pool
	}
	if sysPool, err := x509.SystemCertPool(); err == nil && sysPool != nil {
		return sysPool
	}
	return nil
}

func newHTTPClient(appDir string, cfg Config, timeout time.Duration) *http.Client {
	roots := loadCertPool(appDir)

	tlsCfg := &tls.Config{
		MinVersion:         tls.VersionTLS12,
		InsecureSkipVerify: true, // Verified explicitly in VerifyConnection with clock-loss tolerance
		VerifyConnection: func(cs tls.ConnectionState) error {
			if cfg.InsecureTLS {
				return nil
			}
			if roots == nil {
				logEvent("tls error: no CA cert pool loaded for %s", cs.ServerName)
				return errors.New("missing CA root certificates")
			}
			if len(cs.PeerCertificates) == 0 {
				return errors.New("no peer certificate")
			}
			inter := x509.NewCertPool()
			for _, cert := range cs.PeerCertificates[1:] {
				inter.AddCert(cert)
			}
			opts := x509.VerifyOptions{
				DNSName:       cs.ServerName,
				Roots:         roots,
				Intermediates: inter,
			}
			if _, err := cs.PeerCertificates[0].Verify(opts); err != nil {
				var invErr x509.CertificateInvalidError
				if errors.As(err, &invErr) && invErr.Reason == x509.Expired && time.Now().Unix() < 1700000000 {
					// Embedded DAP without RTC clock: re-verify chain & hostname using cert validity window.
					opts.CurrentTime = cs.PeerCertificates[0].NotBefore.Add(time.Hour)
					_, err = cs.PeerCertificates[0].Verify(opts)
				}
				return err
			}
			return nil
		},
	}

	resolver := newSmartResolver(tlsCfg)
	tr := &http.Transport{
		DialContext:           resolver.DialContext,
		TLSClientConfig:       tlsCfg,
		ResponseHeaderTimeout: 28 * time.Second,
	}
	return &http.Client{
		Transport: tr,
		Timeout:   timeout,
	}
}

func shortError(err error) string {
	if err == nil {
		return ""
	}
	s := err.Error()
	// Strip Go's verbose `Post "https://...": ` or `Get "https://...": ` URL prefix so the real cause fits on 360px screen.
	if idx := strings.Index(s, `": `); idx >= 0 && idx < 160 {
		s = s[idx+3:]
	}
	return sanitizeField(s)
}

func sanitizeField(s string) string {
	s = strings.ReplaceAll(s, "\t", " ")
	s = strings.ReplaceAll(s, "\n", " ")
	s = strings.ReplaceAll(s, "\r", " ")
	return strings.TrimSpace(s)
}

func extractVideoID(rawURL string) string {
	if validVideoID.MatchString(rawURL) {
		return rawURL
	}
	if idx := strings.Index(rawURL, "v="); idx >= 0 {
		id := rawURL[idx+2:]
		if amp := strings.IndexByte(id, '&'); amp >= 0 {
			id = id[:amp]
		}
		if validVideoID.MatchString(id) {
			return id
		}
	}
	return ""
}

func parseDurationText(s string) int {
	parts := strings.Split(strings.TrimSpace(s), ":")
	if len(parts) < 2 || len(parts) > 3 {
		return 0
	}
	total := 0
	for _, p := range parts {
		n, err := strconv.Atoi(strings.TrimSpace(p))
		if err != nil || n < 0 {
			return 0
		}
		total = total*60 + n
	}
	return total
}

func parseInnertubeMeta(meta string) (string, int) {
	segs := strings.Split(meta, "•")
	artist := ""
	dur := 0
	for _, seg := range segs {
		seg = strings.TrimSpace(seg)
		if seg == "" {
			continue
		}
		if d := parseDurationText(seg); d > 0 {
			dur = d
			continue
		}
		if strings.EqualFold(seg, "Song") || strings.EqualFold(seg, "Video") || strings.Contains(seg, "plays") {
			continue
		}
		if artist == "" {
			artist = seg
		}
	}
	if artist == "" {
		artist = "YouTube Music"
	}
	return sanitizeField(artist), dur
}

const searchMaxTracks = 60

func extractContinuationToken(node any) string {
	switch v := node.(type) {
	case map[string]any:
		if nc, ok := v["nextContinuationData"].(map[string]any); ok {
			if tok, ok := nc["continuation"].(string); ok && tok != "" {
				return tok
			}
		}
		if cc, ok := v["continuationCommand"].(map[string]any); ok {
			if tok, ok := cc["token"].(string); ok && tok != "" {
				return tok
			}
		}
		for _, child := range v {
			if tok := extractContinuationToken(child); tok != "" {
				return tok
			}
		}
	case []any:
		for _, elem := range v {
			if tok := extractContinuationToken(elem); tok != "" {
				return tok
			}
		}
	}
	return ""
}

func parseInnertubeSearchPage(raw []byte, seen map[string]bool, limit int) ([]Track, string, error) {
	var root any
	if err := json.Unmarshal(raw, &root); err != nil {
		return nil, "", err
	}
	if seen == nil {
		seen = make(map[string]bool)
	}
	if limit <= 0 {
		limit = searchMaxTracks
	}
	var out []Track

	var walk func(node any)
	walk = func(node any) {
		if len(out) >= limit {
			return
		}
		switch v := node.(type) {
		case []any:
			for _, elem := range v {
				walk(elem)
			}
		case map[string]any:
			if r, ok := v["musicResponsiveListItemRenderer"].(map[string]any); ok {
				if t, ok := extractRendererTrack(r); ok && !seen[t.ID] {
					seen[t.ID] = true
					out = append(out, t)
				}
				return
			}
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(root)
	return out, extractContinuationToken(root), nil
}

func parseInnertubeSearchJSON(raw []byte) ([]Track, error) {
	tracks, _, err := parseInnertubeSearchPage(raw, nil, searchMaxTracks)
	return tracks, err
}

func parseInnertubeTopArtist(raw []byte, query string) (name, browseID, thumbURL string) {
	var root any
	if err := json.Unmarshal(raw, &root); err != nil {
		return "", "", ""
	}
	qLow := strings.ToLower(strings.TrimSpace(query))
	if len(qLow) < 2 {
		return "", "", ""
	}
	var found bool
	var walk func(node any)
	walk = func(node any) {
		if found {
			return
		}
		switch v := node.(type) {
		case []any:
			for _, elem := range v {
				walk(elem)
			}
		case map[string]any:
			if r, ok := v["musicResponsiveListItemRenderer"].(map[string]any); ok {
				cols, ok := r["flexColumns"].([]any)
				if !ok || len(cols) == 0 {
					return
				}
				title, _ := extractRunsText(cols[0])
				if title == "" {
					return
				}
				tLow := strings.ToLower(strings.TrimSpace(title))
				if !strings.Contains(tLow, qLow) && !strings.Contains(qLow, tLow) {
					return
				}
				bid := ""
				if nav, ok := r["navigationEndpoint"].(map[string]any); ok {
					if be, ok := nav["browseEndpoint"].(map[string]any); ok {
						if id, ok := be["browseId"].(string); ok {
							bid = sanitizeField(id)
						}
					}
				}
				turl := extractBestThumbURL(r)
				if turl != "" {
					name = sanitizeField(title)
					browseID = bid
					thumbURL = turl
					found = true
				}
				return
			}
			for _, child := range v {
				walk(child)
			}
		}
	}
	walk(root)
	return name, browseID, thumbURL
}

func searchInnertubeArtist(client *http.Client, query string) (name, browseID, thumbURL string) {
	payload := map[string]any{
		"context": map[string]any{
			"client": map[string]any{
				"clientName":    "WEB_REMIX",
				"clientVersion": "1.20250101.00.00",
				"hl":            "en",
				"gl":            "US",
			},
		},
		"query":  query,
		"params": "EgWKAQIgAWoKEAkQBRAKEAMQBA%3D%3D",
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return "", "", ""
	}
	fast := &http.Client{Transport: client.Transport, Timeout: 4 * time.Second}
	req, err := http.NewRequest(http.MethodPost, "https://music.youtube.com/youtubei/v1/search?prettyPrint=false", bytes.NewReader(body))
	if err != nil {
		return "", "", ""
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Origin", "https://music.youtube.com")
	req.Header.Set("User-Agent", ytWebUA)
	resp, err := fast.Do(req)
	if err != nil {
		return "", "", ""
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", "", ""
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if err != nil {
		return "", "", ""
	}
	return parseInnertubeTopArtist(raw, query)
}

func extractRunsText(col any) (string, string) {
	m, ok := col.(map[string]any)
	if !ok {
		return "", ""
	}
	fc, ok := m["musicResponsiveListItemFlexColumnRenderer"].(map[string]any)
	if !ok {
		return "", ""
	}
	txt, ok := fc["text"].(map[string]any)
	if !ok {
		return "", ""
	}
	runs, ok := txt["runs"].([]any)
	if !ok {
		return "", ""
	}
	var sb strings.Builder
	vid := ""
	for _, r := range runs {
		rm, ok := r.(map[string]any)
		if !ok {
			continue
		}
		if s, ok := rm["text"].(string); ok {
			sb.WriteString(s)
		}
		if vid == "" {
			if nav, ok := rm["navigationEndpoint"].(map[string]any); ok {
				if we, ok := nav["watchEndpoint"].(map[string]any); ok {
					if id, ok := we["videoId"].(string); ok && validVideoID.MatchString(id) {
						vid = id
					}
				}
			}
		}
	}
	return strings.TrimSpace(sb.String()), vid
}

func extractRendererTrack(r map[string]any) (Track, bool) {
	vid := ""
	if pid, ok := r["playlistItemData"].(map[string]any); ok {
		if id, ok := pid["videoId"].(string); ok && validVideoID.MatchString(id) {
			vid = id
		}
	}
	cols, ok := r["flexColumns"].([]any)
	if !ok || len(cols) == 0 {
		return Track{}, false
	}
	title, colVid := extractRunsText(cols[0])
	if vid == "" {
		vid = colVid
	}
	if vid == "" || title == "" {
		return Track{}, false
	}
	meta := ""
	if len(cols) > 1 {
		meta, _ = extractRunsText(cols[1])
	}
	artist, dur := parseInnertubeMeta(meta)
	return Track{
		ID:          vid,
		Title:       sanitizeField(title),
		Artist:      artist,
		DurationSec: dur,
		ThumbURL:    extractBestThumbURL(r),
	}, true
}

var (
	visitorMu           sync.Mutex
	lastVisitorData     string
	visionOSVisitorData string
)

func getLastVisitorData() string {
	visitorMu.Lock()
	defer visitorMu.Unlock()
	return lastVisitorData
}

func setLastVisitorData(vd string) {
	if vd == "" {
		return
	}
	visitorMu.Lock()
	lastVisitorData = vd
	visitorMu.Unlock()
}

func resetVisionOSVisitorData() {
	visitorMu.Lock()
	visionOSVisitorData = ""
	visitorMu.Unlock()
}

func extractVisitorData(raw []byte) string {
	var envelope struct {
		ResponseContext struct {
			VisitorData string `json:"visitorData"`
		} `json:"responseContext"`
	}
	if err := json.Unmarshal(raw, &envelope); err == nil && envelope.ResponseContext.VisitorData != "" {
		return envelope.ResponseContext.VisitorData
	}
	return ""
}

func visionOSClientMap() map[string]any {
	return map[string]any{
		"clientName":    "VISIONOS",
		"clientVersion": "1.02",
		"deviceMake":    "Apple",
		"deviceModel":   "RealityDevice17,1",
		"userAgent":     ytVisionOSUA,
		"osName":        "visionOS",
		"osVersion":     "26.5.23O471",
		"hl":            "en",
		"gl":            "US",
	}
}

func ensureVisionOSVisitorData(client *http.Client) string {
	visitorMu.Lock()
	cached := visionOSVisitorData
	visitorMu.Unlock()
	if cached != "" {
		return cached
	}
	payload := map[string]any{
		"context": map[string]any{
			"client": visionOSClientMap(),
		},
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return ""
	}
	for attempt := 0; attempt < 2; attempt++ {
		req, err := http.NewRequest(http.MethodPost, "https://www.youtube.com/youtubei/v1/visitor_id?prettyPrint=false", bytes.NewReader(body))
		if err != nil {
			return ""
		}
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("User-Agent", ytVisionOSUA)
		req.Header.Set("X-YouTube-Client-Name", "101")
		req.Header.Set("X-YouTube-Client-Version", "1.02")

		resp, err := client.Do(req)
		if err != nil {
			continue
		}
		raw, rerr := io.ReadAll(io.LimitReader(resp.Body, 256<<10))
		status := resp.StatusCode
		resp.Body.Close()
		if status != http.StatusOK || rerr != nil {
			continue
		}
		if vd := extractVisitorData(raw); vd != "" {
			visitorMu.Lock()
			visionOSVisitorData = vd
			visitorMu.Unlock()
			return vd
		}
	}
	return ""
}

func searchInnertube(client *http.Client, query string) ([]Track, error) {
	payload := map[string]any{
		"context": map[string]any{
			"client": map[string]any{
				"clientName":    "WEB_REMIX",
				"clientVersion": "1.20250101.00.00",
				"hl":            "en",
				"gl":            "US",
			},
		},
		"query":  query,
		"params": "EgWKAQIIAWoKEAkQBRAKEAMQBA%3D%3D",
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return nil, err
	}
	req, err := http.NewRequest(http.MethodPost, "https://music.youtube.com/youtubei/v1/search?prettyPrint=false", bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Origin", "https://music.youtube.com")
	req.Header.Set("User-Agent", ytWebUA)

	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("ytm HTTP %d", resp.StatusCode)
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 2<<20))
	if err != nil {
		return nil, err
	}
	if vd := extractVisitorData(raw); vd != "" {
		setLastVisitorData(vd)
	}
	seen := make(map[string]bool)
	tracks, cont, err := parseInnertubeSearchPage(raw, seen, searchMaxTracks)
	if err != nil {
		return nil, err
	}
	if len(tracks) == 0 {
		return nil, errors.New("ytm returned 0 songs")
	}
	fast := &http.Client{Transport: client.Transport, Timeout: 4 * time.Second}
	for page := 1; page < 3 && cont != "" && len(tracks) < searchMaxTracks; page++ {
		p2 := map[string]any{
			"context": map[string]any{
				"client": map[string]any{
					"clientName":    "WEB_REMIX",
					"clientVersion": "1.20250101.00.00",
					"hl":            "en",
					"gl":            "US",
				},
			},
			"continuation": cont,
		}
		b2, merr := json.Marshal(p2)
		if merr != nil {
			break
		}
		qcont := url.QueryEscape(cont)
		u2 := "https://music.youtube.com/youtubei/v1/search?ctoken=" + qcont + "&continuation=" + qcont + "&type=next&prettyPrint=false"
		req2, rerr := http.NewRequest(http.MethodPost, u2, bytes.NewReader(b2))
		if rerr != nil {
			break
		}
		req2.Header.Set("Content-Type", "application/json")
		req2.Header.Set("Origin", "https://music.youtube.com")
		req2.Header.Set("User-Agent", ytWebUA)
		resp2, derr := fast.Do(req2)
		if derr != nil {
			break
		}
		raw2, ierr := io.ReadAll(io.LimitReader(resp2.Body, 2<<20))
		status2 := resp2.StatusCode
		resp2.Body.Close()
		if status2 != http.StatusOK || ierr != nil {
			break
		}
		more, nextCont, perr := parseInnertubeSearchPage(raw2, seen, searchMaxTracks-len(tracks))
		if perr != nil || len(more) == 0 {
			break
		}
		tracks = append(tracks, more...)
		cont = nextCont
	}
	return tracks, nil
}

func doGet(client *http.Client, u string) (*http.Response, error) {
	req, err := http.NewRequest(http.MethodGet, u, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", ytWebUA)
	return client.Do(req)
}

func searchProxy(client *http.Client, baseURL, query string) ([]Track, error) {
	u := fmt.Sprintf("%s/api/search?q=%s", strings.TrimRight(baseURL, "/"), url.QueryEscape(query))
	resp, err := doGet(client, u)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("proxy HTTP %d", resp.StatusCode)
	}
	var payload struct {
		Tracks []Track `json:"tracks"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&payload); err != nil {
		return nil, err
	}
	return payload.Tracks, nil
}

func searchPiped(client *http.Client, baseURL, query string) ([]Track, error) {
	u := fmt.Sprintf("%s/search?q=%s&filter=music_songs", strings.TrimRight(baseURL, "/"), url.QueryEscape(query))
	resp, err := doGet(client, u)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("piped HTTP %d", resp.StatusCode)
	}
	var payload struct {
		Items []struct {
			URL          string `json:"url"`
			Title        string `json:"title"`
			UploaderName string `json:"uploaderName"`
			Duration     int    `json:"duration"`
		} `json:"items"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&payload); err != nil {
		return nil, err
	}
	var out []Track
	for _, it := range payload.Items {
		id := extractVideoID(it.URL)
		if id == "" || it.Title == "" {
			continue
		}
		out = append(out, Track{
			ID:          id,
			Title:       sanitizeField(it.Title),
			Artist:      sanitizeField(it.UploaderName),
			DurationSec: it.Duration,
		})
		if len(out) >= 20 {
			break
		}
	}
	return out, nil
}

func searchInvidious(client *http.Client, baseURL, query string) ([]Track, error) {
	u := fmt.Sprintf("%s/api/v1/search?q=%s&type=video", strings.TrimRight(baseURL, "/"), url.QueryEscape(query))
	resp, err := doGet(client, u)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("invidious HTTP %d", resp.StatusCode)
	}
	var items []struct {
		VideoID       string `json:"videoId"`
		Title         string `json:"title"`
		Author        string `json:"author"`
		LengthSeconds int    `json:"lengthSeconds"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&items); err != nil {
		return nil, err
	}
	var out []Track
	for _, it := range items {
		if !validVideoID.MatchString(it.VideoID) || it.Title == "" {
			continue
		}
		out = append(out, Track{
			ID:          it.VideoID,
			Title:       sanitizeField(it.Title),
			Artist:      sanitizeField(it.Author),
			DurationSec: it.LengthSeconds,
		})
		if len(out) >= 20 {
			break
		}
	}
	return out, nil
}

func searchTracks(appDir string, client *http.Client, cfg Config, query string) ([]Track, error) {
	var lastErr error
	if cfg.ProxyURL != "" {
		tracks, err := searchProxy(client, cfg.ProxyURL, query)
		if err == nil && len(tracks) > 0 {
			return tracks, nil
		}
		lastErr = err
	}

	// Primary direct YouTube Music Innertube search (no public Piped/Invidious needed)
	if tracks, err := searchInnertube(client, query); err == nil && len(tracks) > 0 {
		return tracks, nil
	} else {
		lastErr = err
		if errors.Is(err, errDNSAllFailed) {
			return nil, lastErr
		}
	}

	// Fallback: short timeout sharing existing transport/DNS cache
	fastClient := &http.Client{Transport: client.Transport, Timeout: 6 * time.Second}
	for _, inst := range cfg.PipedInstances {
		if tracks, err := searchPiped(fastClient, inst, query); err == nil && len(tracks) > 0 {
			return tracks, nil
		}
	}
	for _, inst := range cfg.InvidiousInstances {
		if tracks, err := searchInvidious(fastClient, inst, query); err == nil && len(tracks) > 0 {
			return tracks, nil
		}
	}
	if lastErr == nil {
		lastErr = errors.New("no tracks found")
	}
	return nil, lastErr
}

type streamChoice struct {
	URL           string
	Ext           string
	UserAgent     string
	ContentLength int64
	Source        string
}

func resolveInnertubeClient(ctx context.Context, client *http.Client, videoID string, clientObj map[string]any, ua, clientHeaderID, clientVer, visitorData string, cookie *YTCookie) (streamChoice, error) {
	if ctx.Err() != nil {
		return streamChoice{}, ctx.Err()
	}
	if visitorData != "" {
		clientObj["visitorData"] = visitorData
	}
	payload := map[string]any{
		"context": map[string]any{
			"client": clientObj,
		},
		"videoId":        videoID,
		"contentCheckOk": true,
		"racyCheckOk":    true,
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return streamChoice{}, err
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", bytes.NewReader(body))
	if err != nil {
		return streamChoice{}, err
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("User-Agent", ua)
	if clientHeaderID != "" {
		req.Header.Set("X-YouTube-Client-Name", clientHeaderID)
		req.Header.Set("X-YouTube-Client-Version", clientVer)
	}
	if visitorData != "" {
		req.Header.Set("X-Goog-Visitor-Id", visitorData)
	}
	if cookie != nil && cookie.Valid {
		ts := currentYTMUnixTime(client)
		req.Header.Set("Cookie", cookie.Raw)
		req.Header.Set("Origin", "https://www.youtube.com")
		req.Header.Set("X-Origin", "https://www.youtube.com")
		req.Header.Set("X-Goog-AuthUser", "0")
		req.Header.Set("Authorization", computeSAPISIDHash(ts, cookie.SAPISID, "https://www.youtube.com"))
	}

	resp, err := client.Do(req)
	if err != nil {
		return streamChoice{}, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return streamChoice{}, fmt.Errorf("player HTTP %d", resp.StatusCode)
	}

	var parsed struct {
		PlayabilityStatus struct {
			Status string `json:"status"`
			Reason string `json:"reason"`
		} `json:"playabilityStatus"`
		StreamingData struct {
			AdaptiveFormats []struct {
				URL           string `json:"url"`
				MimeType      string `json:"mimeType"`
				Bitrate       int    `json:"bitrate"`
				ContentLength string `json:"contentLength"`
			} `json:"adaptiveFormats"`
		} `json:"streamingData"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&parsed); err != nil {
		return streamChoice{}, err
	}

	var bestM4A, bestAny streamChoice
	bestM4ABR, bestAnyBR := -1, -1
	for _, f := range parsed.StreamingData.AdaptiveFormats {
		if f.URL == "" {
			continue
		}
		mt := strings.ToLower(f.MimeType)
		if !strings.HasPrefix(mt, "audio/") {
			continue
		}
		clen, _ := strconv.ParseInt(f.ContentLength, 10, 64)
		if strings.Contains(mt, "mp4") || strings.Contains(mt, "mp4a") {
			if f.Bitrate > bestM4ABR {
				bestM4ABR = f.Bitrate
				bestM4A = streamChoice{URL: f.URL, Ext: "m4a", UserAgent: ua, ContentLength: clen}
			}
		} else if f.Bitrate > bestAnyBR {
			ext := "ogg"
			if strings.Contains(mt, "webm") {
				ext = "webm"
			} else if strings.Contains(mt, "3gpp") {
				ext = "3gp"
			}
			bestAnyBR = f.Bitrate
			bestAny = streamChoice{URL: f.URL, Ext: ext, UserAgent: ua, ContentLength: clen}
		}
	}
	if bestM4A.URL != "" {
		return bestM4A, nil
	}
	if bestAny.URL != "" {
		return bestAny, nil
	}
	if parsed.PlayabilityStatus.Reason != "" {
		return streamChoice{}, errors.New(parsed.PlayabilityStatus.Reason)
	}
	return streamChoice{}, fmt.Errorf("player status=%s", parsed.PlayabilityStatus.Status)
}

func resolveInnertubeVisionOS(ctx context.Context, client *http.Client, videoID string, cookie *YTCookie) (streamChoice, error) {
	vd := ensureVisionOSVisitorData(client)
	if ctx.Err() != nil {
		return streamChoice{}, ctx.Err()
	}
	choice, err := resolveInnertubeClient(ctx, client, videoID, visionOSClientMap(), ytVisionOSUA, "101", "1.02", vd, nil)
	if err != nil && ctx.Err() == nil && !errors.Is(err, errDNSAllFailed) {
		isBot := strings.Contains(strings.ToLower(err.Error()), "bot")
		if cookie != nil && cookie.Valid && isBot {
			// Authenticated retry only on bot-check (sending Cookie unconditionally triggers HTTP 400 on VISIONOS).
			choice, err = resolveInnertubeClient(ctx, client, videoID, visionOSClientMap(), ytVisionOSUA, "101", "1.02", vd, cookie)
			if err == nil {
				choice.Source = "visionos-auth"
				return choice, nil
			}
		}
		if ctx.Err() == nil {
			resetVisionOSVisitorData()
			vd = ensureVisionOSVisitorData(client)
			var retryCookie *YTCookie
			if isBot {
				retryCookie = cookie
			}
			choice, err = resolveInnertubeClient(ctx, client, videoID, visionOSClientMap(), ytVisionOSUA, "101", "1.02", vd, retryCookie)
		}
	}
	if err == nil {
		choice.Source = "visionos"
	}
	return choice, err
}

func resolveInnertubeIOS(ctx context.Context, client *http.Client, videoID string, cookie *YTCookie) (streamChoice, error) {
	iosMap := map[string]any{
		"clientName":    "IOS",
		"clientVersion": "20.10.4",
		"deviceMake":    "Apple",
		"deviceModel":   "iPhone16,2",
		"osName":        "iPhone",
		"osVersion":     "18.3.2.22D82",
		"hl":            "en",
		"gl":            "US",
	}
	choice, err := resolveInnertubeClient(ctx, client, videoID, iosMap, ytIOSUA, "5", "20.10.4", getLastVisitorData(), nil)
	if err != nil && ctx.Err() == nil && cookie != nil && cookie.Valid && !errors.Is(err, errDNSAllFailed) {
		low := strings.ToLower(err.Error())
		if strings.Contains(low, "bot") || strings.Contains(low, "sign in") || strings.Contains(low, "login") {
			choice, err = resolveInnertubeClient(ctx, client, videoID, iosMap, ytIOSUA, "5", "20.10.4", getLastVisitorData(), cookie)
		}
	}
	if err == nil {
		choice.Source = "ios"
	}
	return choice, err
}

func resolveStreamURL(ctx context.Context, appDir string, client *http.Client, cfg Config, videoID string, cookie *YTCookie) (streamChoice, error) {
	if !validVideoID.MatchString(videoID) {
		return streamChoice{}, errors.New("invalid video id")
	}
	if ctx.Err() != nil {
		return streamChoice{}, ctx.Err()
	}
	if cfg.ProxyURL != "" {
		return streamChoice{
			URL:       fmt.Sprintf("%s/api/stream/%s", strings.TrimRight(cfg.ProxyURL, "/"), url.PathEscape(videoID)),
			Ext:       cfg.PreferFormat,
			UserAgent: ytWebUA,
			Source:    "proxy",
		}, nil
	}

	// Primary direct YouTube Innertube VISIONOS stream (with cookie fallback on bot check)
	var vosErr error
	if choice, err := resolveInnertubeVisionOS(ctx, client, videoID, cookie); err == nil {
		return choice, nil
	} else {
		vosErr = err
		logEvent("resolve %s visionos err=%v", videoID, err)
		if ctx.Err() != nil || errors.Is(err, errDNSAllFailed) {
			return streamChoice{}, err
		}
	}

	// Secondary direct YouTube Innertube iOS fallback
	if choice, err := resolveInnertubeIOS(ctx, client, videoID, cookie); err == nil {
		logEvent("resolve %s fell back to ios (vosErr=%v)", videoID, vosErr)
		return choice, nil
	} else {
		logEvent("resolve %s ios err=%v", videoID, err)
		if ctx.Err() != nil || errors.Is(err, errDNSAllFailed) {
			return streamChoice{}, err
		}
	}

	// Secondary fallback: configured Piped instances sharing transport/DNS cache
	fastClient := &http.Client{Transport: client.Transport, Timeout: 6 * time.Second}
	for _, inst := range cfg.PipedInstances {
		if ctx.Err() != nil {
			return streamChoice{}, ctx.Err()
		}
		u := fmt.Sprintf("%s/streams/%s", strings.TrimRight(inst, "/"), url.PathEscape(videoID))
		resp, err := doGet(fastClient, u)
		if err != nil {
			continue
		}
		var payload struct {
			AudioStreams []struct {
				URL      string `json:"url"`
				MimeType string `json:"mimeType"`
				Bitrate  int    `json:"bitrate"`
			} `json:"audioStreams"`
		}
		decErr := json.NewDecoder(resp.Body).Decode(&payload)
		resp.Body.Close()
		if resp.StatusCode == http.StatusOK && decErr == nil {
			for _, s := range payload.AudioStreams {
				if s.URL != "" && strings.Contains(strings.ToLower(s.MimeType), "mp4") {
					return streamChoice{URL: s.URL, Ext: "m4a", UserAgent: ytWebUA}, nil
				}
			}
		}
	}
	if vosErr != nil {
		return streamChoice{}, vosErr
	}
	return streamChoice{}, errors.New("stream resolve failed")
}

func parseContentRangeTotal(hdr string) int64 {
	slash := strings.LastIndexByte(hdr, '/')
	if slash < 0 || slash+1 >= len(hdr) {
		return 0
	}
	n, err := strconv.ParseInt(strings.TrimSpace(hdr[slash+1:]), 10, 64)
	if err != nil || n <= 0 {
		return 0
	}
	return n
}

const (
	initialPlayableBytes int64 = 256 * 1024 // safer margin for full first MP4 moov+moof+mdat fragment
	streamChunkBytes     int64 = 512 * 1024
)

var (
	dstLocksMu sync.Mutex
	dstLocks   = make(map[string]*sync.Mutex)
)

func lockDstPath(dstPath string) func() {
	dstLocksMu.Lock()
	m, ok := dstLocks[dstPath]
	if !ok {
		m = &sync.Mutex{}
		dstLocks[dstPath] = m
	}
	dstLocksMu.Unlock()
	m.Lock()
	return m.Unlock
}

func downloadToFileProgressive(
	ctx context.Context,
	client *http.Client,
	choice streamChoice,
	dstPath string,
	onPlayable func(),
	onProgress func(pct int),
) error {
	unlock := lockDstPath(dstPath)
	defer unlock()

	if err := os.MkdirAll(filepath.Dir(dstPath), 0755); err != nil {
		return err
	}
	ua := choice.UserAgent
	if ua == "" {
		ua = ytVisionOSUA
	}

	markerPath := dstPath + ".downloading"
	_ = os.WriteFile(markerPath, []byte("1"), 0644)

	f, err := os.OpenFile(dstPath, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0644)
	if err != nil {
		_ = os.Remove(markerPath)
		return err
	}
	playableSent := false
	cleanup := func(e error) error {
		_ = f.Close()
		_ = os.Remove(markerPath)
		if !playableSent {
			_ = os.Remove(dstPath)
		}
		return e
	}

	const maxBytes int64 = 80 << 20
	var offset int64
	total := choice.ContentLength
	lastPct := -1

	notifyPlayable := func() {
		if !playableSent && onPlayable != nil {
			playableSent = true
			onPlayable()
		}
	}

	for offset < maxBytes {
		if ctx.Err() != nil {
			return cleanup(ctx.Err())
		}
		chunkLen := streamChunkBytes
		if offset == 0 && onPlayable != nil {
			chunkLen = initialPlayableBytes
		}
		end := offset + chunkLen - 1
		if total > 0 && end >= total {
			end = total - 1
		}
		var resp *http.Response
		var reqErr error
		var chunkBuf []byte
		chunkSuccess := false
		for attempt := 0; attempt < 3; attempt++ {
			if ctx.Err() != nil {
				return cleanup(ctx.Err())
			}
			req, err := http.NewRequestWithContext(ctx, http.MethodGet, choice.URL, nil)
			if err != nil {
				return cleanup(err)
			}
			req.Header.Set("User-Agent", ua)
			req.Header.Set("Range", fmt.Sprintf("bytes=%d-%d", offset, end))
			if attempt > 0 {
				req.Close = true // Fresh TCP connection after ISP reset
			}

			resp, reqErr = client.Do(req)
			if reqErr != nil {
				if attempt < 2 && ctx.Err() == nil {
					time.Sleep(200 * time.Millisecond)
					continue
				}
				return cleanup(reqErr)
			}

			if resp.StatusCode == http.StatusOK && offset == 0 {
				// Full stream (e.g. companion proxy): read incrementally and trigger playback at 176 KB.
				buf := make([]byte, 32*1024)
				for {
					if ctx.Err() != nil {
						resp.Body.Close()
						return cleanup(ctx.Err())
					}
					nr, rerr := resp.Body.Read(buf)
					if nr > 0 {
						if _, werr := f.Write(buf[:nr]); werr != nil {
							resp.Body.Close()
							return cleanup(werr)
						}
						offset += int64(nr)
						if offset >= initialPlayableBytes {
							notifyPlayable()
						}
					}
					if rerr == io.EOF {
						break
					}
					if rerr != nil {
						resp.Body.Close()
						return cleanup(rerr)
					}
					if offset >= maxBytes {
						break
					}
				}
				resp.Body.Close()
				chunkSuccess = true
				total = offset // stop outer loop
				break
			}

			if resp.StatusCode != http.StatusPartialContent {
				code := resp.StatusCode
				resp.Body.Close()
				return cleanup(fmt.Errorf("download HTTP %d", code))
			}

			if crTotal := parseContentRangeTotal(resp.Header.Get("Content-Range")); crTotal > 0 {
				total = crTotal
			}
			chunkBuf, reqErr = io.ReadAll(io.LimitReader(resp.Body, chunkLen+4096))
			resp.Body.Close()
			if reqErr != nil {
				if attempt < 2 && ctx.Err() == nil {
					time.Sleep(250 * time.Millisecond)
					continue
				}
				return cleanup(reqErr)
			}
			chunkSuccess = true
			break
		}
		if !chunkSuccess {
			return cleanup(errors.New("chunk download failed"))
		}
		if len(chunkBuf) > 0 {
			if _, werr := f.Write(chunkBuf); werr != nil {
				return cleanup(werr)
			}
			offset += int64(len(chunkBuf))
			if offset >= initialPlayableBytes {
				notifyPlayable()
			}
			if onProgress != nil && total > 0 {
				pct := int((offset * 100) / total)
				if pct > 100 {
					pct = 100
				}
				if pct-lastPct >= 20 || pct == 100 {
					lastPct = pct
					onProgress(pct)
				}
			}
		} else if total == 0 || offset < total {
			break
		}
		if total > 0 && offset >= total {
			break
		}
	}

	if err := f.Close(); err != nil {
		_ = os.Remove(markerPath)
		if !playableSent {
			_ = os.Remove(dstPath)
		}
		return err
	}
	if total > 0 && offset < total {
		_ = os.Remove(markerPath)
		if !playableSent {
			_ = os.Remove(dstPath)
		}
		return io.ErrUnexpectedEOF
	}
	if offset < 1024 {
		_ = os.Remove(markerPath)
		_ = os.Remove(dstPath)
		return errors.New("empty audio response")
	}
	_ = os.Remove(markerPath)
	notifyPlayable()
	return nil
}

func downloadToFileCtx(ctx context.Context, client *http.Client, choice streamChoice, dstPath string, onProgress func(pct int)) error {
	return downloadToFileProgressive(ctx, client, choice, dstPath, nil, onProgress)
}

func downloadToFile(client *http.Client, choice streamChoice, dstPath string, onProgress func(pct int)) error {
	return downloadToFileProgressive(context.Background(), client, choice, dstPath, nil, onProgress)
}
