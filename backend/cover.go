package main

import (
	"bytes"
	"crypto/sha1"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"image"
	_ "image/jpeg"
	_ "image/png"
	"io"
	"math"
	"net/http"
	"os"
	"path/filepath"
	"strings"
)

const (
	coverSize     = 136
	coverFullSize = 360
	coverMidSize  = 116
	coverThumbSz  = 52
	coverDotSize  = 44
)

type CoverResult struct {
	FullPath  string
	DotPath   string
	MidPath   string
	ThumbPath string
	WashHex   string
	AccentHex string
}

func safeCoverKey(key string) string {
	if validVideoID.MatchString(key) {
		return key
	}
	h := sha1.Sum([]byte(key))
	return "k_" + hex.EncodeToString(h[:8])
}

func downloadImage(client *http.Client, videoID, thumbURL string) (image.Image, error) {
	var urls []string
	if thumbURL != "" {
		urls = append(urls, thumbURL)
	}
	if validVideoID.MatchString(videoID) {
		urls = append(urls,
			fmt.Sprintf("https://i.ytimg.com/vi/%s/hqdefault.jpg", videoID),
			fmt.Sprintf("https://i.ytimg.com/vi/%s/mqdefault.jpg", videoID),
		)
	}
	for _, u := range urls {
		resp, err := doGet(client, u)
		if err != nil {
			continue
		}
		raw, rerr := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
		resp.Body.Close()
		if resp.StatusCode != http.StatusOK || rerr != nil {
			continue
		}
		decoded, _, derr := image.Decode(bytes.NewReader(raw))
		if derr == nil {
			return decoded, nil
		}
	}
	return nil, errors.New("cover download failed")
}

func readCoverMeta(metaPath string) (washHex, accentHex string, ok bool) {
	raw, err := os.ReadFile(metaPath)
	if err != nil {
		return "", "", false
	}
	fields := strings.Fields(string(raw))
	if len(fields) >= 2 && len(fields[0]) == 6 && len(fields[1]) == 6 {
		return fields[0], fields[1], true
	}
	return "", "", false
}

func writeAtomic(path string, data []byte) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0755); err != nil {
		return err
	}
	f, err := os.CreateTemp(dir, filepath.Base(path)+".*.part")
	if err != nil {
		return err
	}
	tmp := f.Name()
	if _, err := f.Write(data); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

// fetchAndRenderPlayerCover creates Rimakata-style 360x360 full-bleed dark-gradient cover,
// 44x44 circular mini-player dot, and extracts adaptive wash + accent colors.
func fetchAndRenderPlayerCover(client *http.Client, cacheDir, videoID, thumbURL string) (CoverResult, error) {
	key := safeCoverKey(videoID)
	dir := filepath.Join(cacheDir, "covers")
	fullPath := filepath.Join(dir, key+".full3.bgra")
	dotPath := filepath.Join(dir, key+".dot.bgra")
	metaPath := filepath.Join(dir, key+".meta")

	if fi1, e1 := os.Stat(fullPath); e1 == nil && fi1.Size() == coverFullSize*coverFullSize*4 {
		if fi2, e2 := os.Stat(dotPath); e2 == nil && fi2.Size() == coverDotSize*coverDotSize*4 {
			if wash, acc, ok := readCoverMeta(metaPath); ok {
				return CoverResult{FullPath: fullPath, DotPath: dotPath, WashHex: wash, AccentHex: acc}, nil
			}
		}
	}

	img, err := downloadImage(client, videoID, thumbURL)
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

// fetchAndRenderThumb creates Rimakata-style 52x52 rounded row thumbnail (and optional 116x116 detail cover).
func fetchAndRenderThumb(client *http.Client, cacheDir, rawKey, videoID, thumbURL string, needMid bool) (CoverResult, error) {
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

	img, err := downloadImage(client, videoID, thumbURL)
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

func squareCropBounds(src image.Image) (ox, oy, side int) {
	b := src.Bounds()
	sw, sh := b.Dx(), b.Dy()
	cropTop := 0
	cropH := sh
	if sw*3 == sh*4 && sh >= 200 {
		bar := sh / 8
		cropTop = bar
		cropH = sh - 2*bar
	}
	side = cropH
	if sw < side {
		side = sw
	}
	ox = b.Min.X + (sw-side)/2
	oy = b.Min.Y + cropTop + (cropH-side)/2
	return ox, oy, side
}

func sampleBilinear(src image.Image, b image.Rectangle, sx, sy float64) (uint8, uint8, uint8) {
	x0 := int(math.Floor(sx))
	fx := sx - float64(x0)
	if x0 < b.Min.X {
		x0 = b.Min.X
		fx = 0
	}
	x1 := x0 + 1
	if x1 >= b.Max.X {
		x1 = b.Max.X - 1
	}
	y0 := int(math.Floor(sy))
	fy := sy - float64(y0)
	if y0 < b.Min.Y {
		y0 = b.Min.Y
		fy = 0
	}
	y1 := y0 + 1
	if y1 >= b.Max.Y {
		y1 = b.Max.Y - 1
	}
	r00, g00, b00, _ := src.At(x0, y0).RGBA()
	r10, g10, b10, _ := src.At(x1, y0).RGBA()
	r01, g01, b01, _ := src.At(x0, y1).RGBA()
	r11, g11, b11, _ := src.At(x1, y1).RGBA()

	lerp := func(c00, c10, c01, c11 uint32) uint8 {
		top := float64(c00>>8)*(1-fx) + float64(c10>>8)*fx
		bot := float64(c01>>8)*(1-fx) + float64(c11>>8)*fx
		v := top*(1-fy) + bot*fy
		if v < 0 {
			return 0
		}
		if v > 255 {
			return 255
		}
		return uint8(v + 0.5)
	}
	return lerp(r00, r10, r01, r11), lerp(g00, g10, g01, g11), lerp(b00, b10, b01, b11)
}

func extractRimakataPalette(sumR, sumG, sumB, sumW float64) (washHex, accentHex string) {
	if sumW < 1e-3 {
		return "1E1E1E", "E8E8E8"
	}
	r := sumR / sumW
	g := sumG / sumW
	b := sumB / sumW

	// Wash: Rimakata's rich dark background behind lyrics & detail header (luma ~0.17)
	luma := 0.2126*r + 0.7152*g + 0.0722*b
	wr, wg, wb := r, g, b
	if luma > 0.01 {
		scale := 0.17 / luma
		if scale > 1.0 {
			scale = math.Min(scale, 1.8)
		}
		wr = math.Min(0.48, wr*scale)
		wg = math.Min(0.48, wg*scale)
		wb = math.Min(0.48, wb*scale)
	}
	if wr+wg+wb < 0.18 {
		wr, wg, wb = 0.23, 0.05, 0.13
	}
	washHex = fmt.Sprintf("%02X%02X%02X",
		uint8(math.Round(wr*255)),
		uint8(math.Round(wg*255)),
		uint8(math.Round(wb*255)))
	accentHex = pickReadableAccent(sumR, sumG, sumB, sumW)
	return washHex, accentHex
}

func rimakataSmooth(from, to, v float64) float64 {
	t := (v - from) / (to - from)
	if t < 0 {
		t = 0
	} else if t > 1 {
		t = 1
	}
	return t * t * (3 - 2*t)
}

func rimakataHSL(h, s, l float64) (uint8, uint8, uint8) {
	shifts := [3]float64{0, 8, 4}
	var rgb [3]uint8
	a := s * math.Min(l, 1-l)
	for i, sh := range shifts {
		k := math.Mod(sh+h/30.0, 12.0)
		m := math.Min(math.Min(k-3.0, 9.0-k), 1.0)
		if m < -1.0 {
			m = -1.0
		}
		v := math.Round(255.0 * (l - a*m))
		if v < 0 {
			v = 0
		} else if v > 255 {
			v = 255
		}
		rgb[i] = uint8(v)
	}
	return rgb[0], rgb[1], rgb[2]
}

// renderFullPlayerBGRA renders Rimakata's exact FADE_SCREEN 360x360 Now Playing background.
func renderFullPlayerBGRA(src image.Image, size int) ([]byte, string, string) {
	b := src.Bounds()
	ox, oy, side := squareCropBounds(src)
	out := make([]byte, size*size*4)

	var sumR, sumG, sumB, sumW float64
	var weight [24]float64
	total := 0.0
	pixels := 0
	// First pass: color sample matching Rimakata palette_from + wash/accent extraction
	for y := 0; y < size; y += 6 {
		sy := float64(oy) + (float64(y)+0.5)*float64(side)/float64(size) - 0.5
		for x := 0; x < size; x += 6 {
			sx := float64(ox) + (float64(x)+0.5)*float64(side)/float64(size) - 0.5
			r, g, bl := sampleBilinear(src, b, sx, sy)
			rf, gf, bf := float64(r)/255.0, float64(g)/255.0, float64(bl)/255.0
			mx := math.Max(rf, math.Max(gf, bf))
			mn := math.Min(rf, math.Min(gf, bf))
			d := mx - mn
			pixels++
			if d >= 0.08 {
				l := (mx + mn) * 0.5
				s := d / (1.0 - math.Abs(2.0*l-1.0) + 1e-9)
				var h float64
				if mx == rf {
					h = math.Mod((gf-bf)/d+6.0, 6.0)
				} else if mx == gf {
					h = (bf-rf)/d + 2.0
				} else {
					h = (rf-gf)/d + 4.0
				}
				k := int(h*4.0) % 24
				w := s * (1.0 - math.Abs(2.0*l-1.0))
				weight[k] += w
				total += w
			}
			sat := 0.0
			if mx > 0.05 {
				sat = d / mx
			}
			if sat > 0.18 && mx > 0.18 {
				w := sat*sat*mx + 0.05
				sumR += rf * w
				sumG += gf * w
				sumB += bf * w
				sumW += w
			}
		}
	}
	washHex, accentHex := extractRimakataPalette(sumR, sumG, sumB, sumW)
	best := 0
	for k := 1; k < 24; k++ {
		if weight[k] > weight[best] {
			best = k
		}
	}
	grey := pixels > 0 && total < float64(pixels)*0.02
	hue := float64(best)*15.0 + 7.5
	sat := 1.0
	if grey {
		sat = 0.06
	}
	gr8, gg8, gb8 := rimakataHSL(hue, 0.55*sat, 0.09)
	gr, gg, gb := uint32(gr8), uint32(gg8), uint32(gb8)

	for y := 0; y < size; y++ {
		sy := float64(oy) + (float64(y)+0.5)*float64(side)/float64(size) - 0.5
		top := 0.58 * (1.0 - rimakataSmooth(0, 95, float64(y)))
		bot := 0.84 * rimakataSmooth(30, 195, float64(y))
		t := math.Max(0.32, math.Max(top, bot))
		k := uint32(t * 256.0)
		inv := 256 - k
		for x := 0; x < size; x++ {
			sx := float64(ox) + (float64(x)+0.5)*float64(side)/float64(size) - 0.5
			r, g, bl := sampleBilinear(src, b, sx, sy)
			rr := (uint32(r)*inv + gr*k) >> 8
			rg := (uint32(g)*inv + gg*k) >> 8
			rb := (uint32(bl)*inv + gb*k) >> 8
			off := (y*size + x) * 4
			pixel := uint32(0xFF)<<24 | rr<<16 | rg<<8 | rb
			binary.LittleEndian.PutUint32(out[off:off+4], pixel)
		}
	}
	return out, washHex, accentHex
}

func renderRoundedSquareBGRA(src image.Image, size int, cornerR float64) ([]byte, string, string) {
	b := src.Bounds()
	ox, oy, side := squareCropBounds(src)
	out := make([]byte, size*size*4)
	half := float64(size) / 2.0
	inner := half - cornerR

	var sumR, sumG, sumB, sumW float64
	for y := 0; y < size; y++ {
		sy := float64(oy) + (float64(y)+0.5)*float64(side)/float64(size) - 0.5
		dy := math.Abs(float64(y)+0.5-half) - inner
		for x := 0; x < size; x++ {
			sx := float64(ox) + (float64(x)+0.5)*float64(side)/float64(size) - 0.5
			r, g, bl := sampleBilinear(src, b, sx, sy)
			dx := math.Abs(float64(x)+0.5-half) - inner
			var a uint8 = 255
			if dx > 0 && dy > 0 {
				dist := math.Hypot(dx, dy)
				if dist > cornerR+0.5 {
					a = 0
				} else if dist > cornerR-0.5 {
					a = uint8(math.Round((cornerR + 0.5 - dist) * 255.0))
				}
			}
			if a == 255 {
				rf, gf, bf := float64(r)/255.0, float64(g)/255.0, float64(bl)/255.0
				mx := math.Max(rf, math.Max(gf, bf))
				mn := math.Min(rf, math.Min(gf, bf))
				sat := 0.0
				if mx > 0.05 {
					sat = (mx - mn) / mx
				}
				if sat > 0.2 && mx > 0.2 {
					w := sat * sat * mx
					sumR += rf * w
					sumG += gf * w
					sumB += bf * w
					sumW += w
				}
			}
			off := (y*size + x) * 4
			pixel := uint32(a)<<24 | uint32(r)<<16 | uint32(g)<<8 | uint32(bl)
			binary.LittleEndian.PutUint32(out[off:off+4], pixel)
		}
	}
	washHex, accentHex := extractRimakataPalette(sumR, sumG, sumB, sumW)
	return out, washHex, accentHex
}

// renderCircularBGRA center-crops, scales to size x size, applies an anti-aliased circular mask,
// outputs LVGL 32-bit BGRA pixels, and extracts a high-contrast accent hex.
func renderCircularBGRA(src image.Image, size int) ([]byte, string) {
	b := src.Bounds()
	ox, oy, side := squareCropBounds(src)
	out := make([]byte, size*size*4)
	half := float64(size) / 2.0
	rad := half - 0.8

	var sumR, sumG, sumB, sumW float64
	for y := 0; y < size; y++ {
		sy := float64(oy) + (float64(y)+0.5)*float64(side)/float64(size) - 0.5
		for x := 0; x < size; x++ {
			sx := float64(ox) + (float64(x)+0.5)*float64(side)/float64(size) - 0.5
			r, g, bl := sampleBilinear(src, b, sx, sy)
			dx := float64(x) + 0.5 - half
			dy := float64(y) + 0.5 - half
			dist := math.Hypot(dx, dy)
			var a uint8 = 255
			if dist > rad+0.5 {
				a = 0
			} else if dist > rad-0.5 {
				a = uint8(math.Round((rad + 0.5 - dist) * 255.0))
			}
			if a == 255 {
				rf, gf, bf := float64(r)/255.0, float64(g)/255.0, float64(bl)/255.0
				mx := math.Max(rf, math.Max(gf, bf))
				mn := math.Min(rf, math.Min(gf, bf))
				sat := 0.0
				if mx > 0.05 {
					sat = (mx - mn) / mx
				}
				if sat > 0.25 && mx > 0.25 {
					w := sat * sat * mx
					sumR += rf * w
					sumG += gf * w
					sumB += bf * w
					sumW += w
				}
			}
			off := (y*size + x) * 4
			pixel := uint32(a)<<24 | uint32(r)<<16 | uint32(g)<<8 | uint32(bl)
			binary.LittleEndian.PutUint32(out[off:off+4], pixel)
		}
	}
	return out, pickReadableAccent(sumR, sumG, sumB, sumW)
}

func pickReadableAccent(sumR, sumG, sumB, sumW float64) string {
	if sumW < 1e-3 {
		return "FF86A5"
	}
	r := sumR / sumW
	g := sumG / sumW
	b := sumB / sumW

	luma := 0.2126*r + 0.7152*g + 0.0722*b
	if luma < 0.48 && luma > 0.01 {
		scale := 0.54 / luma
		r = math.Min(1.0, r*scale)
		g = math.Min(1.0, g*scale)
		b = math.Min(1.0, b*scale)
	}
	return fmt.Sprintf("%02X%02X%02X",
		uint8(math.Round(r*255)),
		uint8(math.Round(g*255)),
		uint8(math.Round(b*255)))
}
