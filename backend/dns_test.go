package main

import (
	"context"
	"encoding/binary"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"
)

func TestParseResolvConf(t *testing.T) {
	raw := `
# comment
search local
nameserver 127.0.0.1
nameserver ::1
nameserver fe80::1
nameserver 192.168.1.1
nameserver 192.168.1.1
nameserver 8.8.8.8 # inline comment
nameserver not-an-ip
`
	got := parseResolvConf(raw)
	want := []string{"192.168.1.1:53", "8.8.8.8:53"}
	if len(got) != len(want) {
		t.Fatalf("got %v, want %v", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("index %d: got %q, want %q", i, got[i], want[i])
		}
	}
}

func TestParseProcNetRouteGateway(t *testing.T) {
	gwBytes := []byte{192, 168, 43, 1}
	gwHex := fmt.Sprintf("%08X", binary.NativeEndian.Uint32(gwBytes))
	sample := "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n" +
		"wlan0\t00000000\t" + gwHex + "\t0003\t0\t0\t0\t00000000\t0\t0\t0\n" +
		"wlan0\t002BA8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"

	got := parseProcNetRouteGateway(sample)
	if got != "192.168.43.1:53" {
		t.Fatalf("got %q, want %q", got, "192.168.43.1:53")
	}
}

// Minimal RFC 1035 UDP DNS mock returning a fixed IPv4 A record for any A query.
func startMockUDPDNS(t *testing.T, answerIP [4]byte) (string, func()) {
	t.Helper()
	pc, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen udp: %v", err)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		buf := make([]byte, 512)
		for {
			n, addr, err := pc.ReadFrom(buf)
			if err != nil {
				return
			}
			if n < 12 {
				continue
			}
			// Find end of QNAME + QTYPE + QCLASS
			pos := 12
			for pos < n && buf[pos] != 0 {
				pos += int(buf[pos]) + 1
			}
			if pos+5 > n {
				continue
			}
			qEnd := pos + 5

			resp := make([]byte, 0, qEnd+16)
			resp = append(resp, buf[0], buf[1]) // ID
			resp = append(resp, 0x81, 0x80)     // QR=1, RD=1, RA=1, NOERROR
			resp = append(resp, 0x00, 0x01)     // QDCOUNT=1
			resp = append(resp, 0x00, 0x01)     // ANCOUNT=1
			resp = append(resp, 0x00, 0x00)     // NSCOUNT=0
			resp = append(resp, 0x00, 0x00)     // ARCOUNT=0
			resp = append(resp, buf[12:qEnd]...)
			// Answer: pointer to offset 12 (0xC00C), TYPE A, CLASS IN, TTL 60, RDLENGTH 4, IPv4
			resp = append(resp, 0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04)
			resp = append(resp, answerIP[0], answerIP[1], answerIP[2], answerIP[3])
			_, _ = pc.WriteTo(resp, addr)
		}
	}()
	return pc.LocalAddr().String(), func() {
		_ = pc.Close()
		<-done
	}
}

// Mock blackhole UDP socket that silently drops every packet (simulates dead/firewalled DNS).
func startBlackholeUDP(t *testing.T) (string, func()) {
	t.Helper()
	pc, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen blackhole udp: %v", err)
	}
	go func() {
		buf := make([]byte, 512)
		for {
			if _, _, err := pc.ReadFrom(buf); err != nil {
				return
			}
		}
	}()
	return pc.LocalAddr().String(), func() { _ = pc.Close() }
}

func TestSmartResolverSkipsDeadUDPNameserver(t *testing.T) {
	deadAddr, closeDead := startBlackholeUDP(t)
	defer closeDead()
	goodAddr, closeGood := startMockUDPDNS(t, [4]byte{142, 250, 190, 78})
	defer closeGood()

	r := newSmartResolver(nil)
	r.nameservers = func() []string { return []string{deadAddr, goodAddr} }
	r.dohEndpoints = nil
	r.udpTimeout = 1500 * time.Millisecond
	r.tcpTimeout = 300 * time.Millisecond

	start := time.Now()
	ips, err := r.ResolveIPv4(context.Background(), "music.youtube.com")
	if err != nil {
		t.Fatalf("expected fallback to second UDP nameserver, got error: %v", err)
	}
	if len(ips) == 0 || ips[0] != "142.250.190.78" {
		t.Fatalf("unexpected ips: %v", ips)
	}
	if time.Since(start) > time.Second {
		t.Fatalf("took too long (%v); should race/fallback quickly", time.Since(start))
	}
}

func TestSmartResolverFallsBackToDoH(t *testing.T) {
	deadAddr, closeDead := startBlackholeUDP(t)
	defer closeDead()

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Query().Get("name") != "music.youtube.com" {
			http.Error(w, "bad name", http.StatusBadRequest)
			return
		}
		w.Header().Set("Content-Type", "application/dns-json")
		_, _ = w.Write([]byte(`{"Status":0,"Answer":[{"name":"music.youtube.com.","type":5,"data":"ytm.l.google.com."},{"name":"ytm.l.google.com.","type":1,"data":"142.250.199.14"}]}`))
	}))
	defer srv.Close()

	r := newSmartResolver(nil)
	r.nameservers = func() []string { return []string{deadAddr} }
	r.udpTimeout = 250 * time.Millisecond
	r.tcpTimeout = 250 * time.Millisecond
	r.dohTimeout = 2 * time.Second
	r.dohEndpoints = []dohEndpoint{{
		ipAddr: srv.Listener.Addr().String(),
		host:   "dns.google",
		path:   "/resolve",
		scheme: "http",
	}}

	ips, err := r.ResolveIPv4(context.Background(), "music.youtube.com")
	if err != nil {
		t.Fatalf("expected DoH fallback to succeed, got error: %v", err)
	}
	if len(ips) != 1 || ips[0] != "142.250.199.14" {
		t.Fatalf("unexpected ips: %v", ips)
	}

	// Second lookup must hit cache even with DoH server closed.
	srv.Close()
	cached, err := r.ResolveIPv4(context.Background(), "music.youtube.com")
	if err != nil || len(cached) != 1 || cached[0] != "142.250.199.14" {
		t.Fatalf("expected cached result, got ips=%v err=%v", cached, err)
	}
}
