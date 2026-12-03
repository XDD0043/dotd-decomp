// coop_webrtc.js - Browser WebRTC DataChannel bridge for Dawn of the Dragon 2P P2P Co-op.
// Exposes window.__dotdWebRtc consumed by dotd/src/platform/net/webrtc_transport.cpp under Emscripten.
// Speaks the exact same Cloudflare Worker Room Code protocol + unreliable DataChannel ("dotd-d2p1")
// as libdatachannel on desktop, enabling Web <-> Web AND Desktop <-> Web cross-play!
(() => {
  const DEFAULT_STUN = [
    { urls: ['stun:stun.cloudflare.com:3478', 'stun:stun.l.google.com:19302'] },
  ];

  let pc = null;
  let dc = null;
  let rxQueue = [];
  let sessionLive = false;
  let disconnectNotified = false;
  let disconnectTimer = null;
  let onDisconnectCb = null;
  let onPeerStatusCb = null;
  const pongWaiters = new Map();

  function wireDataChannel(channel) {
    dc = channel;
    dc.binaryType = 'arraybuffer';
    dc.onmessage = (ev) => {
      if (!(ev.data instanceof ArrayBuffer)) return;
      const u8 = new Uint8Array(ev.data);
      // 5-byte pre-game RTT probe ("PING" / "PONG"), never forwarded to C++ D2P1 parser.
      if (u8.length === 5 && u8[0] === 0x50 && u8[2] === 0x4E && u8[3] === 0x47) {
        if (u8[1] === 0x49) {  // PING -> echo PONG
          try { dc.send(new Uint8Array([0x50, 0x4F, 0x4E, 0x47, u8[4]])); } catch {}
          return;
        }
        if (u8[1] === 0x4F) {  // PONG
          const cb = pongWaiters.get(u8[4]);
          if (cb) { pongWaiters.delete(u8[4]); cb(performance.now()); }
          return;
        }
      }
      // 6-byte peer status sideband ("STAT", flags, pct), never forwarded to C++.
      if (u8.length === 6 && u8[0] === 0x53 && u8[1] === 0x54 && u8[2] === 0x41 && u8[3] === 0x54) {
        if (onPeerStatusCb) {
          try { onPeerStatusCb({ altTab: !!(u8[4] & 1), downloading: !!(u8[4] & 2), pct: u8[5] }); } catch {}
        }
        return;
      }
      if (rxQueue.length < 2048) rxQueue.push(u8);
    };
    dc.addEventListener('close', () => {
      if (sessionLive) notifyDisconnect('Partner left');
    });
  }

  function sendStatus(altTab, downloading, pct) {
    if (!isOpen()) return;
    const flags = (altTab ? 1 : 0) | (downloading ? 2 : 0);
    const p = Math.max(0, Math.min(100, Math.round(pct || 0)));
    try { dc.send(new Uint8Array([0x53, 0x54, 0x41, 0x54, flags, p])); } catch {}
  }
  function setPeerStatusHandler(fn) { onPeerStatusCb = fn; }

  async function measureRtt() {
    if (!isOpen()) return { rttMs: null, delay: 4 };
    const samples = [];
    for (let i = 1; i <= 3; ++i) {
      const t0 = performance.now();
      const got = await new Promise((resolve) => {
        const timer = setTimeout(() => { pongWaiters.delete(i); resolve(null); }, 280);
        pongWaiters.set(i, (t1) => { clearTimeout(timer); resolve(Math.max(1, Math.round(t1 - t0))); });
        try { dc.send(new Uint8Array([0x50, 0x49, 0x4E, 0x47, i])); } catch { clearTimeout(timer); pongWaiters.delete(i); resolve(null); }
      });
      if (got !== null) samples.push(got);
      if (i < 3) await sleep(35);
    }
    if (!samples.length) return { rttMs: null, delay: 4 };
    samples.sort((a, b) => a - b);
    const rttMs = samples[Math.floor(samples.length / 2)];
    const delay = rttMs <= 22 ? 3 : rttMs <= 55 ? 4 : rttMs <= 95 ? 5 : rttMs <= 145 ? 6 : 8;
    return { rttMs, delay };
  }

  function notifyDisconnect(reason) {
    if (!sessionLive || disconnectNotified) return;
    disconnectNotified = true;
    sessionLive = false;
    if (disconnectTimer) { clearTimeout(disconnectTimer); disconnectTimer = null; }
    close();
    if (onDisconnectCb) {
      try { onDisconnectCb(reason); } catch {}
    }
  }

  function wirePeerDisconnect(peer) {
    peer.addEventListener('connectionstatechange', () => {
      if (peer !== pc || !sessionLive) return;
      const st = peer.connectionState;
      if (st === 'connected') {
        if (disconnectTimer) { clearTimeout(disconnectTimer); disconnectTimer = null; }
      } else if (st === 'failed' || st === 'closed') {
        notifyDisconnect('Connection closed');
      } else if (st === 'disconnected' && !disconnectTimer) {
        disconnectTimer = setTimeout(() => {
          disconnectTimer = null;
          if (peer === pc && (peer.connectionState === 'disconnected' || peer.connectionState === 'failed' || peer.connectionState === 'closed')) {
            notifyDisconnect('Connection lost');
          }
        }, 3500);
      }
    });
    peer.addEventListener('iceconnectionstatechange', () => {
      if (peer !== pc || !sessionLive) return;
      const st = peer.iceConnectionState;
      if (st === 'failed' || st === 'closed') notifyDisconnect('Connection lost');
    });
  }

  function waitIceComplete(peer, timeoutMs = 4000) {
    if (peer.iceGatheringState === 'complete') return Promise.resolve();
    return new Promise((resolve) => {
      const timer = setTimeout(resolve, timeoutMs);
      peer.addEventListener('icegatheringstatechange', () => {
        if (peer.iceGatheringState === 'complete') {
          clearTimeout(timer);
          resolve();
        }
      });
    });
  }

  function waitChannelOpen(channel, timeoutMs = 25000) {
    if (channel.readyState === 'open') return Promise.resolve();
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('WebRTC DataChannel open timed out')), timeoutMs);
      channel.addEventListener('open', () => { clearTimeout(timer); resolve(); }, { once: true });
      channel.addEventListener('close', () => { clearTimeout(timer); reject(new Error('DataChannel closed')); }, { once: true });
    });
  }

  function sleep(ms) { return new Promise((r) => setTimeout(r, ms)); }

  async function connectHost(signalUrl, requestedCode, onStatus, onCode) {
    close();
    const base = signalUrl.replace(/\/+$/, '');
    pc = new RTCPeerConnection({ iceServers: DEFAULT_STUN });
    wirePeerDisconnect(pc);
    const channel = pc.createDataChannel('dotd-d2p1', { ordered: false, maxRetransmits: 0 });
    wireDataChannel(channel);
    const offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    await waitIceComplete(pc);

    if (onStatus) onStatus('Creating co-op room…');
    const createRes = await fetch(`${base}/room`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ offer: pc.localDescription.sdp, code: requestedCode || '' }),
    });
    const created = await createRes.json();
    if (!createRes.ok || !created.code) throw new Error(created.error || `HTTP ${createRes.status}`);

    const code = created.code;
    const hostToken = created.hostToken;
    if (onCode) onCode(code);
    if (onStatus) onStatus(`Co-op Room Code: ${code} (waiting for partner…)`);

    let answerSdp = null;
    const deadline = Date.now() + 600000;
    while (Date.now() < deadline && pc) {
      const r = await fetch(`${base}/room/${encodeURIComponent(code)}/answer?token=${encodeURIComponent(hostToken)}`);
      if (r.ok) {
        const j = await r.json();
        if (j.ready && j.answer) { answerSdp = j.answer; break; }
      }
      await sleep(400);
    }
    if (!answerSdp) throw new Error(`Timed out waiting for partner in room ${code}`);

    if (onStatus) onStatus(`Partner joined room ${code}! Connecting P2P…`);
    await pc.setRemoteDescription({ type: 'answer', sdp: answerSdp });
    await waitChannelOpen(channel);
    sessionLive = true;
    disconnectNotified = false;
    if (onStatus) onStatus(`Co-op connected (${code})! Starting…`);
    return code;
  }

  async function connectGuest(signalUrl, roomCode, onStatus) {
    close();
    const base = signalUrl.replace(/\/+$/, '');
    const code = String(roomCode || '').trim().toUpperCase();
    if (!code) throw new Error('Missing room code');

    if (onStatus) onStatus(`Joining co-op room ${code}…`);
    let offerSdp = null;
    const deadline = Date.now() + 60000;
    while (Date.now() < deadline) {
      const r = await fetch(`${base}/room/${encodeURIComponent(code)}`);
      if (r.ok) {
        const j = await r.json();
        if (j.offer) { offerSdp = j.offer; break; }
      } else if (r.status === 409) {
        throw new Error(`Room ${code} is already full`);
      }
      await sleep(500);
    }
    if (!offerSdp) throw new Error(`Room ${code} not found`);

    pc = new RTCPeerConnection({ iceServers: DEFAULT_STUN });
    wirePeerDisconnect(pc);
    const channelPromise = new Promise((resolve) => {
      pc.ondatachannel = (ev) => { wireDataChannel(ev.channel); resolve(ev.channel); };
    });
    await pc.setRemoteDescription({ type: 'offer', sdp: offerSdp });
    const answer = await pc.createAnswer();
    await pc.setLocalDescription(answer);
    await waitIceComplete(pc);

    const postRes = await fetch(`${base}/room/${encodeURIComponent(code)}/answer`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ answer: pc.localDescription.sdp }),
    });
    if (!postRes.ok) throw new Error(`Failed to send answer (HTTP ${postRes.status})`);

    if (onStatus) onStatus(`Connecting P2P to room ${code}…`);
    const channel = await channelPromise;
    await waitChannelOpen(channel);
    sessionLive = true;
    disconnectNotified = false;
    if (onStatus) onStatus(`Co-op connected (${code})! Starting…`);
    return code;
  }

  function isOpen() { return !!(dc && dc.readyState === 'open'); }
  function send(u8) {
    if (!isOpen()) return false;
    try { dc.send(u8); return true; } catch { return false; }
  }
  function recv() { return rxQueue.length > 0 ? rxQueue.shift() : null; }
  function setDisconnectHandler(fn) { onDisconnectCb = fn; }
  function close() {
    sessionLive = false;
    if (disconnectTimer) { clearTimeout(disconnectTimer); disconnectTimer = null; }
    rxQueue = [];
    if (dc) { try { dc.close(); } catch {} dc = null; }
    if (pc) { try { pc.close(); } catch {} pc = null; }
  }

  window.addEventListener('pagehide', close);
  window.addEventListener('beforeunload', close);

  window.__dotdWebRtc = { connectHost, connectGuest, isOpen, send, recv, close, setDisconnectHandler, setPeerStatusHandler, sendStatus, measureRtt };
})();
