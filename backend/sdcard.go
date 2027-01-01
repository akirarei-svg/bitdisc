package main

import (
	"bytes"
	"context"
	"crypto/sha1"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	_ "image/jpeg"
	_ "image/png"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
	"unicode/utf16"
)

const (
	defaultSDCardRoot = "/tmp/sdcard"
	defaultStockDB    = "/usr/data/fiio/db/song.db"
	sdIndexCachePath  = "/tmp/sdcard/bitdisc_profile/sd_index.json"
)

var audioExts = map[string]bool{
	".flac": true,
	".mp3":  true,
	".m4a":  true,
	".aac":  true,
	".ogg":  true,
	".opus": true,
	".wav":  true,
	".ape":  true,
	".wma":  true,
}

var skipDirNames = map[string]bool{
	"apps":                      true,
	"bitdisc_cache":             true,
	"bitdisc_profile":           true,
	"customcover":               true,
	"system volume information": true,
	"lost.dir":                  true,
	"$recycle.bin":              true,
	"android":                   true,
}

var folderCoverNames = []string{
	"cover.jpg", "cover.jpeg", "cover.png",
	"folder.jpg", "folder.jpeg", "folder.png",
	"front.jpg", "front.jpeg", "front.png",
	"album.jpg", "album.jpeg", "album.png",
}

type SDTrack struct {
	ID          string
	Title       string
	Artist      string
	Album       string
	Folder      string
	FolderName  string
	DurationSec int
	Path        string
	Size        int64 `json:"size,omitempty"`
	ModTime     int64 `json:"mod_time,omitempty"`
}

type SDCollection struct {
	Key        string
	Title      string
	Subtitle   string
	SampleID   string
	TrackCount int
}

type SDLibrary struct {
	scanMu    sync.Mutex // singleflight: prevents concurrent duplicate SD scans
	mu        sync.Mutex
	root      string
	stockDB   string
	cachePath string
	scanned   bool
	tracks    []SDTrack
	byID      map[string]SDTrack
	byPath    map[string]SDTrack
	folders   map[string][]SDTrack
	artists   map[string][]SDTrack
	albums    map[string][]SDTrack
	playlists map[string][]SDTrack
}

type sdCacheFile struct {
	Root      string               `json:"root"`
	Tracks    []SDTrack            `json:"tracks"`
	Playlists map[string][]string  `json:"playlists"` // playlist name -> track IDs
}

func newSDLibrary(root, stockDB string) *SDLibrary {
	if root == "" {
		root = defaultSDCardRoot
	}
	if stockDB == "" {
		stockDB = defaultStockDB
	}
	cachePath := sdIndexCachePath
	if root != defaultSDCardRoot {
		cachePath = filepath.Join(root, ".sd_index.json")
	}
	lib := &SDLibrary{
		root:      root,
		stockDB:   stockDB,
		cachePath: cachePath,
		byID:      make(map[string]SDTrack),
		byPath:    make(map[string]SDTrack),
		folders:   make(map[string][]SDTrack),
		artists:   make(map[string][]SDTrack),
		albums:    make(map[string][]SDTrack),
		playlists: make(map[string][]SDTrack),
	}
	lib.loadCache()
	return lib
}

func (l *SDLibrary) loadCache() bool {
	if l.cachePath == "" {
		return false
	}
	raw, err := os.ReadFile(l.cachePath)
	if err != nil {
		return false
	}
	var cf sdCacheFile
	if err := json.Unmarshal(raw, &cf); err != nil || cf.Root != l.root || len(cf.Tracks) == 0 {
		return false
	}
	byID := make(map[string]SDTrack, len(cf.Tracks))
	byPath := make(map[string]SDTrack, len(cf.Tracks))
	folderMap := make(map[string][]SDTrack)
	artistMap := make(map[string][]SDTrack)
	albumMap := make(map[string][]SDTrack)
	for _, tr := range cf.Tracks {
		if tr.ID == "" || tr.Path == "" {
			continue
		}
		byID[tr.ID] = tr
		byPath[tr.Path] = tr
		folderMap[tr.Folder] = append(folderMap[tr.Folder], tr)
		artistMap[tr.Artist] = append(artistMap[tr.Artist], tr)
		albumMap[tr.Album] = append(albumMap[tr.Album], tr)
	}
	if len(byID) == 0 {
		return false
	}
	plMap := make(map[string][]SDTrack, len(cf.Playlists))
	for name, ids := range cf.Playlists {
		var list []SDTrack
		for _, id := range ids {
			if tr, ok := byID[id]; ok {
				list = append(list, tr)
			}
		}
		if len(list) > 0 {
			plMap[name] = list
		}
	}
	l.mu.Lock()
	l.tracks = cf.Tracks
	l.byID = byID
	l.byPath = byPath
	l.folders = folderMap
	l.artists = artistMap
	l.albums = albumMap
	l.playlists = plMap
	l.scanned = true
	l.mu.Unlock()
	return true
}

func (l *SDLibrary) saveCache(tracks []SDTrack, playlists map[string][]SDTrack) {
	if l.cachePath == "" {
		return
	}
	plIDs := make(map[string][]string, len(playlists))
	for name, list := range playlists {
		ids := make([]string, 0, len(list))
		for _, tr := range list {
			ids = append(ids, tr.ID)
		}
		plIDs[name] = ids
	}
	raw, err := json.Marshal(sdCacheFile{
		Root:      l.root,
		Tracks:    tracks,
		Playlists: plIDs,
	})
	if err == nil {
		_ = writeAtomic(l.cachePath, raw)
	}
}

func isLocalTrackID(id string) bool {
	return strings.HasPrefix(id, "sd:")
}

func makeSDTrackID(path string) string {
	h := sha1.Sum([]byte(path))
	return "sd:" + hex.EncodeToString(h[:6])
}

func (l *SDLibrary) EnsureScanned() {
	l.mu.Lock()
	already := l.scanned
	l.mu.Unlock()
	if already {
		return
	}
	l.scanMu.Lock()
	defer l.scanMu.Unlock()
	l.mu.Lock()
	already = l.scanned
	l.mu.Unlock()
	if already {
		return
	}
	l.scanLocked()
}

func (l *SDLibrary) GetByID(id string) (SDTrack, bool) {
	l.mu.Lock()
	defer l.mu.Unlock()
	t, ok := l.byID[id]
	return t, ok
}

func (l *SDLibrary) Stats() (songs, folders, artists, albums, playlists int) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return len(l.tracks), len(l.folders), len(l.artists), len(l.albums), len(l.playlists)
}

func (l *SDLibrary) Scan() (songs, folders, artists, albums, playlists int) {
	l.scanMu.Lock()
	defer l.scanMu.Unlock()
	return l.scanLocked()
}

func (l *SDLibrary) scanLocked() (songs, folders, artists, albums, playlists int) {
	start := time.Now()
	root := l.root
	// Reuse previously parsed tags for unchanged paths so rescans are near-instant
	l.mu.Lock()
	prevByPath := l.byPath
	l.mu.Unlock()

	var tracks []SDTrack
	byID := make(map[string]SDTrack)
	byPath := make(map[string]SDTrack)
	folderMap := make(map[string][]SDTrack)
	artistMap := make(map[string][]SDTrack)
	albumMap := make(map[string][]SDTrack)
	var m3uFiles []string

	_ = filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		name := d.Name()
		if p != root && strings.HasPrefix(name, ".") {
			if d.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}
		if d.IsDir() {
			if p != root && skipDirNames[strings.ToLower(name)] {
				return filepath.SkipDir
			}
			return nil
		}
		ext := strings.ToLower(filepath.Ext(name))
		if ext == ".m3u" || ext == ".m3u8" {
			m3uFiles = append(m3uFiles, p)
			return nil
		}
		if !audioExts[ext] {
			return nil
		}

		info, ierr := d.Info()
		var sz, mt int64
		if ierr == nil {
			sz = info.Size()
			mt = info.ModTime().Unix()
		}
		tr, cached := prevByPath[p]
		if !cached || tr.ID == "" || tr.Size != sz || tr.ModTime != mt {
			tr = buildSDTrack(root, p)
			tr.Size = sz
			tr.ModTime = mt
		}
		tracks = append(tracks, tr)
		byID[tr.ID] = tr
		byPath[tr.Path] = tr
		folderMap[tr.Folder] = append(folderMap[tr.Folder], tr)
		artistMap[tr.Artist] = append(artistMap[tr.Artist], tr)
		albumMap[tr.Album] = append(albumMap[tr.Album], tr)
		return nil
	})

	sort.Slice(tracks, func(i, j int) bool {
		return strings.ToLower(tracks[i].Title) < strings.ToLower(tracks[j].Title)
	})
	for k := range folderMap {
		s := folderMap[k]
		sort.Slice(s, func(i, j int) bool {
			return strings.ToLower(filepath.Base(s[i].Path)) < strings.ToLower(filepath.Base(s[j].Path))
		})
	}
	for k := range artistMap {
		s := artistMap[k]
		sort.Slice(s, func(i, j int) bool {
			return strings.ToLower(s[i].Title) < strings.ToLower(s[j].Title)
		})
	}
	for k := range albumMap {
		s := albumMap[k]
		sort.Slice(s, func(i, j int) bool {
			return strings.ToLower(filepath.Base(s[i].Path)) < strings.ToLower(filepath.Base(s[j].Path))
		})
	}

	playlistMap := make(map[string][]SDTrack)
	for _, mp := range m3uFiles {
		plName := sanitizeField(strings.TrimSuffix(filepath.Base(mp), filepath.Ext(mp)))
		if plName == "" {
			continue
		}
		list := parseM3UPlaylist(mp, byPath, root)
		if len(list) > 0 {
			playlistMap[plName] = list
		}
	}
	// Merge stock FiiO Disc playlists & favorites if present (read-only sqlite3 with 3s timeout)
	for plName, list := range readStockPlaylists(l.stockDB, byPath, root) {
		if len(list) > 0 {
			if _, exists := playlistMap[plName]; !exists {
				playlistMap[plName] = list
			}
		}
	}

	l.mu.Lock()
	l.scanned = true
	l.tracks = tracks
	l.byID = byID
	l.byPath = byPath
	l.folders = folderMap
	l.artists = artistMap
	l.albums = albumMap
	l.playlists = playlistMap
	l.mu.Unlock()

	l.saveCache(tracks, playlistMap)
	logEvent("SD_SCAN done in %dms songs=%d folders=%d artists=%d albums=%d playlists=%d",
		time.Since(start).Milliseconds(), len(tracks), len(folderMap), len(artistMap), len(albumMap), len(playlistMap))

	return len(tracks), len(folderMap), len(artistMap), len(albumMap), len(playlistMap)
}

func (l *SDLibrary) ListCollections(kind string) []SDCollection {
	l.EnsureScanned()
	l.mu.Lock()
	defer l.mu.Unlock()

	var src map[string][]SDTrack
	switch kind {
	case "folders":
		src = l.folders
	case "artists":
		src = l.artists
	case "albums":
		src = l.albums
	case "playlists":
		src = l.playlists
	default:
		return nil
	}

	out := make([]SDCollection, 0, len(src))
	for key, list := range src {
		if len(list) == 0 {
			continue
		}
		title := key
		sub := fmt.Sprintf("%d lagu", len(list))
		switch kind {
		case "folders":
			if key == "." {
				title = "Root SD"
			} else {
				title = filepath.Base(key)
			}
		case "albums":
			if list[0].Artist != "" && list[0].Artist != "Unknown Artist" {
				sub = fmt.Sprintf("%s • %d lagu", list[0].Artist, len(list))
			}
		}
		out = append(out, SDCollection{
			Key:        key,
			Title:      sanitizeField(title),
			Subtitle:   sanitizeField(sub),
			SampleID:   list[0].ID,
			TrackCount: len(list),
		})
	}
	sort.Slice(out, func(i, j int) bool {
		return strings.ToLower(out[i].Title) < strings.ToLower(out[j].Title)
	})
	return out
}

func (l *SDLibrary) ListTracks(kind, key string) []SDTrack {
	l.EnsureScanned()
	l.mu.Lock()
	defer l.mu.Unlock()

	var src []SDTrack
	switch kind {
	case "songs":
		src = l.tracks
	case "folder":
		src = l.folders[key]
	case "artist":
		src = l.artists[key]
	case "album":
		src = l.albums[key]
	case "playlist":
		src = l.playlists[key]
	default:
		return nil
	}
	out := make([]SDTrack, len(src))
	copy(out, src)
	return out
}

func buildSDTrack(root, path string) SDTrack {
	base := filepath.Base(path)
	stem := strings.TrimSuffix(base, filepath.Ext(base))
	relDir := "."
	if rel, err := filepath.Rel(root, filepath.Dir(path)); err == nil && rel != "" {
		relDir = filepath.ToSlash(rel)
	}
	folderName := "Root SD"
	if relDir != "." {
		folderName = filepath.Base(relDir)
	}

	title, artist, album, dur := readAudioMeta(path)
	if title == "" {
		title = stem
		// Support "Artist - Title.mp3" fallback when tags are missing
		if idx := strings.Index(stem, " - "); idx > 0 {
			if artist == "" {
				artist = strings.TrimSpace(stem[:idx])
			}
			title = strings.TrimSpace(stem[idx+3:])
		}
	}
	if artist == "" {
		if relDir != "." {
			parts := strings.Split(relDir, "/")
			if len(parts) >= 2 {
				artist = parts[len(parts)-2]
			} else {
				artist = parts[0]
			}
		}
		if artist == "" {
			artist = "Unknown Artist"
		}
	}
	if album == "" {
		if relDir != "." {
			album = folderName
		} else {
			album = "Unknown Album"
		}
	}

	return SDTrack{
		ID:          makeSDTrackID(path),
		Title:       sanitizeField(title),
		Artist:      sanitizeField(artist),
		Album:       sanitizeField(album),
		Folder:      relDir,
		FolderName:  sanitizeField(folderName),
		DurationSec: dur,
		Path:        path,
	}
}

func parseM3UPlaylist(m3uPath string, byPath map[string]SDTrack, root string) []SDTrack {
	raw, err := os.ReadFile(m3uPath)
	if err != nil {
		return nil
	}
	dir := filepath.Dir(m3uPath)
	seen := make(map[string]bool)
	var out []SDTrack

	for _, line := range strings.Split(strings.ReplaceAll(string(raw), "\r\n", "\n"), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		line = strings.ReplaceAll(line, "\\", "/")
		resolved := line
		if !filepath.IsAbs(resolved) {
			resolved = filepath.Clean(filepath.Join(dir, resolved))
		}
		tr, ok := byPath[resolved]
		if !ok {
			// Fallback check under root if relative path was rooted at SD root
			alt := filepath.Clean(filepath.Join(root, strings.TrimPrefix(line, "/")))
			tr, ok = byPath[alt]
		}
		if ok && !seen[tr.ID] {
			seen[tr.ID] = true
			out = append(out, tr)
		}
	}
	return out
}

func readStockPlaylists(dbPath string, byPath map[string]SDTrack, root string) map[string][]SDTrack {
	res := make(map[string][]SDTrack)
	if dbPath == "" {
		return res
	}
	if _, err := os.Stat(dbPath); err != nil {
		return res
	}
	sqliteBin, err := exec.LookPath("sqlite3")
	if err != nil {
		return res
	}
	runQuery := func(q string) string {
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		out, err := exec.CommandContext(ctx, sqliteBin, "-readonly", "-separator", "\x1f", dbPath, q).Output()
		if err != nil {
			return ""
		}
		return string(out)
	}
	resolve := func(p string) (SDTrack, bool) {
		p = strings.TrimSpace(p)
		if t, ok := byPath[p]; ok {
			return t, true
		}
		if !filepath.IsAbs(p) {
			if t, ok := byPath[filepath.Join(root, p)]; ok {
				return t, true
			}
		}
		return SDTrack{}, false
	}

	if favOut := runQuery("SELECT PATH FROM MY_LOVE ORDER BY ID"); favOut != "" {
		var favs []SDTrack
		seen := make(map[string]bool)
		for _, line := range strings.Split(favOut, "\n") {
			if tr, ok := resolve(line); ok && !seen[tr.ID] {
				seen[tr.ID] = true
				favs = append(favs, tr)
			}
		}
		if len(favs) > 0 {
			res["Disukai (Disc)"] = favs
		}
	}

	if plOut := runQuery("SELECT i.NAME, p.PATH FROM PLAYLIST_INFO i JOIN CUSTOM_PLAYLIST p ON p.PLAYLIST_ID = i.ID ORDER BY i.ID, p.ID"); plOut != "" {
		seenByName := make(map[string]map[string]bool)
		for _, line := range strings.Split(plOut, "\n") {
			sep := strings.IndexByte(line, 0x1f)
			if sep <= 0 {
				continue
			}
			name := sanitizeField(line[:sep])
			if name == "" {
				continue
			}
			if tr, ok := resolve(line[sep+1:]); ok {
				if seenByName[name] == nil {
					seenByName[name] = make(map[string]bool)
				}
				if !seenByName[name][tr.ID] {
					seenByName[name][tr.ID] = true
					res[name] = append(res[name], tr)
				}
			}
		}
	}
	return res
}

/* ---------- Lightweight Pure-Go Audio Tag & Picture Reader ---------- */

func readAudioMeta(path string) (title, artist, album string, durSec int) {
	ext := strings.ToLower(filepath.Ext(path))
	switch ext {
	case ".flac":
		return readFLACMeta(path)
	case ".mp3", ".aac":
		return readID3v2Meta(path)
	case ".m4a":
		return readMP4Meta(path)
	}
	return "", "", "", 0
}

func readFLACMeta(path string) (title, artist, album string, durSec int) {
	f, err := os.Open(path)
	if err != nil {
		return
	}
	defer f.Close()
	hdr := make([]byte, 4)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr) != "fLaC" {
		return
	}
	for {
		bh := make([]byte, 4)
		if _, err := io.ReadFull(f, bh); err != nil {
			break
		}
		isLast := (bh[0] & 0x80) != 0
		btype := bh[0] & 0x7F
		blen := int(bh[1])<<16 | int(bh[2])<<8 | int(bh[3])
		if blen < 0 || blen > 1<<20 {
			break
		}
		if btype == 0 && blen >= 18 { // STREAMINFO
			data := make([]byte, blen)
			if _, err := io.ReadFull(f, data); err != nil {
				break
			}
			sr := int(data[10])<<12 | int(data[11])<<4 | int(data[12]>>4)
			totalSamples := (uint64(data[13]&0x0F) << 32) |
				(uint64(data[14]) << 24) |
				(uint64(data[15]) << 16) |
				(uint64(data[16]) << 8) |
				uint64(data[17])
			if sr > 0 && totalSamples > 0 {
				durSec = int(totalSamples / uint64(sr))
			}
		} else if btype == 4 { // VORBIS_COMMENT
			data := make([]byte, blen)
			if _, err := io.ReadFull(f, data); err != nil {
				break
			}
			t, a, al := parseVorbisComment(data)
			if t != "" {
				title = t
			}
			if a != "" {
				artist = a
			}
			if al != "" {
				album = al
			}
		} else {
			if _, err := f.Seek(int64(blen), io.SeekCurrent); err != nil {
				break
			}
		}
		if isLast {
			break
		}
	}
	return
}

func parseVorbisComment(data []byte) (title, artist, album string) {
	if len(data) < 8 {
		return
	}
	pos := uint64(0)
	total := uint64(len(data))
	vendorLen := uint64(binary.LittleEndian.Uint32(data[pos : pos+4]))
	pos += 4
	if vendorLen > total-pos {
		return
	}
	pos += vendorLen
	if total-pos < 4 {
		return
	}
	count := uint64(binary.LittleEndian.Uint32(data[pos : pos+4]))
	pos += 4
	for i := uint64(0); i < count && i < 200; i++ {
		if total-pos < 4 {
			break
		}
		clen := uint64(binary.LittleEndian.Uint32(data[pos : pos+4]))
		pos += 4
		if clen > total-pos {
			break
		}
		entry := string(data[pos : pos+clen])
		pos += clen
		eq := strings.IndexByte(entry, '=')
		if eq <= 0 {
			continue
		}
		k := strings.ToUpper(entry[:eq])
		v := strings.TrimSpace(entry[eq+1:])
		switch k {
		case "TITLE":
			if title == "" {
				title = v
			}
		case "ARTIST", "ALBUMARTIST":
			if k == "ARTIST" || artist == "" {
				artist = v
			}
		case "ALBUM":
			if album == "" {
				album = v
			}
		}
	}
	return
}

func syncsafeUint32(b []byte) int {
	return (int(b[0]&0x7F) << 21) | (int(b[1]&0x7F) << 14) | (int(b[2]&0x7F) << 7) | int(b[3]&0x7F)
}

func decodeID3Text(raw []byte) string {
	if len(raw) == 0 {
		return ""
	}
	enc := raw[0]
	body := raw[1:]
	switch enc {
	case 0, 3: // ISO-8859-1 or UTF-8
		return strings.TrimSpace(strings.TrimRight(string(body), "\x00"))
	case 1, 2: // UTF-16 with BOM or UTF-16BE
		if len(body) < 2 {
			return ""
		}
		bo := binary.ByteOrder(binary.BigEndian)
		if enc == 1 && len(body) >= 2 {
			if body[0] == 0xFF && body[1] == 0xFE {
				bo = binary.LittleEndian
				body = body[2:]
			} else if body[0] == 0xFE && body[1] == 0xFF {
				bo = binary.BigEndian
				body = body[2:]
			}
		}
		u16 := make([]uint16, 0, len(body)/2)
		for i := 0; i+1 < len(body); i += 2 {
			v := bo.Uint16(body[i : i+2])
			if v == 0 {
				break
			}
			u16 = append(u16, v)
		}
		return strings.TrimSpace(string(utf16.Decode(u16)))
	}
	return strings.TrimSpace(strings.TrimRight(string(body), "\x00"))
}

func skipID3ExtHeader(f *os.File, ver byte, tagSize int) (int, bool) {
	eh := make([]byte, 4)
	if _, err := io.ReadFull(f, eh); err != nil {
		return 0, false
	}
	var skip int64
	if ver == 4 {
		skip = int64(syncsafeUint32(eh)) - 4
	} else {
		skip = int64(binary.BigEndian.Uint32(eh))
	}
	if skip < 0 || skip > int64(tagSize-4) {
		return 0, false
	}
	if skip > 0 {
		if _, err := f.Seek(skip, io.SeekCurrent); err != nil {
			return 0, false
		}
	}
	return int(skip) + 4, true
}

func readID3v2Meta(path string) (title, artist, album string, durSec int) {
	f, err := os.Open(path)
	if err != nil {
		return
	}
	defer f.Close()
	hdr := make([]byte, 10)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr[:3]) != "ID3" {
		return
	}
	ver := hdr[3]
	if ver != 3 && ver != 4 {
		return
	}
	tagSize := syncsafeUint32(hdr[6:10])
	if tagSize <= 0 || tagSize > 8<<20 {
		return
	}
	pos := 0
	if (hdr[5] & 0x40) != 0 { // skip extended header
		adv, ok := skipID3ExtHeader(f, ver, tagSize)
		if !ok {
			return
		}
		pos += adv
	}

	fhdr := make([]byte, 10)
	for frames := 0; frames < 64 && pos+10 <= tagSize; frames++ {
		if _, err := io.ReadFull(f, fhdr); err != nil || fhdr[0] == 0 {
			break
		}
		frameID := string(fhdr[0:4])
		var fsize int
		var hasDataLen bool
		if ver == 4 {
			fsize = syncsafeUint32(fhdr[4:8])
			hasDataLen = (fhdr[9] & 0x01) != 0
		} else {
			fsize = int(binary.BigEndian.Uint32(fhdr[4:8]))
		}
		pos += 10
		if fsize <= 0 || fsize > tagSize-pos {
			break
		}
		// Only read tiny text frames; SEEK past APIC/GEOB/PRIV cover blobs!
		if (frameID == "TIT2" || frameID == "TPE1" || frameID == "TALB") && fsize <= 1024 {
			payload := make([]byte, fsize)
			if _, err := io.ReadFull(f, payload); err != nil {
				break
			}
			if hasDataLen && len(payload) > 4 {
				payload = payload[4:]
			}
			switch frameID {
			case "TIT2":
				if title == "" {
					title = decodeID3Text(payload)
				}
			case "TPE1":
				if artist == "" {
					artist = decodeID3Text(payload)
				}
			case "TALB":
				if album == "" {
					album = decodeID3Text(payload)
				}
			}
			if title != "" && artist != "" && album != "" {
				break
			}
		} else {
			if _, err := f.Seek(int64(fsize), io.SeekCurrent); err != nil {
				break
			}
		}
		pos += fsize
	}
	return
}

func readMP4Meta(path string) (title, artist, album string, durSec int) {
	f, err := os.Open(path)
	if err != nil {
		return
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil {
		return
	}
	var walk func(start, end int64, depth int)
	walk = func(start, end int64, depth int) {
		if depth > 6 {
			return
		}
		pos := start
		hdr := make([]byte, 8)
		for pos+8 <= end {
			if _, err := f.Seek(pos, io.SeekStart); err != nil {
				return
			}
			if _, err := io.ReadFull(f, hdr); err != nil {
				return
			}
			size := int64(binary.BigEndian.Uint32(hdr[0:4]))
			btype := string(hdr[4:8])
			hsize := int64(8)
			if size == 1 {
				if pos+16 > end {
					return
				}
				ext := make([]byte, 8)
				if _, err := io.ReadFull(f, ext); err != nil {
					return
				}
				size = int64(binary.BigEndian.Uint64(ext))
				hsize = 16
			} else if size == 0 {
				size = end - pos
			}
			if size < hsize || pos+size > end {
				return
			}
			bodyStart := pos + hsize
			bodyEnd := pos + size
			switch btype {
			case "moov", "udta", "ilst":
				walk(bodyStart, bodyEnd, depth+1)
			case "meta":
				walk(bodyStart+4, bodyEnd, depth+1)
			case "mvhd":
				b := make([]byte, 32)
				blen := bodyEnd - bodyStart
				if blen >= 20 {
					nread := 20
					if blen >= 32 {
						nread = 32
					}
					if _, err := io.ReadFull(f, b[:nread]); err == nil {
						if b[0] == 0 {
							ts := binary.BigEndian.Uint32(b[12:16])
							du := binary.BigEndian.Uint32(b[16:20])
							if ts > 0 && du > 0 {
								durSec = int(du / ts)
							}
						} else if b[0] == 1 && nread >= 32 {
							ts := binary.BigEndian.Uint32(b[20:24])
							du := binary.BigEndian.Uint64(b[24:32])
							if ts > 0 && du > 0 {
								durSec = int(du / uint64(ts))
							}
						}
					}
				}
			case "\xa9nam", "\xa9ART", "\xa9alb":
				if txt := readMP4DataString(f, bodyStart, bodyEnd); txt != "" {
					switch btype {
					case "\xa9nam":
						if title == "" {
							title = txt
						}
					case "\xa9ART":
						if artist == "" {
							artist = txt
						}
					case "\xa9alb":
						if album == "" {
							album = txt
						}
					}
				}
			}
			pos = bodyEnd
		}
	}
	walk(0, fi.Size(), 0)
	return
}

func readMP4DataString(f *os.File, start, end int64) string {
	return readMP4DataStringMax(f, start, end, 512)
}

func readMP4DataStringMax(f *os.File, start, end, maxLen int64) string {
	pos := start
	hdr := make([]byte, 8)
	for pos+8 <= end {
		if _, err := f.Seek(pos, io.SeekStart); err != nil {
			return ""
		}
		if _, err := io.ReadFull(f, hdr); err != nil {
			return ""
		}
		sz := int64(binary.BigEndian.Uint32(hdr[0:4]))
		if sz < 8 || pos+sz > end {
			return ""
		}
		if string(hdr[4:8]) == "data" && sz > 16 {
			dlen := sz - 16
			if dlen > maxLen {
				dlen = maxLen
			}
			if _, err := f.Seek(pos+16, io.SeekStart); err != nil {
				return ""
			}
			buf := make([]byte, dlen)
			if _, err := io.ReadFull(f, buf); err == nil {
				return strings.TrimSpace(string(buf))
			}
		}
		pos += sz
	}
	return ""
}

/* ---------- Local Cover Art Extractor (folder cover.jpg + FLAC/ID3/M4A embedded) ---------- */

func findLocalCoverImage(audioPath string) (image.Image, error) {
	// 1. Embedded cover inside FLAC / MP3 / M4A / MP4 / AAC
	ext := strings.ToLower(filepath.Ext(audioPath))
	var picBytes []byte
	switch ext {
	case ".flac":
		picBytes = extractFLACPicture(audioPath)
	case ".mp3":
		picBytes = extractID3Picture(audioPath)
	case ".m4a", ".mp4", ".aac":
		picBytes = extractMP4Picture(audioPath)
		if len(picBytes) == 0 {
			picBytes = extractID3Picture(audioPath)
		}
	}
	if len(picBytes) > 0 {
		if img, _, err := image.Decode(bytes.NewReader(picBytes)); err == nil {
			return img, nil
		}
		logEvent("LOCAL_COVER decode err path=%s bytes=%d", audioPath, len(picBytes))
	}

	// 2. Folder cover image (cover.jpg, folder.jpg, front.jpg, etc. case-insensitive, then any image in dir)
	dir := filepath.Dir(audioPath)
	for _, name := range folderCoverNames {
		p := filepath.Join(dir, name)
		raw, err := os.ReadFile(p)
		if err != nil || len(raw) == 0 || len(raw) > 6<<20 {
			continue
		}
		if img, _, derr := image.Decode(bytes.NewReader(raw)); derr == nil {
			return img, nil
		}
	}
	if entries, err := os.ReadDir(dir); err == nil {
		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			low := strings.ToLower(e.Name())
			for _, name := range folderCoverNames {
				if low == name {
					if raw, rerr := os.ReadFile(filepath.Join(dir, e.Name())); rerr == nil && len(raw) > 0 && len(raw) <= 6<<20 {
						if img, _, derr := image.Decode(bytes.NewReader(raw)); derr == nil {
							return img, nil
						}
					}
				}
			}
		}
		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			ext2 := strings.ToLower(filepath.Ext(e.Name()))
			if ext2 != ".jpg" && ext2 != ".jpeg" && ext2 != ".png" {
				continue
			}
			if raw, rerr := os.ReadFile(filepath.Join(dir, e.Name())); rerr == nil && len(raw) > 0 && len(raw) <= 6<<20 {
				if img, _, derr := image.Decode(bytes.NewReader(raw)); derr == nil {
					return img, nil
				}
			}
		}
	}
	return nil, errors.New("no local cover")
}

func extractFLACPicture(path string) []byte {
	f, err := os.Open(path)
	if err != nil {
		return nil
	}
	defer f.Close()
	hdr := make([]byte, 4)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr) != "fLaC" {
		return nil
	}
	var fallback []byte
	for i := 0; i < 64; i++ {
		bh := make([]byte, 4)
		if _, err := io.ReadFull(f, bh); err != nil {
			break
		}
		isLast := (bh[0] & 0x80) != 0
		btype := bh[0] & 0x7F
		blen := int(bh[1])<<16 | int(bh[2])<<8 | int(bh[3])
		if blen < 0 || blen > 16<<20 {
			break
		}
		if btype == 6 && blen > 32 && blen <= 10<<20 {
			data := make([]byte, blen)
			if _, err := io.ReadFull(f, data); err != nil {
				break
			}
			picType := binary.BigEndian.Uint32(data[0:4])
			pos := uint64(4)
			total := uint64(len(data))
			if total-pos >= 4 {
				mimeLen := uint64(binary.BigEndian.Uint32(data[pos : pos+4]))
				pos += 4
				if mimeLen <= total-pos {
					pos += mimeLen
					if total-pos >= 4 {
						descLen := uint64(binary.BigEndian.Uint32(data[pos : pos+4]))
						pos += 4
						if descLen <= total-pos && total-pos-descLen >= 16 {
							pos += descLen + 16
							if total-pos >= 4 {
								imgLen := uint64(binary.BigEndian.Uint32(data[pos : pos+4]))
								pos += 4
								if imgLen > 0 && imgLen <= total-pos {
									pic := data[pos : pos+imgLen]
									if picType == 3 {
										return pic
									}
									if len(fallback) == 0 {
										fallback = pic
									}
								}
							}
						}
					}
				}
			}
		} else {
			if _, err := f.Seek(int64(blen), io.SeekCurrent); err != nil {
				break
			}
		}
		if isLast {
			break
		}
	}
	return fallback
}

func parseID3APIC(p []byte, isV22 bool) (picType byte, img []byte) {
	if len(p) <= 10 {
		return 0, nil
	}
	enc := p[0]
	i := 1
	if isV22 {
		i += 3
	} else {
		for i < len(p) && p[i] != 0 {
			i++
		}
		i++
	}
	if i >= len(p) {
		return 0, nil
	}
	picType = p[i]
	i++
	if enc == 1 || enc == 2 {
		for i+1 < len(p) && !(p[i] == 0 && p[i+1] == 0) {
			i += 2
		}
		i += 2
	} else {
		for i < len(p) && p[i] != 0 {
			i++
		}
		i++
	}
	if i < len(p) {
		return picType, p[i:]
	}
	return 0, nil
}

func extractID3Picture(path string) []byte {
	f, err := os.Open(path)
	if err != nil {
		return nil
	}
	defer f.Close()
	hdr := make([]byte, 10)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr[:3]) != "ID3" {
		return nil
	}
	ver := hdr[3]
	if ver != 2 && ver != 3 && ver != 4 {
		return nil
	}
	flags := hdr[5]
	tagSize := syncsafeUint32(hdr[6:10])
	if tagSize <= 0 || tagSize > 32<<20 {
		return nil
	}
	pos := 0
	if ver >= 3 && (flags&0x40) != 0 {
		adv, ok := skipID3ExtHeader(f, ver, tagSize)
		if !ok {
			return nil
		}
		pos += adv
	}

	var fallback []byte
	fhdrLen := 10
	if ver == 2 {
		fhdrLen = 6
	}
	fhdr := make([]byte, fhdrLen)
	for frames := 0; frames < 128 && pos+fhdrLen <= tagSize; frames++ {
		if _, err := io.ReadFull(f, fhdr); err != nil || fhdr[0] == 0 {
			break
		}
		var frameID string
		var fsize int
		var hasDataLen bool
		if ver == 2 {
			frameID = string(fhdr[0:3])
			fsize = int(fhdr[3])<<16 | int(fhdr[4])<<8 | int(fhdr[5])
		} else {
			frameID = string(fhdr[0:4])
			if ver == 4 {
				fsize = syncsafeUint32(fhdr[4:8])
				hasDataLen = (fhdr[9] & 0x01) != 0
			} else {
				fsize = int(binary.BigEndian.Uint32(fhdr[4:8]))
			}
		}
		pos += fhdrLen
		if fsize <= 0 || fsize > tagSize-pos {
			break
		}
		want := (frameID == "APIC") || (ver == 2 && frameID == "PIC")
		if want && fsize > 16 && fsize <= 10<<20 {
			payload := make([]byte, fsize)
			if _, err := io.ReadFull(f, payload); err != nil {
				break
			}
			if hasDataLen && len(payload) > 4 {
				payload = payload[4:]
			}
			pt, pic := parseID3APIC(payload, ver == 2)
			if len(pic) > 0 {
				if pt == 3 {
					return pic
				}
				if len(fallback) == 0 {
					fallback = pic
				}
			}
		} else {
			if _, err := f.Seek(int64(fsize), io.SeekCurrent); err != nil {
				break
			}
		}
		pos += fsize
	}
	return fallback
}

func extractMP4Picture(path string) []byte {
	f, err := os.Open(path)
	if err != nil {
		return nil
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil {
		return nil
	}
	var found []byte
	var walk func(start, end int64, depth int)
	walk = func(start, end int64, depth int) {
		if depth > 6 || len(found) > 0 {
			return
		}
		pos := start
		hdr := make([]byte, 8)
		for pos+8 <= end && len(found) == 0 {
			if _, err := f.Seek(pos, io.SeekStart); err != nil {
				return
			}
			if _, err := io.ReadFull(f, hdr); err != nil {
				return
			}
			sz := int64(binary.BigEndian.Uint32(hdr[0:4]))
			btype := string(hdr[4:8])
			hsize := int64(8)
			if sz == 1 {
				if pos+16 > end {
					return
				}
				ext := make([]byte, 8)
				if _, err := io.ReadFull(f, ext); err != nil {
					return
				}
				sz = int64(binary.BigEndian.Uint64(ext))
				hsize = 16
			} else if sz == 0 {
				sz = end - pos
			}
			if sz < hsize || pos+sz > end {
				return
			}
			switch btype {
			case "moov", "udta", "ilst":
				walk(pos+hsize, pos+sz, depth+1)
			case "meta":
				walk(pos+hsize+4, pos+sz, depth+1)
			case "covr":
				dpos := pos + hsize
				if dpos+16 < pos+sz {
					if _, err := f.Seek(dpos, io.SeekStart); err == nil {
						dh := make([]byte, 8)
						if _, err := io.ReadFull(f, dh); err == nil && string(dh[4:8]) == "data" {
							dsz := int64(binary.BigEndian.Uint32(dh[0:4]))
							if dsz > 16 && dsz < 4<<20 && dpos+dsz <= pos+sz {
								if _, err := f.Seek(dpos+16, io.SeekStart); err == nil {
									buf := make([]byte, dsz-16)
									if _, err := io.ReadFull(f, buf); err == nil {
										found = buf
									}
								}
							}
						}
					}
				}
			}
			pos += sz
		}
	}
	walk(0, fi.Size(), 0)
	return found
}

func renderLocalPlayerCover(cacheDir, id, audioPath string) (CoverResult, error) {
	key := safeCoverKey(id)
	dir := filepath.Join(cacheDir, "covers")
	fullPath := filepath.Join(dir, key+".full.bgra")
	dotPath := filepath.Join(dir, key+".dot.bgra")
	metaPath := filepath.Join(dir, key+".meta")

	if fi1, e1 := os.Stat(fullPath); e1 == nil && fi1.Size() == coverFullSize*coverFullSize*4 {
		if fi2, e2 := os.Stat(dotPath); e2 == nil && fi2.Size() == coverDotSize*coverDotSize*4 {
			if wash, acc, ok := readCoverMeta(metaPath); ok {
				return CoverResult{FullPath: fullPath, DotPath: dotPath, WashHex: wash, AccentHex: acc}, nil
			}
		}
	}
	img, err := findLocalCoverImage(audioPath)
	if err != nil {
		return CoverResult{}, err
	}
	fullBuf, washHex, accentHex := renderFullPlayerBGRA(img, coverFullSize)
	dotBuf, _ := renderCircularBGRA(img, coverDotSize)
	if err := writeAtomic(fullPath, fullBuf); err != nil {
		return CoverResult{}, err
	}
	if err := writeAtomic(dotPath, dotBuf); err != nil {
		return CoverResult{}, err
	}
	_ = writeAtomic(metaPath, []byte(washHex+" "+accentHex+"\n"))
	return CoverResult{FullPath: fullPath, DotPath: dotPath, WashHex: washHex, AccentHex: accentHex}, nil
}

func renderLocalThumb(cacheDir, rawKey, audioPath string, needMid bool) (CoverResult, error) {
	key := safeCoverKey(rawKey)
	dir := filepath.Join(cacheDir, "covers")
	thumbPath := filepath.Join(dir, key+".thumb.bgra")
	midPath := filepath.Join(dir, key+".mid.bgra")
	metaPath := filepath.Join(dir, key+".meta")

	thumbOK := false
	if fi, err := os.Stat(thumbPath); err == nil && fi.Size() == coverThumbSz*coverThumbSz*4 {
		thumbOK = true
	}
	midOK := !needMid
	if needMid {
		if fi, err := os.Stat(midPath); err == nil && fi.Size() == coverMidSize*coverMidSize*4 {
			midOK = true
		}
	}
	if thumbOK && midOK {
		if wash, acc, ok := readCoverMeta(metaPath); ok {
			res := CoverResult{ThumbPath: thumbPath, WashHex: wash, AccentHex: acc}
			if needMid {
				res.MidPath = midPath
			}
			return res, nil
		}
	}
	img, err := findLocalCoverImage(audioPath)
	if err != nil {
		return CoverResult{}, err
	}
	thumbBuf, washHex, accentHex := renderRoundedSquareBGRA(img, coverThumbSz, 8.0)
	if err := writeAtomic(thumbPath, thumbBuf); err != nil {
		return CoverResult{}, err
	}
	res := CoverResult{ThumbPath: thumbPath, WashHex: washHex, AccentHex: accentHex}
	if needMid {
		midBuf, w2, a2 := renderRoundedSquareBGRA(img, coverMidSize, 14.0)
		washHex, accentHex = w2, a2
		if err := writeAtomic(midPath, midBuf); err == nil {
			res.MidPath = midPath
		}
		res.WashHex = washHex
		res.AccentHex = accentHex
	}
	_ = writeAtomic(metaPath, []byte(washHex+" "+accentHex+"\n"))
	return res, nil
}

func parseEmbeddedLyricsText(raw string) ([]LyricLine, bool) {
	raw = strings.TrimSpace(strings.ReplaceAll(raw, "\r\n", "\n"))
	raw = strings.ReplaceAll(raw, "\r", "\n")
	if raw == "" {
		return nil, false
	}
	if lines := parseLRC(raw); len(lines) > 0 {
		return lines, true
	}
	var out []LyricLine
	for _, line := range strings.Split(raw, "\n") {
		txt := strings.TrimSpace(line)
		if txt == "" {
			continue
		}
		out = append(out, LyricLine{TimeMS: 0, Text: txt})
		if len(out) >= 160 {
			break
		}
	}
	if len(out) > 0 {
		return out, false
	}
	return nil, false
}

func extractFLACLyrics(path string) string {
	f, err := os.Open(path)
	if err != nil {
		return ""
	}
	defer f.Close()
	hdr := make([]byte, 4)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr) != "fLaC" {
		return ""
	}
	for i := 0; i < 64; i++ {
		if _, err := io.ReadFull(f, hdr); err != nil {
			break
		}
		isLast := (hdr[0] & 0x80) != 0
		btype := hdr[0] & 0x7F
		blen := (int(hdr[1]) << 16) | (int(hdr[2]) << 8) | int(hdr[3])
		if blen < 0 || blen > 4<<20 {
			break
		}
		if btype == 4 && blen > 8 && blen <= 256<<10 { // VORBIS_COMMENT
			data := make([]byte, blen)
			if _, err := io.ReadFull(f, data); err != nil {
				break
			}
			pos := uint64(0)
			total := uint64(len(data))
			vendorLen := uint64(binary.LittleEndian.Uint32(data[pos : pos+4]))
			pos += 4
			if vendorLen > total-pos {
				break
			}
			pos += vendorLen
			if total-pos < 4 {
				break
			}
			count := uint64(binary.LittleEndian.Uint32(data[pos : pos+4]))
			pos += 4
			fallback := ""
			for c := uint64(0); c < count && c < 300; c++ {
				if total-pos < 4 {
					break
				}
				clen := uint64(binary.LittleEndian.Uint32(data[pos : pos+4]))
				pos += 4
				if clen > total-pos {
					break
				}
				entry := string(data[pos : pos+clen])
				pos += clen
				eq := strings.IndexByte(entry, '=')
				if eq <= 0 {
					continue
				}
				k := strings.ToUpper(entry[:eq])
				v := strings.TrimSpace(entry[eq+1:])
				if v == "" {
					continue
				}
				if k == "SYNCEDLYRICS" {
					return v
				}
				if k == "LYRICS" {
					if strings.Contains(v, "[") && strings.Contains(v, "]") {
						return v
					}
					if fallback == "" {
						fallback = v
					}
				} else if k == "UNSYNCEDLYRICS" && fallback == "" {
					fallback = v
				}
			}
			if fallback != "" {
				return fallback
			}
		} else {
			if _, err := f.Seek(int64(blen), io.SeekCurrent); err != nil {
				break
			}
		}
		if isLast {
			break
		}
	}
	return ""
}

func decodeID3USLT(raw []byte) string {
	// USLT: [encoding(1)] [lang(3)] [desc(null-term)] [lyrics text]
	if len(raw) <= 4 {
		return ""
	}
	enc := raw[0]
	body := raw[4:]
	if enc == 1 || enc == 2 {
		// Find double-null terminator for UTF-16 description
		idx := -1
		for i := 0; i+1 < len(body); i += 2 {
			if body[i] == 0 && body[i+1] == 0 {
				idx = i + 2
				break
			}
		}
		if idx < 0 || idx >= len(body) {
			return ""
		}
		text := make([]byte, 0, len(body[idx:])+1)
		text = append(text, enc)
		text = append(text, body[idx:]...)
		return decodeID3Text(text)
	}
	idx := 0
	for idx < len(body) && body[idx] != 0 {
		idx++
	}
	if idx >= len(body)-1 {
		return ""
	}
	return strings.TrimSpace(strings.TrimRight(string(body[idx+1:]), "\x00"))
}

func extractID3Lyrics(path string) string {
	f, err := os.Open(path)
	if err != nil {
		return ""
	}
	defer f.Close()
	hdr := make([]byte, 10)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr[0:3]) != "ID3" {
		return ""
	}
	ver := hdr[3]
	if ver != 3 && ver != 4 {
		return ""
	}
	flags := hdr[5]
	tagSize := syncsafeUint32(hdr[6:10])
	if tagSize <= 0 || tagSize > 16<<20 {
		return ""
	}
	pos := 0
	if (flags & 0x40) != 0 {
		adv, ok := skipID3ExtHeader(f, ver, tagSize)
		if !ok {
			return ""
		}
		pos += adv
	}
	fhdr := make([]byte, 10)
	for frames := 0; frames < 128 && pos+10 <= tagSize; frames++ {
		if _, err := io.ReadFull(f, fhdr); err != nil || fhdr[0] == 0 {
			break
		}
		frameID := string(fhdr[0:4])
		var fsize int
		if ver == 4 {
			fsize = syncsafeUint32(fhdr[4:8])
		} else {
			fsize = int(binary.BigEndian.Uint32(fhdr[4:8]))
		}
		pos += 10
		if fsize <= 0 || fsize > tagSize-pos {
			break
		}
		if frameID == "USLT" && fsize <= 128<<10 {
			payload := make([]byte, fsize)
			if _, err := io.ReadFull(f, payload); err != nil {
				break
			}
			if ver == 4 && (fhdr[9]&0x01) != 0 && len(payload) > 4 {
				payload = payload[4:]
			}
			if txt := decodeID3USLT(payload); txt != "" {
				return txt
			}
		} else {
			if _, err := f.Seek(int64(fsize), io.SeekCurrent); err != nil {
				break
			}
		}
		pos += fsize
	}
	return ""
}

func extractMP4Lyrics(path string) string {
	f, err := os.Open(path)
	if err != nil {
		return ""
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil || fi.Size() < 16 {
		return ""
	}
	var out string
	var walk func(start, end int64, depth int)
	walk = func(start, end int64, depth int) {
		if depth > 6 || out != "" {
			return
		}
		pos := start
		hdr := make([]byte, 8)
		for pos+8 <= end && out == "" {
			if _, err := f.Seek(pos, io.SeekStart); err != nil {
				return
			}
			if _, err := io.ReadFull(f, hdr); err != nil {
				return
			}
			sz := int64(binary.BigEndian.Uint32(hdr[0:4]))
			btype := string(hdr[4:8])
			hdrLen := int64(8)
			if sz == 1 && pos+16 <= end {
				ext := make([]byte, 8)
				if _, err := io.ReadFull(f, ext); err != nil {
					return
				}
				sz = int64(binary.BigEndian.Uint64(ext))
				hdrLen = 16
			} else if sz == 0 {
				sz = end - pos
			}
			if sz < hdrLen || pos+sz > end {
				return
			}
			bodyStart := pos + hdrLen
			bodyEnd := pos + sz
			switch btype {
			case "moov", "udta", "ilst":
				walk(bodyStart, bodyEnd, depth+1)
			case "meta":
				walk(bodyStart+4, bodyEnd, depth+1)
			case "\xa9lyr":
				if txt := readMP4DataStringMax(f, bodyStart, bodyEnd, 64<<10); txt != "" {
					out = txt
				}
			}
			pos = bodyEnd
		}
	}
	walk(0, fi.Size(), 0)
	return out
}

func readLocalLRC(audioPath string) ([]LyricLine, bool) {
	if audioPath == "" {
		return nil, false
	}
	base := strings.TrimSuffix(audioPath, filepath.Ext(audioPath))
	for _, cand := range []string{base + ".lrc", base + ".LRC"} {
		if raw, err := os.ReadFile(cand); err == nil && len(raw) > 0 {
			if lines := parseLRC(string(raw)); len(lines) > 0 {
				return lines, true
			}
		}
	}
	ext := strings.ToLower(filepath.Ext(audioPath))
	var emb string
	switch ext {
	case ".flac":
		emb = extractFLACLyrics(audioPath)
	case ".mp3":
		emb = extractID3Lyrics(audioPath)
	case ".m4a", ".mp4", ".aac":
		emb = extractMP4Lyrics(audioPath)
		if emb == "" {
			emb = extractID3Lyrics(audioPath)
		}
	}
	if emb != "" {
		return parseEmbeddedLyricsText(emb)
	}
	return nil, false
}
