# DotD Online Co-op Signaling Worker (Cloudflare)

Tiny, rate-limited Room Code signaling server for WebRTC DataChannel P2P co-op (works for **Desktop ↔ Desktop**, **Web ↔ Web**, and **Desktop ↔ Web** cross-play).

Once ICE connects, **zero gameplay packets touch Cloudflare** — all game traffic flows directly peer-to-peer over UDP.

## Deploy to Cloudflare (1 command)

```bash
cd dotd/web/coop-signal
npx wrangler deploy
```

Wrangler prints your worker URL, e.g. `https://dotd-coop-signal.<your-subdomain>.workers.dev`.
Paste that URL into the **Signaling URL** field in the DotD Launcher (or `dotd.ini` → `coop_signal_url = ...`, or `?coop-signal=...` on the web build).

## Optional: Stage 3 Rate-Limited TURN Relay (Strict Symmetric NAT)

Cloudflare Calls gives **1 TB/month free** TURN relay traffic. To enable automatic fallback when direct UDP hole punching is blocked by a strict firewall/CGNAT:

1. Create a TURN key in the Cloudflare Dashboard (*Calls → TURN Apps*).
2. Set the two secrets on the Worker (never committed to git or binaries):
   ```bash
   npx wrangler secret put CF_TURN_TOKEN_ID
   npx wrangler secret put CF_TURN_API_TOKEN
   ```
3. The Worker mints short-lived (1-hour) ephemeral TURN tokens only for authenticated rooms, capped at 10/day per IP and 10,000/month globally.
