import http from 'node:http';
import { spawn, spawnSync } from 'node:child_process';
import { Readable } from 'node:stream';

const VALID_ID = /^[A-Za-z0-9_-]{6,20}$/;

const DEFAULT_PIPED = [
  'https://pipedapi.kavin.rocks',
  'https://api.piped.private.coffee',
  'https://pipedapi.adminforge.de',
];

const DEFAULT_INVIDIOUS = [
  'https://inv.nadeko.net',
  'https://invidious.nerdvpn.de',
  'https://yewtu.be',
];

let cachedYtDlpCmd = null;

function resolveYtDlpCmd() {
  if (cachedYtDlpCmd !== null) return cachedYtDlpCmd;
  for (const cand of [
    { bin: 'yt-dlp', prefix: [] },
    { bin: 'python', prefix: ['-m', 'yt_dlp'] },
    { bin: 'python3', prefix: ['-m', 'yt_dlp'] },
  ]) {
    const res = spawnSync(cand.bin, [...cand.prefix, '--version'], { stdio: 'ignore' });
    if (res.status === 0) {
      cachedYtDlpCmd = cand;
      return cand;
    }
  }
  cachedYtDlpCmd = false;
  return false;
}

export function hasYtDlp() {
  return Boolean(resolveYtDlpCmd());
}

export function extractVideoId(raw = '') {
  if (VALID_ID.test(raw)) return raw;
  const match = raw.match(/[?&]v=([A-Za-z0-9_-]{6,20})/);
  return match ? match[1] : '';
}

function sendJson(res, status, data) {
  const body = JSON.stringify(data);
  res.writeHead(status, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': Buffer.byteLength(body),
  });
  res.end(body);
}

function runYtDlpSearch(query) {
  return new Promise((resolve, reject) => {
    const cmd = resolveYtDlpCmd();
    if (!cmd) return reject(new Error('yt-dlp not available'));
    const child = spawn(
      cmd.bin,
      [...cmd.prefix, '--dump-single-json', '--flat-playlist', '--no-warnings', `ytsearch15:${query}`],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );
    let stdout = '';
    let stderr = '';
    const timer = setTimeout(() => child.kill('SIGKILL'), 20000);
    child.stdout.on('data', (d) => { stdout += d.toString(); });
    child.stderr.on('data', (d) => { stderr += d.toString(); });
    child.on('error', (err) => { clearTimeout(timer); reject(err); });
    child.on('close', (code) => {
      clearTimeout(timer);
      if (code !== 0) return reject(new Error(stderr.trim() || `yt-dlp exit ${code}`));
      try {
        const parsed = JSON.parse(stdout);
        const tracks = (parsed.entries || [])
          .filter((e) => e && VALID_ID.test(e.id || '') && e.title)
          .slice(0, 20)
          .map((e) => ({
            id: e.id,
            title: String(e.title),
            artist: String(e.channel || e.uploader || 'YouTube Music'),
            duration_sec: Math.round(Number(e.duration) || 0),
          }));
        resolve(tracks);
      } catch (err) {
        reject(err);
      }
    });
  });
}

const YT_WEB_UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36';
const YT_VISIONOS_UA = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15';

function parseDurationSec(txt = '') {
  const parts = txt.trim().split(':').map((n) => Number(n));
  if (parts.length < 2 || parts.length > 3 || parts.some((n) => !Number.isFinite(n) || n < 0)) return 0;
  return parts.reduce((acc, n) => acc * 60 + n, 0);
}

async function searchFallback(query, fetchImpl = fetch) {
  try {
    const r = await fetchImpl('https://music.youtube.com/youtubei/v1/search?prettyPrint=false', {
      method: 'POST',
      signal: AbortSignal.timeout(10000),
      headers: { 'Content-Type': 'application/json', Origin: 'https://music.youtube.com', 'User-Agent': YT_WEB_UA },
      body: JSON.stringify({
        context: { client: { clientName: 'WEB_REMIX', clientVersion: '1.20250101.00.00', hl: 'en', gl: 'US' } },
        query,
        params: 'EgWKAQIIAWoKEAkQBRAKEAMQBA%3D%3D',
      }),
    });
    if (r.ok) {
      const data = await r.json();
      const tracks = [];
      const seen = new Set();
      const walk = (node) => {
        if (!node || typeof node !== 'object' || tracks.length >= 20) return;
        if (node.musicResponsiveListItemRenderer) {
          const item = node.musicResponsiveListItemRenderer;
          const cols = item.flexColumns || [];
          const col0 = cols[0]?.musicResponsiveListItemFlexColumnRenderer?.text?.runs || [];
          const col1 = cols[1]?.musicResponsiveListItemFlexColumnRenderer?.text?.runs || [];
          const id = item.playlistItemData?.videoId || col0.find((x) => x.navigationEndpoint?.watchEndpoint?.videoId)?.navigationEndpoint?.watchEndpoint?.videoId || '';
          const title = col0.map((x) => x.text || '').join('').trim();
          const segs = col1.map((x) => x.text || '').join('').split('•').map((s) => s.trim()).filter(Boolean);
          let artist = 'YouTube Music';
          let duration_sec = 0;
          for (const s of segs) {
            const d = parseDurationSec(s);
            if (d > 0) duration_sec = d;
            else if (!/^(song|video)$/i.test(s) && !s.includes('plays') && artist === 'YouTube Music') artist = s;
          }
          if (VALID_ID.test(id) && title && !seen.has(id)) {
            seen.add(id);
            tracks.push({ id, title, artist, duration_sec });
          }
          return;
        }
        if (Array.isArray(node)) node.forEach(walk);
        else Object.values(node).forEach(walk);
      };
      walk(data);
      if (tracks.length > 0) return tracks;
    }
  } catch {
    // fall through to Piped/Invidious
  }
  for (const base of DEFAULT_PIPED) {
    try {
      const r = await fetchImpl(`${base}/search?q=${encodeURIComponent(query)}&filter=music_songs`, {
        signal: AbortSignal.timeout(6000),
      });
      if (!r.ok) continue;
      const data = await r.json();
      const tracks = (data.items || [])
        .map((it) => ({
          id: extractVideoId(it.url || ''),
          title: String(it.title || ''),
          artist: String(it.uploaderName || 'YouTube Music'),
          duration_sec: Math.round(Number(it.duration) || 0),
        }))
        .filter((t) => t.id && t.title)
        .slice(0, 20);
      if (tracks.length > 0) return tracks;
    } catch {
      // try next instance
    }
  }
  for (const base of DEFAULT_INVIDIOUS) {
    try {
      const r = await fetchImpl(`${base}/api/v1/search?q=${encodeURIComponent(query)}&type=video`, {
        signal: AbortSignal.timeout(6000),
      });
      if (!r.ok) continue;
      const items = await r.json();
      const tracks = (Array.isArray(items) ? items : [])
        .filter((it) => VALID_ID.test(it.videoId || '') && it.title)
        .map((it) => ({
          id: it.videoId,
          title: String(it.title),
          artist: String(it.author || 'YouTube Music'),
          duration_sec: Math.round(Number(it.lengthSeconds) || 0),
        }))
        .slice(0, 20);
      if (tracks.length > 0) return tracks;
    } catch {
      // try next instance
    }
  }
  throw new Error('All search upstreams failed');
}

async function resolveFallbackStream(id, fetchImpl = fetch) {
  try {
    const r = await fetchImpl('https://www.youtube.com/youtubei/v1/player?prettyPrint=false', {
      method: 'POST',
      signal: AbortSignal.timeout(10000),
      headers: {
        'Content-Type': 'application/json',
        'User-Agent': YT_VISIONOS_UA,
        'X-YouTube-Client-Name': '101',
        'X-YouTube-Client-Version': '1.02',
      },
      body: JSON.stringify({
        context: {
          client: {
            clientName: 'VISIONOS',
            clientVersion: '1.02',
            deviceMake: 'Apple',
            deviceModel: 'RealityDevice17,1',
            userAgent: YT_VISIONOS_UA,
            osName: 'visionOS',
            osVersion: '26.5.23O471',
            hl: 'en',
            gl: 'US',
          },
        },
        videoId: id,
        contentCheckOk: true,
        racyCheckOk: true,
      }),
    });
    if (r.ok) {
      const data = await r.json();
      const fmts = (data.streamingData?.adaptiveFormats || []).filter((f) => f.mimeType?.startsWith('audio/') && f.url);
      const m4a = fmts.filter((f) => /mp4|mp4a/i.test(f.mimeType)).sort((a, b) => (b.bitrate || 0) - (a.bitrate || 0))[0];
      const chosen = m4a || fmts.sort((a, b) => (b.bitrate || 0) - (a.bitrate || 0))[0];
      if (chosen) return { url: chosen.url, mime: chosen.mimeType || 'audio/mp4', userAgent: YT_VISIONOS_UA, contentLength: Number(chosen.contentLength || 0) };
    }
  } catch {
    // fall through
  }
  for (const base of DEFAULT_PIPED) {
    try {
      const r = await fetchImpl(`${base}/streams/${encodeURIComponent(id)}`, {
        signal: AbortSignal.timeout(6000),
      });
      if (!r.ok) continue;
      const data = await r.json();
      const streams = (data.audioStreams || []).filter((s) => s && s.url);
      const m4a = streams
        .filter((s) => /mp4|m4a|aac/i.test(s.mimeType || ''))
        .sort((a, b) => (b.bitrate || 0) - (a.bitrate || 0))[0];
      const chosen = m4a || streams.sort((a, b) => (b.bitrate || 0) - (a.bitrate || 0))[0];
      if (chosen) return { url: chosen.url, mime: chosen.mimeType || 'audio/mp4', userAgent: YT_WEB_UA };
    } catch {
      // try next instance
    }
  }
  throw new Error('No fallback stream available');
}

export function createProxyServer(options = {}) {
  const fetchImpl = options.fetchImpl || fetch;
  const ytdlpEnabled = options.ytdlpEnabled ?? hasYtDlp();
  const searchFn = options.searchFn || (async (q) => {
    if (ytdlpEnabled) {
      try {
        return await runYtDlpSearch(q);
      } catch {
        // fallback below
      }
    }
    return searchFallback(q, fetchImpl);
  });

  return http.createServer(async (req, res) => {
    try {
      const url = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);

      if (req.method === 'GET' && url.pathname === '/health') {
        return sendJson(res, 200, { ok: true, ytdlp: ytdlpEnabled });
      }

      if (req.method === 'GET' && url.pathname === '/api/search') {
        const q = (url.searchParams.get('q') || '').trim();
        if (!q) return sendJson(res, 400, { error: 'Missing query parameter q' });
        const tracks = await searchFn(q);
        return sendJson(res, 200, { tracks });
      }

      if (req.method === 'GET' && url.pathname === '/api/lyrics') {
        const artist = (url.searchParams.get('artist') || '').trim();
        const title = (url.searchParams.get('title') || '').trim();
        if (!title) return sendJson(res, 400, { error: 'Missing title' });
        const upstream = `https://lrclib.net/api/get?artist_name=${encodeURIComponent(artist)}&track_name=${encodeURIComponent(title)}`;
        const r = await fetchImpl(upstream, {
          headers: { 'User-Agent': 'BitDisc-Proxy/0.1' },
          signal: AbortSignal.timeout(10000),
        });
        if (!r.ok) return sendJson(res, 404, { syncedLyrics: '' });
        const data = await r.json();
        return sendJson(res, 200, { syncedLyrics: data.syncedLyrics || '' });
      }

      if (req.method === 'GET' && url.pathname.startsWith('/api/stream/')) {
        const id = decodeURIComponent(url.pathname.slice('/api/stream/'.length));
        if (!VALID_ID.test(id)) return sendJson(res, 400, { error: 'Invalid video id' });

        if (ytdlpEnabled && !options.streamResolver) {
          const cmd = resolveYtDlpCmd();
          if (cmd) {
            res.writeHead(200, { 'Content-Type': 'audio/mp4' });
            const child = spawn(
              cmd.bin,
              [...cmd.prefix, '-f', 'bestaudio[ext=m4a]/bestaudio', '--no-warnings', '-o', '-', `https://www.youtube.com/watch?v=${id}`],
              { stdio: ['ignore', 'pipe', 'ignore'] },
            );
            req.on('close', () => child.kill('SIGTERM'));
            child.stdout.pipe(res);
            child.on('error', () => { if (!res.headersSent) sendJson(res, 502, { error: 'yt-dlp failed' }); });
            return;
          }
        }

        const resolved = options.streamResolver
          ? await options.streamResolver(id)
          : await resolveFallbackStream(id, fetchImpl);
        const headers = resolved.userAgent ? { 'User-Agent': resolved.userAgent } : {};
        if (resolved.contentLength > 0) {
          headers.Range = `bytes=0-${resolved.contentLength - 1}`;
        }
        const upstream = await fetchImpl(resolved.url, {
          headers,
          signal: AbortSignal.timeout(30000),
        });
        if (!upstream.ok || !upstream.body) {
          return sendJson(res, 502, { error: `Upstream HTTP ${upstream.status}` });
        }
        res.writeHead(200, { 'Content-Type': resolved.mime || 'audio/mp4' });
        Readable.fromWeb(upstream.body).pipe(res);
        return;
      }

      sendJson(res, 404, { error: 'Not found' });
    } catch (err) {
      if (!res.headersSent) {
        sendJson(res, 502, { error: err instanceof Error ? err.message : 'Proxy error' });
      } else {
        res.end();
      }
    }
  });
}

if (import.meta.url === `file://${process.argv[1].replace(/\\/g, '/')}` ||
    process.argv[1]?.endsWith('server.mjs')) {
  const port = Number(process.env.PORT || 8787);
  const host = process.env.HOST || '0.0.0.0';
  const server = createProxyServer();
  server.listen(port, host, () => {
    console.log(`BitDisc proxy listening on http://${host}:${port} (yt-dlp: ${hasYtDlp()})`);
  });
}
