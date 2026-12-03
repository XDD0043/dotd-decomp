#!/usr/bin/env python3
"""Local HTTP signaling server matching worker.js for offline dev & automated ctest WebRTC loopback tests."""
import json
import random
import re
import secrets
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
DEFAULT_STUN = [{"urls": ["stun:stun.cloudflare.com:3478", "stun:stun.l.google.com:19302"]}]

LOCK = threading.Lock()
ROOMS = {}


def make_code():
    return "".join(random.choice(ALPHABET) for _ in range(6))


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass  # quiet for tests

    def send_json(self, obj, status=200):
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()
        self.wfile.write(raw)

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()

    def do_GET(self):
        parsed = urlparse(self.path)
        path = re.sub(r"^/api/coop", "", parsed.path).rstrip("/") or "/"
        if path == "/health":
            return self.send_json({"ok": True, "activeRooms": len(ROOMS)})
        m = re.match(r"^/room/([A-Za-z0-9]{4,12})(?:/(answer))?$", path)
        if not m:
            return self.send_json({"error": "Not found"}, 404)
        code = m.group(1).upper()
        sub = m.group(2) or ""
        with LOCK:
            room = ROOMS.get(code)
            if not room:
                return self.send_json({"error": "Room not found"}, 404)
            if sub == "":
                room["guestJoined"] = True
                return self.send_json({"offer": room["offer"], "guestToken": room["guestToken"], "iceServers": DEFAULT_STUN})
            if sub == "answer":
                qs = parse_qs(parsed.query)
                token = (qs.get("token") or [""])[0]
                if token != room["hostToken"]:
                    return self.send_json({"error": "Unauthorized"}, 403)
                if not room["answer"]:
                    return self.send_json({"ready": False})
                return self.send_json({"ready": True, "answer": room["answer"]})

    def do_POST(self):
        parsed = urlparse(self.path)
        path = re.sub(r"^/api/coop", "", parsed.path).rstrip("/") or "/"
        length = int(self.headers.get("Content-Length", "0"))
        body = json.loads(self.rfile.read(length).decode("utf-8")) if length > 0 else {}
        if path == "/room":
            offer = body.get("offer", "")
            req_code = re.sub(r"[^A-Za-z0-9]", "", str(body.get("code", ""))).upper()
            with LOCK:
                code = req_code if 4 <= len(req_code) <= 12 else make_code()
                host_token = secrets.token_hex(16)
                guest_token = secrets.token_hex(16)
                ROOMS[code] = {
                    "offer": offer,
                    "answer": None,
                    "hostToken": host_token,
                    "guestToken": guest_token,
                    "createdAt": time.time(),
                    "guestJoined": False,
                }
                return self.send_json({"code": code, "hostToken": host_token, "iceServers": DEFAULT_STUN})
        m = re.match(r"^/room/([A-Za-z0-9]{4,12})/(answer|turn)$", path)
        if not m:
            return self.send_json({"error": "Not found"}, 404)
        code, sub = m.group(1).upper(), m.group(2)
        with LOCK:
            room = ROOMS.get(code)
            if not room:
                return self.send_json({"error": "Room not found"}, 404)
            if sub == "answer":
                room["answer"] = body.get("answer", "")
                return self.send_json({"ok": True})
            if sub == "turn":
                return self.send_json({"iceServers": [], "note": "Local dev server has no TURN"})


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8787
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    actual_port = srv.server_address[1]
    print(f"SIGNAL_READY http://127.0.0.1:{actual_port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
