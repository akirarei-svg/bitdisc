#!/usr/bin/env node
// Official Spotify OAuth PKCE login helper for BitDisc (zero dependencies)
// Usage: node spotify_login.mjs [CLIENT_ID] [--out sp_token.json]

import crypto from "node:crypto";
import fs from "node:fs";
import http from "node:http";
import path from "node:path";
import readline from "node:readline/promises";
import { exec } from "node:child_process";

const PORT = 8888;
const REDIRECT_URI = `http://127.0.0.1:${PORT}/callback`;
const SCOPES = [
  "user-read-private",
  "user-library-read",
  "user-library-modify",
  "playlist-read-private",
  "playlist-read-collaborative",
  "user-follow-read",
  "user-top-read",
  "user-read-recently-played",
].join(" ");

function base64url(buf) {
  return buf.toString("base64").replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/g, "");
}

function openBrowser(url) {
  const cmd =
    process.platform === "win32"
      ? `start "" "${url}"`
      : process.platform === "darwin"
      ? `open "${url}"`
      : `xdg-open "${url}"`;
  exec(cmd, () => {});
}

async function main() {
  let clientId = "";
  let outPath = path.resolve(process.cwd(), "sp_token.json");

  for (let i = 2; i < process.argv.length; i++) {
    const a = process.argv[i];
    if (a === "--out" && process.argv[i + 1]) {
      outPath = path.resolve(process.argv[++i]);
    } else if (!a.startsWith("-")) {
      clientId = a.trim();
    }
  }

  if (!clientId) {
    console.log("Buat app gratis di https://developer.spotify.com/dashboard");
    console.log(`Tambahkan Redirect URI: ${REDIRECT_URI}\n`);
    const rl = readline.createInterface({ input: process.stdin, output: process.stdout });
    clientId = (await rl.question("Masukkan Spotify Client ID: ")).trim();
    rl.close();
  }
  if (!clientId) {
    console.error("Client ID kosong.");
    process.exit(1);
  }

  const verifier = base64url(crypto.randomBytes(64));
  const challenge = base64url(crypto.createHash("sha256").update(verifier).digest());
  const state = base64url(crypto.randomBytes(16));

  const authParams = new URLSearchParams({
    client_id: clientId,
    response_type: "code",
    redirect_uri: REDIRECT_URI,
    code_challenge_method: "S256",
    code_challenge: challenge,
    scope: SCOPES,
    show_dialog: "true",
    state,
  });
  const authUrl = `https://accounts.spotify.com/authorize?${authParams.toString()}`;

  const server = http.createServer(async (req, res) => {
    try {
      const u = new URL(req.url, `http://127.0.0.1:${PORT}`);
      if (u.pathname !== "/callback") {
        res.writeHead(404);
        res.end("Not found");
        return;
      }
      const err = u.searchParams.get("error");
      if (err) {
        res.writeHead(400, { "Content-Type": "text/plain; charset=utf-8" });
        res.end(`Login gagal: ${err}`);
        console.error(`Login gagal: ${err}`);
        server.close();
        process.exit(1);
      }
      if (u.searchParams.get("state") !== state) {
        res.writeHead(400, { "Content-Type": "text/plain; charset=utf-8" });
        res.end("State mismatch");
        server.close();
        process.exit(1);
      }
      const code = u.searchParams.get("code");
      const tokenRes = await fetch("https://accounts.spotify.com/api/token", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: new URLSearchParams({
          client_id: clientId,
          grant_type: "authorization_code",
          code,
          redirect_uri: REDIRECT_URI,
          code_verifier: verifier,
        }),
      });
      const json = await tokenRes.json();
      if (!tokenRes.ok || !json.refresh_token) {
        res.writeHead(500, { "Content-Type": "text/plain; charset=utf-8" });
        res.end(`Gagal tukar token: ${JSON.stringify(json)}`);
        console.error("Gagal tukar token:", json);
        server.close();
        process.exit(1);
      }

      const payload = {
        client_id: clientId,
        refresh_token: json.refresh_token,
      };
      fs.writeFileSync(outPath, JSON.stringify(payload, null, 2) + "\n", "utf8");
      res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
      res.end("<h2>BitDisc Spotify login berhasil!</h2><p>Salin <code>sp_token.json</code> ke root kartu TF Snowsky Disc. Tab ini boleh ditutup.</p>");
      console.log(`\nBerhasil! Token tersimpan di:\n  ${outPath}`);
      console.log("Salin file sp_token.json tersebut ke root kartu TF (<TF_CARD>\\sp_token.json).");
      server.close();
    } catch (e) {
      res.writeHead(500);
      res.end(String(e));
      console.error(e);
      server.close();
      process.exit(1);
    }
  });

  server.listen(PORT, "127.0.0.1", () => {
    console.log(`\nMembuka browser untuk login Spotify...\nJika tidak terbuka otomatis, buka URL ini:\n${authUrl}\n`);
    openBrowser(authUrl);
  });
}

main();
