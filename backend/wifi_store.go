package main

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

const profileDir = "/tmp/sdcard/bitdisc_profile"

func isValidHexSSID(s string) bool {
	if len(s) == 0 || len(s) > 64 || len(s)%2 != 0 {
		return false
	}
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
			return false
		}
	}
	return true
}

func pbkdf2SHA1(password, salt []byte, iter, keyLen int) []byte {
	hashLen := sha1.Size
	numBlocks := (keyLen + hashLen - 1) / hashLen
	var dk []byte
	var intBuf [4]byte

	for block := 1; block <= numBlocks; block++ {
		intBuf[0] = byte(block >> 24)
		intBuf[1] = byte(block >> 16)
		intBuf[2] = byte(block >> 8)
		intBuf[3] = byte(block)

		mac := hmac.New(sha1.New, password)
		mac.Write(salt)
		mac.Write(intBuf[:])
		u := mac.Sum(nil)
		t := make([]byte, len(u))
		copy(t, u)

		for i := 1; i < iter; i++ {
			mac.Reset()
			mac.Write(u)
			u = mac.Sum(u[:0])
			for j := range t {
				t[j] ^= u[j]
			}
		}
		dk = append(dk, t...)
	}
	return dk[:keyLen]
}

func deriveWPAPSK(ssidHex, passphrase string) (string, error) {
	if !isValidHexSSID(ssidHex) {
		return "", errors.New("invalid ssid hex")
	}
	if len(passphrase) == 64 {
		if _, err := hex.DecodeString(passphrase); err == nil {
			return strings.ToLower(passphrase), nil
		}
	}
	if len(passphrase) < 8 || len(passphrase) > 63 {
		return "", errors.New("passphrase must be 8-63 chars or 64 hex digits")
	}
	ssidBytes, err := hex.DecodeString(ssidHex)
	if err != nil {
		return "", err
	}
	key := pbkdf2SHA1([]byte(passphrase), ssidBytes, 4096, 32)
	return hex.EncodeToString(key), nil
}

func wifiKeyPath(ssidHex string) (string, error) {
	if !isValidHexSSID(ssidHex) {
		return "", errors.New("invalid ssid hex")
	}
	return filepath.Join(profileDir, "wifi-"+ssidHex), nil
}

func handleWifiCLI(flag, ssidHex string) int {
	switch flag {
	case "--derive":
		raw, err := io.ReadAll(io.LimitReader(os.Stdin, 128))
		if err != nil {
			return 1
		}
		pass := strings.TrimRight(string(raw), "\r\n")
		psk, err := deriveWPAPSK(ssidHex, pass)
		if err != nil {
			return 1
		}
		fmt.Print(psk)
		return 0
	case "--remember":
		p, err := wifiKeyPath(ssidHex)
		if err != nil {
			return 1
		}
		raw, err := io.ReadAll(io.LimitReader(os.Stdin, 128))
		if err != nil {
			return 1
		}
		key := strings.TrimSpace(string(raw))
		if len(key) != 64 {
			return 1
		}
		if _, err := hex.DecodeString(key); err != nil {
			return 1
		}
		if err := os.MkdirAll(profileDir, 0700); err != nil {
			return 1
		}
		tmpF, err := os.CreateTemp(profileDir, ".wifi-*.part")
		if err != nil {
			return 1
		}
		tmpPath := tmpF.Name()
		if _, err := tmpF.Write([]byte(key + "\n")); err != nil {
			_ = tmpF.Close()
			_ = os.Remove(tmpPath)
			return 1
		}
		if err := tmpF.Chmod(0600); err != nil {
			_ = tmpF.Close()
			_ = os.Remove(tmpPath)
			return 1
		}
		if err := tmpF.Close(); err != nil {
			_ = os.Remove(tmpPath)
			return 1
		}
		if err := os.Rename(tmpPath, p); err != nil {
			_ = os.Remove(tmpPath)
			return 1
		}
		return 0
	case "--recall":
		p, err := wifiKeyPath(ssidHex)
		if err != nil {
			return 1
		}
		raw, err := os.ReadFile(p)
		if err != nil {
			return 1
		}
		key := strings.TrimSpace(string(raw))
		if len(key) != 64 {
			return 1
		}
		if _, err := hex.DecodeString(key); err != nil {
			return 1
		}
		fmt.Print(key)
		return 0
	case "--forget":
		p, err := wifiKeyPath(ssidHex)
		if err != nil {
			return 1
		}
		if err := os.Remove(p); err != nil && !os.IsNotExist(err) {
			return 1
		}
		return 0
	default:
		return 2
	}
}
