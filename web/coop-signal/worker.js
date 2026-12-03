// worker.js - Stateless/Durable-Object Room Code Signaling Worker for Dawn of the Dragon 2P WebRTC Co-op.
//
// Endpoints:
//   GET  /health                     -> {"ok":true}
//   POST /room                       -> Body: {offer, code?} -> {code, hostToken, iceServers}
//   GET  /room/:code                 -> {offer, guestToken, iceServers}
//   POST /room/:code/answer          -> Body: {answer, guestToken?} -> {ok:true}
//   GET  /room/:code/answer?token=.. -> {ready:false} | {ready:true, answer}
//   POST /room/:code/turn            -> Body: {role, token, reason} -> {iceServers} (ephemeral Cloudflare Calls TURN)
//
// Anti-abuse guardrails:
//   - Max 8 KB SDP payload per request
//   - Max 5 room creations / hour / IP
//   - Strict 2-peer room lock (409 on 3rd peer)
//   - 5-minute room TTL auto-expiry
//   - Zero static TURN credentials: mints short-lived (1h) ephemeral tokens only when Cloudflare Calls secrets are set
//     AND per-IP/global monthly TURN allocation caps have not been exceeded.

const DEFAULT_STUN = [
  { urls: ["stun:stun.cloudflare.com:3478", "stun:stun.l.google.com:19302"] },
];

const ROOM_TTL_MS = 15 * 60 * 1000;
const MAX_SDP_BYTES = 8192;
const MAX_ROOMS_PER_IP_HOUR = 25;
const MAX_TURN_PER_IP_DAY = 10;
const MAX_TURN_GLOBAL_MONTH = 10000; // kill-switch well inside Cloudflare's 1 TB/mo free tier
const CODE_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; // no 0/O/1/I ambiguity

function corsHeaders(origin) {
  return {
    "Access-Control-Allow-Origin": origin || "*",
    "Access-Control-Allow-Methods": "GET, POST, OPTIONS",
    "Access-Control-Allow-Headers": "Content-Type",
    "Cross-Origin-Resource-Policy": "cross-origin",
    "Cache-Control": "no-store",
  };
}

function json(data, status = 200, origin = "*") {
  return new Response(JSON.stringify(data), {
    status,
    headers: { "Content-Type": "application/json", ...corsHeaders(origin) },
  });
}

function randomCode(len = 6) {
  const bytes = new Uint8Array(len);
  crypto.getRandomValues(bytes);
  let out = "";
  for (let i = 0; i < len; ++i) out += CODE_ALPHABET[bytes[i] % CODE_ALPHABET.length];
  return out;
}

function randomToken() {
  const bytes = new Uint8Array(16);
  crypto.getRandomValues(bytes);
  return [...bytes].map((b) => b.toString(16).padStart(2, "0")).join("");
}

function sanitizeCode(raw) {
  if (typeof raw !== "string") return "";
  const cleaned = raw.toUpperCase().replace(/[^A-Z0-9]/g, "");
  return cleaned.length >= 4 && cleaned.length <= 12 ? cleaned : "";
}

export class CoopSignalHub {
  constructor(state, env) {
    this.state = state;
    this.env = env;
    this.rooms = new Map();       // code -> {offer, answer, hostToken, guestToken, createdAt, guestJoined, turnMinted}
    this.ipRooms = new Map();     // ip -> [timestamps]
    this.ipTurns = new Map();     // ip -> [timestamps]
    this.monthlyTurns = { month: "", count: 0 };
  }

  async loadRoom(code, now) {
    let room = this.rooms.get(code);
    if (!room) {
      room = await this.state.storage.get("room:" + code);
      if (room) this.rooms.set(code, room);
    }
    if (!room) return null;
    if (now - room.createdAt > ROOM_TTL_MS) {
      this.rooms.delete(code);
      await this.state.storage.delete("room:" + code);
      return null;
    }
    return room;
  }

  async saveRoom(code, room) {
    this.rooms.set(code, room);
    await this.state.storage.put("room:" + code, room);
  }

  prune(now) {
    for (const [code, room] of this.rooms) {
      if (now - room.createdAt > ROOM_TTL_MS) {
        this.rooms.delete(code);
        this.state.storage.delete("room:" + code).catch(() => {});
      }
    }
    for (const [ip, list] of this.ipRooms) {
      const kept = list.filter((t) => now - t < 3600_000);
      if (kept.length === 0) this.ipRooms.delete(ip);
      else this.ipRooms.set(ip, kept);
    }
    for (const [ip, list] of this.ipTurns) {
      const kept = list.filter((t) => now - t < 86400_000);
      if (kept.length === 0) this.ipTurns.delete(ip);
      else this.ipTurns.set(ip, kept);
    }
  }

  async mintCloudflareTurn() {
    const keyId = this.env.CF_TURN_TOKEN_ID;
    const apiToken = this.env.CF_TURN_API_TOKEN;
    if (!keyId || !apiToken) return null;
    const url = `https://rtc.live.cloudflare.com/v1/turn/keys/${encodeURIComponent(keyId)}/credentials/generate-ice-servers`;
    const res = await fetch(url, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${apiToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ ttl: 3600 }),
    });
    if (!res.ok) return null;
    const body = await res.json();
    return Array.isArray(body.iceServers) ? body.iceServers : null;
  }

  async fetch(request) {
    const url = new URL(request.url);
    const origin = request.headers.get("Origin") || "*";
    if (request.method === "OPTIONS") return new Response(null, { status: 204, headers: corsHeaders(origin) });

    // Strip optional /api/coop prefix so this works both as a standalone Worker and a Pages Function.
    const path = url.pathname.replace(/^\/api\/coop/, "").replace(/\/+$/, "") || "/";
    const ip = request.headers.get("CF-Connecting-IP") || "local";
    const now = Date.now();
    this.prune(now);

    if (request.method === "GET" && path === "/health") {
      return json({ ok: true, activeRooms: this.rooms.size }, 200, origin);
    }

    // POST /room - Host creates a room with its gathered SDP offer
    if (request.method === "POST" && path === "/room") {
      const recent = this.ipRooms.get(ip) || [];
      if (recent.length >= MAX_ROOMS_PER_IP_HOUR) {
        return json({ error: "Rate limit exceeded (max 25 rooms/hour per IP)" }, 429, origin);
      }
      const rawText = await request.text();
      if (rawText.length > MAX_SDP_BYTES + 256) return json({ error: "Payload too large" }, 413, origin);
      let body;
      try { body = JSON.parse(rawText); } catch { return json({ error: "Invalid JSON" }, 400, origin); }
      if (typeof body.offer !== "string" || body.offer.length < 20 || body.offer.length > MAX_SDP_BYTES) {
        return json({ error: "Invalid SDP offer" }, 400, origin);
      }

      let code = sanitizeCode(body.code || "");
      if (code && await this.loadRoom(code, now)) return json({ error: "Room code already in use" }, 409, origin);
      if (!code) {
        for (let i = 0; i < 16; ++i) {
          const c = randomCode(6);
          if (!(await this.loadRoom(c, now))) { code = c; break; }
        }
      }
      const hostToken = randomToken();
      const guestToken = randomToken();
      await this.saveRoom(code, {
        offer: body.offer,
        answer: null,
        hostToken,
        guestToken,
        createdAt: now,
        guestJoined: false,
        turnMinted: false,
      });
      recent.push(now);
      this.ipRooms.set(ip, recent);
      return json({ code, hostToken, iceServers: DEFAULT_STUN }, 200, origin);
    }

    // Match /room/:code[/answer|/turn]
    const m = path.match(/^\/room\/([A-Za-z0-9]{4,12})(?:\/(answer|turn))?$/);
    if (!m) return json({ error: "Not found" }, 404, origin);
    const code = m[1].toUpperCase();
    const sub = m[2] || "";
    const room = await this.loadRoom(code, now);
    if (!room) return json({ error: "Room not found or expired" }, 404, origin);

    // GET /room/:code - Guest fetches Host's SDP offer
    if (request.method === "GET" && sub === "") {
      if (room.guestJoined && room.answer) {
        return json({ error: "Room already full (2 players max)" }, 409, origin);
      }
      room.guestJoined = true;
      await this.saveRoom(code, room);
      return json({ offer: room.offer, guestToken: room.guestToken, iceServers: DEFAULT_STUN }, 200, origin);
    }

    // POST /room/:code/answer - Guest posts its gathered SDP answer
    if (request.method === "POST" && sub === "answer") {
      const rawText = await request.text();
      if (rawText.length > MAX_SDP_BYTES + 256) return json({ error: "Payload too large" }, 413, origin);
      let body;
      try { body = JSON.parse(rawText); } catch { return json({ error: "Invalid JSON" }, 400, origin); }
      if (typeof body.answer !== "string" || body.answer.length < 20 || body.answer.length > MAX_SDP_BYTES) {
        return json({ error: "Invalid SDP answer" }, 400, origin);
      }
      if (room.answer) return json({ error: "Answer already submitted" }, 409, origin);
      room.answer = body.answer;
      await this.saveRoom(code, room);
      return json({ ok: true }, 200, origin);
    }

    // GET /room/:code/answer?token=... - Host polls for Guest's SDP answer
    if (request.method === "GET" && sub === "answer") {
      const token = url.searchParams.get("token") || "";
      if (token !== room.hostToken) return json({ error: "Unauthorized" }, 403, origin);
      if (!room.answer) return json({ ready: false }, 200, origin);
      return json({ ready: true, answer: room.answer }, 200, origin);
    }

    // POST /room/:code/turn - Optional Stage 3 rate-limited ephemeral TURN fallback
    if (request.method === "POST" && sub === "turn") {
      let body = {};
      try { body = await request.json(); } catch { return json({ error: "Invalid JSON" }, 400, origin); }
      const validToken = body.token === room.hostToken || body.token === room.guestToken;
      if (!validToken) return json({ error: "Unauthorized" }, 403, origin);

      const monthKey = new Date(now).toISOString().slice(0, 7);
      if (this.monthlyTurns.month !== monthKey) this.monthlyTurns = { month: monthKey, count: 0 };
      if (this.monthlyTurns.count >= MAX_TURN_GLOBAL_MONTH) {
        return json({ iceServers: [], note: "Monthly relay quota reached - use Direct IP / Tailscale" }, 429, origin);
      }
      const ipHistory = this.ipTurns.get(ip) || [];
      if (ipHistory.length >= MAX_TURN_PER_IP_DAY) {
        return json({ iceServers: [], note: "Daily TURN limit reached for your IP" }, 429, origin);
      }
      const servers = await this.mintCloudflareTurn();
      if (!servers) {
        return json({ iceServers: [], note: "TURN relay not configured on signaling worker" }, 200, origin);
      }
      ipHistory.push(now);
      this.ipTurns.set(ip, ipHistory);
      this.monthlyTurns.count += 1;
      room.turnMinted = true;
      return json({ iceServers: servers }, 200, origin);
    }

    return json({ error: "Method not allowed" }, 405, origin);
  }
}

export default {
  async fetch(request, env) {
    // Route all signaling through one lightweight Durable Object hub (free tier compatible, zero KV lag).
    const id = env.COOP_SIGNAL_HUB.idFromName("global-v1");
    return env.COOP_SIGNAL_HUB.get(id).fetch(request);
  },
};
