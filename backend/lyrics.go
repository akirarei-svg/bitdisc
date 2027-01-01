package main

import (
	"encoding/json"
	"fmt"
	"io"
	"math"
	"net/http"
	"net/url"
	"regexp"
	"sort"
	"strconv"
	"strings"
)

type LyricLine struct {
	TimeMS uint32
	Text   string
}

type lrclibEntry struct {
	TrackName    string  `json:"trackName"`
	ArtistName   string  `json:"artistName"`
	Duration     float64 `json:"duration"`
	SyncedLyrics string  `json:"syncedLyrics"`
	PlainLyrics  string  `json:"plainLyrics"`
}

var (
	reBrackets = regexp.MustCompile(`(?i)\s*[\(\[\{][^)\]\}]*(official|video|audio|lyric|lyrics|lirik|hd|4k|remaster|mv|visualizer|live|ver\.?|version|topic|full|feat\.?|ft\.?)[^)\]\}]*[\)\]\}]`)
	reTopic    = regexp.MustCompile(`(?i)\s*-\s*topic$`)
	reVevo     = regexp.MustCompile(`(?i)\s*vevo$`)
	reSpaces   = regexp.MustCompile(`\s+`)
)

func cleanMusicMeta(artist, title string) (string, string) {
	a := strings.TrimSpace(reTopic.ReplaceAllString(artist, ""))
	a = strings.TrimSpace(reVevo.ReplaceAllString(a, ""))
	t := strings.TrimSpace(reBrackets.ReplaceAllString(title, ""))
	if strings.Contains(t, " - ") {
		parts := strings.SplitN(t, " - ", 2)
		left := strings.TrimSpace(parts[0])
		right := strings.TrimSpace(parts[1])
		if right != "" && (a == "" || strings.EqualFold(a, "YouTube Music") || strings.Contains(strings.ToLower(a), "lyric")) {
			a = left
			t = right
		}
	}
	a = strings.TrimSpace(reSpaces.ReplaceAllString(a, " "))
	t = strings.TrimSpace(reSpaces.ReplaceAllString(t, " "))
	return a, t
}

func parseLRCTimestamp(tag string) (uint32, bool) {
	colon := strings.Index(tag, ":")
	if colon <= 0 {
		return 0, false
	}
	mins, err := strconv.Atoi(strings.TrimSpace(tag[:colon]))
	if err != nil || mins < 0 {
		return 0, false
	}
	secsFloat, err := strconv.ParseFloat(strings.TrimSpace(tag[colon+1:]), 64)
	if err != nil || secsFloat < 0 || math.IsNaN(secsFloat) || math.IsInf(secsFloat, 0) {
		return 0, false
	}
	total := float64(mins)*60000.0 + secsFloat*1000.0
	if total < 0 || total > float64(math.MaxUint32) {
		return 0, false
	}
	return uint32(math.Round(total)), true
}

func parseLRC(raw string) []LyricLine {
	var out []LyricLine
	for _, line := range strings.Split(raw, "\n") {
		rest := strings.TrimSpace(line)
		var times []uint32
		for strings.HasPrefix(rest, "[") {
			closeIdx := strings.Index(rest, "]")
			if closeIdx < 4 {
				break
			}
			tag := rest[1:closeIdx]
			if ms, ok := parseLRCTimestamp(tag); ok {
				times = append(times, ms)
			}
			rest = strings.TrimSpace(rest[closeIdx+1:])
		}
		if len(times) == 0 {
			continue
		}
		text := sanitizeField(rest)
		if text == "" {
			continue
		}
		for _, ms := range times {
			out = append(out, LyricLine{TimeMS: ms, Text: text})
		}
	}
	sort.SliceStable(out, func(i, j int) bool { return out[i].TimeMS < out[j].TimeMS })
	return out
}

func parsePlainLyrics(raw string) []LyricLine {
	var out []LyricLine
	for _, line := range strings.Split(raw, "\n") {
		text := sanitizeField(line)
		if text == "" {
			continue
		}
		out = append(out, LyricLine{TimeMS: 0, Text: text})
		if len(out) >= 160 {
			break
		}
	}
	return out
}

func doLRCLibGet(client *http.Client, u string) (*http.Response, error) {
	req, err := http.NewRequest(http.MethodGet, u, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", "BitDisc/0.1 (https://github.com/bitdisc)")
	return client.Do(req)
}

func fetchLyrics(client *http.Client, cfg Config, artist, title string, durationSec int) ([]LyricLine, bool, error) {
	cleanArtist, cleanTitle := cleanMusicMeta(artist, title)
	if cleanTitle == "" {
		return nil, false, nil
	}

	// 1. Proxy endpoint if configured
	if cfg.ProxyURL != "" {
		endpoint := fmt.Sprintf("%s/api/lyrics?artist=%s&title=%s",
			strings.TrimRight(cfg.ProxyURL, "/"), url.QueryEscape(cleanArtist), url.QueryEscape(cleanTitle))
		if resp, err := doLRCLibGet(client, endpoint); err == nil {
			var parsed lrclibEntry
			decErr := json.NewDecoder(io.LimitReader(resp.Body, 2<<20)).Decode(&parsed)
			status := resp.StatusCode
			resp.Body.Close()
			if status == http.StatusOK && decErr == nil {
				if lines := parseLRC(parsed.SyncedLyrics); len(lines) > 0 {
					return lines, true, nil
				}
			}
		}
	}

	// 2. Exact match on LRCLIB /api/get (with optional duration for exact synced version)
	getURL := fmt.Sprintf("https://lrclib.net/api/get?artist_name=%s&track_name=%s",
		url.QueryEscape(cleanArtist), url.QueryEscape(cleanTitle))
	if durationSec > 0 {
		getURL += fmt.Sprintf("&duration=%d", durationSec)
	}
	var plainFallback []LyricLine
	if resp, err := doLRCLibGet(client, getURL); err == nil {
		var parsed lrclibEntry
		decErr := json.NewDecoder(io.LimitReader(resp.Body, 2<<20)).Decode(&parsed)
		status := resp.StatusCode
		resp.Body.Close()
		if status == http.StatusOK && decErr == nil {
			if lines := parseLRC(parsed.SyncedLyrics); len(lines) > 0 {
				return lines, true, nil
			}
			plainFallback = parsePlainLyrics(parsed.PlainLyrics)
		}
	}

	// 3. Fuzzy search on LRCLIB /api/search preferring syncedLyrics + closest duration
	searchQueries := []string{
		fmt.Sprintf("https://lrclib.net/api/search?artist_name=%s&track_name=%s", url.QueryEscape(cleanArtist), url.QueryEscape(cleanTitle)),
		fmt.Sprintf("https://lrclib.net/api/search?q=%s", url.QueryEscape(strings.TrimSpace(cleanArtist+" "+cleanTitle))),
	}
	for _, su := range searchQueries {
		resp, err := doLRCLibGet(client, su)
		if err != nil {
			continue
		}
		var list []lrclibEntry
		decErr := json.NewDecoder(io.LimitReader(resp.Body, 4<<20)).Decode(&list)
		status := resp.StatusCode
		resp.Body.Close()
		if status != http.StatusOK || decErr != nil || len(list) == 0 {
			continue
		}
		bestIdx := -1
		bestDiff := 1e9
		for i, item := range list {
			if strings.TrimSpace(item.SyncedLyrics) == "" {
				continue
			}
			diff := 0.0
			if durationSec > 0 {
				if item.Duration > 0 {
					diff = math.Abs(item.Duration - float64(durationSec))
				} else {
					diff = 1e6
				}
			}
			if bestIdx < 0 || diff < bestDiff {
				bestIdx = i
				bestDiff = diff
			}
		}
		if bestIdx >= 0 {
			if lines := parseLRC(list[bestIdx].SyncedLyrics); len(lines) > 0 {
				return lines, true, nil
			}
		}
		if len(plainFallback) == 0 {
			for _, item := range list {
				if pl := parsePlainLyrics(item.PlainLyrics); len(pl) > 0 {
					plainFallback = pl
					break
				}
			}
		}
	}

	if len(plainFallback) > 0 {
		return plainFallback, false, nil
	}
	return nil, false, nil
}
