import test from 'node:test';
import assert from 'node:assert/strict';
import { createProxyServer, extractVideoId } from './server.mjs';

function listen(server) {
  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      const addr = server.address();
      resolve(`http://127.0.0.1:${addr.port}`);
    });
  });
}

test('extractVideoId handles raw ids, watch URLs, and rejects traversal', () => {
  assert.equal(extractVideoId('dQw4w9WgXcQ'), 'dQw4w9WgXcQ');
  assert.equal(extractVideoId('/watch?v=dQw4w9WgXcQ&list=RD1'), 'dQw4w9WgXcQ');
  assert.equal(extractVideoId('../../etc/passwd'), '');
});

test('health, search, validation, and lyrics endpoints respond cleanly', async (t) => {
  const server = createProxyServer({
    ytdlpEnabled: false,
    searchFn: async (q) => [{ id: 'dQw4w9WgXcQ', title: `Hit for ${q}`, artist: 'Artist', duration_sec: 212 }],
    fetchImpl: async () => new Response(JSON.stringify({ syncedLyrics: '[00:01.00]Hello' }), { status: 200 }),
  });
  const base = await listen(server);
  t.after(() => server.close());

  const health = await fetch(`${base}/health`).then((r) => r.json());
  assert.equal(health.ok, true);

  const badSearch = await fetch(`${base}/api/search`);
  assert.equal(badSearch.status, 400);

  const search = await fetch(`${base}/api/search?q=lofi`).then((r) => r.json());
  assert.equal(search.tracks.length, 1);
  assert.equal(search.tracks[0].id, 'dQw4w9WgXcQ');

  const badStream = await fetch(`${base}/api/stream/..%2Fsecret`);
  assert.equal(badStream.status, 400);

  const lyrics = await fetch(`${base}/api/lyrics?artist=A&title=B`).then((r) => r.json());
  assert.equal(lyrics.syncedLyrics, '[00:01.00]Hello');
});
