package main

import (
	"context"
	"crypto/tls"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

var errDNSAllFailed = errors.New("all dns resolvers timed out")

type dohEndpoint struct {
	ipAddr string
	host   string
	path   string
	scheme string
}

type dnsCacheEntry struct {
	ips     []string
	expires time.Time
}

type smartResolver struct {
	mu           sync.Mutex
	cache        map[string]dnsCacheEntry
	tlsCfg       *tls.Config
	nameservers  func() []string
	dohEndpoints []dohEndpoint
	udpTimeout   time.Duration
	tcpTimeout   time.Duration
	dohTimeout   time.Duration
	cacheTTL     time.Duration
}

func parseResolvConf(content string) []string {
	var out []string
	seen := make(map[string]bool)
	for _, line := range strings.Split(content, "\n") {
		if idx := strings.IndexByte(line, '#'); idx >= 0 {
			line = line[:idx]
		}
		fields := strings.Fields(line)
		if len(fields) < 2 || fields[0] != "nameserver" {
			continue
		}
		ip := net.ParseIP(strings.TrimSpace(fields[1]))
		if ip == nil {
			continue
		}
		ip4 := ip.To4()
		if ip4 == nil || ip4.IsLoopback() || ip4.IsUnspecified() {
			continue
		}
		addr := net.JoinHostPort(ip4.String(), "53")
		if !seen[addr] {
			seen[addr] = true
			out = append(out, addr)
		}
	}
	return out
}

func parseProcNetRouteGateway(content string) string {
	for i, line := range strings.Split(content, "\n") {
		if i == 0 {
			continue
		}
		fields := strings.Fields(line)
		if len(fields) < 4 {
			continue
		}
		if fields[1] != "00000000" || fields[2] == "00000000" {
			continue
		}
		flags, err := strconv.ParseUint(fields[3], 16, 32)
		if err != nil || (flags&0x3) != 0x3 {
			continue
		}
		val, err := strconv.ParseUint(fields[2], 16, 32)
		if err != nil {
			continue
		}
		var b [4]byte
		binary.NativeEndian.PutUint32(b[:], uint32(val))
		ip := net.IPv4(b[0], b[1], b[2], b[3])
		if ip.IsLoopback() || ip.IsUnspecified() {
			continue
		}
		return net.JoinHostPort(ip.String(), "53")
	}
	return ""
}

func readResolvNameservers() []string {
	var servers []string
	seen := make(map[string]bool)
	add := func(addr string) {
		if addr != "" && !seen[addr] {
			seen[addr] = true
			servers = append(servers, addr)
		}
	}

	for _, p := range []string{"/etc/resolv.conf", "/tmp/resolv.conf", "/var/run/resolv.conf"} {
		if raw, err := os.ReadFile(p); err == nil {
			for _, addr := range parseResolvConf(string(raw)) {
				add(addr)
			}
		}
	}
	if raw, err := os.ReadFile("/proc/net/route"); err == nil {
		add(parseProcNetRouteGateway(string(raw)))
	}
	add("8.8.8.8:53")
	add("1.1.1.1:53")
	add("9.9.9.9:53")
	return servers
}

func newSmartResolver(tlsCfg *tls.Config) *smartResolver {
	return &smartResolver{
		cache:       make(map[string]dnsCacheEntry),
		tlsCfg:      tlsCfg,
		nameservers: readResolvNameservers,
		dohEndpoints: []dohEndpoint{
			{ipAddr: "8.8.8.8:443", host: "dns.google", path: "/resolve", scheme: "https"},
			{ipAddr: "1.1.1.1:443", host: "cloudflare-dns.com", path: "/dns-query", scheme: "https"},
			{ipAddr: "1.0.0.1:443", host: "cloudflare-dns.com", path: "/dns-query", scheme: "https"},
			{ipAddr: "223.5.5.5:443", host: "dns.alidns.com", path: "/resolve", scheme: "https"},
			{ipAddr: "8.8.4.4:443", host: "dns.google", path: "/resolve", scheme: "https"},
		},
		udpTimeout: 2500 * time.Millisecond,
		tcpTimeout: 3500 * time.Millisecond,
		dohTimeout: 6 * time.Second,
		cacheTTL:   5 * time.Minute,
	}
}

func (r *smartResolver) getCached(host string) ([]string, bool) {
	key := strings.ToLower(host)
	r.mu.Lock()
	defer r.mu.Unlock()
	ent, ok := r.cache[key]
	if !ok || time.Now().After(ent.expires) || len(ent.ips) == 0 {
		return nil, false
	}
	out := make([]string, len(ent.ips))
	copy(out, ent.ips)
	return out, true
}

func (r *smartResolver) putCached(host string, ips []string) {
	if len(ips) == 0 {
		return
	}
	key := strings.ToLower(host)
	cp := make([]string, len(ips))
	copy(cp, ips)
	r.mu.Lock()
	r.cache[key] = dnsCacheEntry{
		ips:     cp,
		expires: time.Now().Add(r.cacheTTL),
	}
	r.mu.Unlock()
}

func (r *smartResolver) invalidate(host string) {
	key := strings.ToLower(host)
	r.mu.Lock()
	delete(r.cache, key)
	r.mu.Unlock()
}

func (r *smartResolver) lookupWithServers(ctx context.Context, proto string, servers []string, host string, timeout time.Duration) ([]string, error) {
	if len(servers) == 0 {
		return nil, errors.New("no dns servers")
	}
	qctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()

	type result struct {
		ips []string
		err error
	}
	ch := make(chan result, len(servers))
	for _, ns := range servers {
		ns := ns
		go func() {
			res := &net.Resolver{
				PreferGo: true,
				Dial: func(dctx context.Context, _, _ string) (net.Conn, error) {
					d := net.Dialer{Timeout: timeout}
					return d.DialContext(dctx, proto, ns)
				},
			}
			addrs, err := res.LookupIP(qctx, "ip4", host)
			if err != nil {
				ch <- result{err: err}
				return
			}
			var ips []string
			seen := make(map[string]bool)
			for _, ip := range addrs {
				if v4 := ip.To4(); v4 != nil {
					s := v4.String()
					if !seen[s] {
						seen[s] = true
						ips = append(ips, s)
					}
				}
			}
			if len(ips) == 0 {
				ch <- result{err: errors.New("no ipv4 records")}
				return
			}
			ch <- result{ips: ips}
		}()
	}

	var lastErr error
	for i := 0; i < len(servers); i++ {
		select {
		case item := <-ch:
			if len(item.ips) > 0 {
				cancel()
				return item.ips, nil
			}
			if item.err != nil {
				lastErr = item.err
			}
		case <-qctx.Done():
			if lastErr == nil {
				lastErr = qctx.Err()
			}
			return nil, lastErr
		}
	}
	if lastErr == nil {
		lastErr = errors.New("dns lookup failed")
	}
	return nil, lastErr
}

func (r *smartResolver) queryDoHEndpoint(ctx context.Context, ep dohEndpoint, host string, timeout time.Duration) ([]string, error) {
	tr := &http.Transport{
		TLSClientConfig: r.tlsCfg,
		DialContext: func(dctx context.Context, _, _ string) (net.Conn, error) {
			d := net.Dialer{Timeout: timeout}
			return d.DialContext(dctx, "tcp4", ep.ipAddr)
		},
		DisableKeepAlives: true,
	}
	defer tr.CloseIdleConnections()

	client := &http.Client{Transport: tr, Timeout: timeout}
	scheme := ep.scheme
	if scheme == "" {
		scheme = "https"
	}
	u := fmt.Sprintf("%s://%s%s?name=%s&type=A", scheme, ep.host, ep.path, url.QueryEscape(host))
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, u, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("Accept", "application/dns-json")
	req.Header.Set("User-Agent", "BitDisc/0.1")

	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("doh HTTP %d", resp.StatusCode)
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 64<<10))
	if err != nil {
		return nil, err
	}
	var payload struct {
		Status int `json:"Status"`
		Answer []struct {
			Type int    `json:"type"`
			Data string `json:"data"`
		} `json:"Answer"`
	}
	if err := json.Unmarshal(raw, &payload); err != nil {
		return nil, err
	}
	if payload.Status != 0 {
		return nil, fmt.Errorf("doh status %d", payload.Status)
	}
	var ips []string
	seen := make(map[string]bool)
	for _, ans := range payload.Answer {
		if ans.Type != 1 {
			continue
		}
		if ip := net.ParseIP(strings.TrimSpace(ans.Data)); ip != nil {
			if v4 := ip.To4(); v4 != nil {
				s := v4.String()
				if !seen[s] {
					seen[s] = true
					ips = append(ips, s)
				}
			}
		}
	}
	if len(ips) == 0 {
		return nil, errors.New("doh empty A answer")
	}
	return ips, nil
}

func (r *smartResolver) lookupDoH(ctx context.Context, host string) ([]string, error) {
	if len(r.dohEndpoints) == 0 {
		return nil, errors.New("no doh endpoints")
	}
	qctx, cancel := context.WithTimeout(ctx, r.dohTimeout)
	defer cancel()

	type result struct {
		ips []string
		err error
	}
	ch := make(chan result, len(r.dohEndpoints))
	for _, ep := range r.dohEndpoints {
		ep := ep
		go func() {
			ips, err := r.queryDoHEndpoint(qctx, ep, host, r.dohTimeout)
			ch <- result{ips: ips, err: err}
		}()
	}

	var lastErr error
	for i := 0; i < len(r.dohEndpoints); i++ {
		select {
		case item := <-ch:
			if len(item.ips) > 0 {
				cancel()
				return item.ips, nil
			}
			if item.err != nil {
				lastErr = item.err
			}
		case <-qctx.Done():
			if lastErr == nil {
				lastErr = qctx.Err()
			}
			return nil, lastErr
		}
	}
	if lastErr == nil {
		lastErr = errors.New("doh lookup failed")
	}
	return nil, lastErr
}

func (r *smartResolver) ResolveIPv4(ctx context.Context, host string) ([]string, error) {
	host = strings.TrimSpace(host)
	if ip := net.ParseIP(host); ip != nil {
		return []string{ip.String()}, nil
	}
	if ips, ok := r.getCached(host); ok {
		return ips, nil
	}

	servers := r.nameservers()
	ips, udpErr := r.lookupWithServers(ctx, "udp4", servers, host, r.udpTimeout)
	if udpErr == nil && len(ips) > 0 {
		r.putCached(host, ips)
		return ips, nil
	}

	if ctx.Err() == nil {
		type fallbackRes struct {
			via string
			ips []string
			err error
		}
		ch := make(chan fallbackRes, 2)
		fctx, fcancel := context.WithCancel(ctx)
		defer fcancel()
		go func() {
			ips, err := r.lookupWithServers(fctx, "tcp4", servers, host, r.tcpTimeout)
			ch <- fallbackRes{via: "tcp4", ips: ips, err: err}
		}()
		go func() {
			ips, err := r.lookupDoH(fctx, host)
			ch <- fallbackRes{via: "DoH", ips: ips, err: err}
		}()
		var tcpErr, dohErr error
		for i := 0; i < 2; i++ {
			res := <-ch
			if res.err == nil && len(res.ips) > 0 {
				fcancel()
				logEvent("dns %s resolved via %s (%s) after udp err=%v", host, res.via, res.ips[0], udpErr)
				r.putCached(host, res.ips)
				return res.ips, nil
			}
			if res.via == "tcp4" {
				tcpErr = res.err
			} else {
				dohErr = res.err
			}
		}
		logEvent("dns %s failed servers=%v udp=%v tcp=%v doh=%v", host, servers, udpErr, tcpErr, dohErr)
	}
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}

	return nil, fmt.Errorf("lookup %s: %w (check Wi-Fi/internet)", host, errDNSAllFailed)
}

func (r *smartResolver) DialContext(ctx context.Context, _, address string) (net.Conn, error) {
	host, port, err := net.SplitHostPort(address)
	if err != nil {
		return nil, err
	}
	t0 := time.Now()
	ips, err := r.ResolveIPv4(ctx, host)
	if err != nil {
		logEvent("dial %s resolve err=%v after %dms", host, err, time.Since(t0).Milliseconds())
		return nil, err
	}

	d := &net.Dialer{
		Timeout:   8 * time.Second,
		KeepAlive: 30 * time.Second,
	}
	var lastErr error
	limit := len(ips)
	if limit > 3 {
		limit = 3
	}
	for i := 0; i < limit; i++ {
		conn, derr := d.DialContext(ctx, "tcp4", net.JoinHostPort(ips[i], port))
		if derr == nil {
			logEvent("dial %s -> %s ok resolve+dial=%dms", host, ips[i], time.Since(t0).Milliseconds())
			return conn, nil
		}
		logEvent("dial %s -> %s err=%v", host, ips[i], derr)
		lastErr = derr
	}
	if ctx.Err() == nil {
		r.invalidate(host)
	}
	return nil, lastErr
}
