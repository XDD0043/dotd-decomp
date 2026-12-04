// coop_session.cpp - see coop_session.h.
#include "platform/net/coop_session.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "platform/cell/savedata.h"
#include "platform/cell/sys_thread.h"
#include "platform/cell/sys_time.h"
#include "platform/cell/sysutil.h"
#include "platform/config.h"
#include "platform/fps.h"
#include "platform/frame_loop.h"
#include "platform/gfx/gpuprof.h"
#include "platform/log.h"
#include "platform/sdl/android_bridge.h"
#include "platform/net/coop_protocol.h"
#include "platform/net/coop_replay.h"
#include "platform/net/coop_transport.h"
#include "platform/net/save_bundle.h"
#include "platform/net/udp_socket.h"
#include "platform/net/upnp.h"
#include "platform/net/webrtc_transport.h"
#include "platform/sdl/app.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EM_JS(void, dotd_web_coop_pause_state, (int kind, int waitMs), {
    if (window.__dotdCoopPauseState) window.__dotdCoopPauseState(kind, waitMs);
});
EM_JS(void, dotd_web_coop_catchup_progress, (uint32_t current, uint32_t target), {
    if (window.__dotdCoopCatchupProgress) window.__dotdCoopCatchupProgress(current, target);
});
#endif

#include "coop_build_tag.h"
#ifndef DOTD_BUILD_TAG
#define DOTD_BUILD_TAG 0x00000001u
#endif

namespace dotd::platform::coop {

namespace net = dotd::platform::net;
using Clock = std::chrono::steady_clock;

uint64_t SyncState::Combined() const {
    uint64_t h = net::Fnv1a64Init();
    h = net::Fnv1a64Value(h, hRng);
    h = net::Fnv1a64Value(h, hHeroes);
    h = net::Fnv1a64Value(h, hWorld);
    return h;
}

namespace {

constexpr size_t kInputRingSize = 512;
constexpr size_t kSyncHistorySize = 64;
#ifdef __EMSCRIPTEN__
constexpr int kGameplayStallTimeoutMs = 120000;  // 2 min grace for Alt-Tab/downloads (real disconnects fire instantly via WebRTC)
#else
constexpr int kGameplayStallTimeoutMs = 15000;
#endif
constexpr int kLoadBarrierTimeoutMs = 180000;  // 3 min (covers slow HDD or web downloads)
constexpr int kSaveRetransmitMs = 450;         // safely above intercontinental RTT (e.g. EU <-> South America)

inline void NotifyWebPauseState(int kind, int waitMs) {
#ifdef __EMSCRIPTEN__
    dotd_web_coop_pause_state(kind, waitMs);
#else
    (void)kind;
    (void)waitMs;
#endif
}

inline void NotifyWebCatchupProgress(uint32_t current, uint32_t target) {
#ifdef __EMSCRIPTEN__
    dotd_web_coop_catchup_progress(current, target);
#else
    (void)current;
    (void)target;
#endif
}

struct InputSlot {
    bool valid = false;
    uint32_t frame = 0;
    net::CompactPad pad = net::NeutralCompactPad();
};

struct SyncCheckpoint {
    bool valid = false;
    uint32_t frame = 0;
    SyncState state = {};
    uint64_t combined = 0;
    bool checked = false;
};

struct Session {
    std::atomic<bool> active{false};
    bool isHost = false;
    bool headless = false;
    bool exitRequested = false;
    uint32_t sessionId = 0;
    uint32_t delayFrames = 3;
    uint32_t simFrame = 0;
    uint32_t barrierSeq = 0;
    uint32_t peerBarrierSeq = 0;
    uint32_t desyncCount = 0;
    uint64_t lastSyncHash = 0;
    uint32_t lastSyncFrame = 0;
    uint16_t upnpMappedPort = 0;
    std::string guestTempSaveDir;
    std::string desyncDir;

    std::unique_ptr<net::CoopTransport> transport;
    bool usingWebRtc = false;
    std::string roomCode;

    std::array<InputSlot, kInputRingSize> localRing = {};
    std::array<InputSlot, kInputRingSize> remoteRing = {};
    std::array<SyncCheckpoint, kSyncHistorySize> syncHistory = {};

    uint32_t lastSentInputFrame = 0;
    bool haveSentInput = false;
    uint32_t lastRemoteFrame = 0;
    bool haveRemoteFrame = false;
    Clock::time_point lastPacketRx = Clock::now();
    Clock::time_point lastPingTx = Clock::now();
    std::atomic<int> rttMs{0};
    std::atomic<int> localFps{60};
    std::atomic<int> remoteFps{60};
    std::atomic<int> localCapFps{60};
    std::atomic<int> remoteCapFps{60};
    Config::CoopFpsMode fpsMode = Config::CoopFpsMode::kLock60;
    std::atomic<int> currentHz{60};
    int64_t simTick240 = 0;  // cumulative 1/240 s ticks for exact 30/60/120/240 Hz virtual clock
    uint32_t pendingSwitchFrame = 0;
    uint8_t pendingSwitchHz = 0;
    uint32_t lastSwitchFrame = 0;  // Host keeps broadcasting until peer passes it
    uint8_t lastSwitchHz = 0;
    uint32_t lastAppliedSwitchFrame = 0;  // Guest dedup guard
    int slowWindows = 0;
    int stepUpCooldownWindows = 0;
    // Statistical convergence state (20 x 500 ms = 10 s sliding window + exponential backoff + 3-strike latch)
    static constexpr int kStatWindowCount = 20;
    std::array<int, kStatWindowCount> capSamples{};
    std::array<int, kStatWindowCount> rttSamples{};
    int statSampleCount = 0;
    int statSampleCursor = 0;
    int demotionsFrom240 = 0;
    int demotionsFrom120 = 0;
    int convergedMaxHz = 240;
    int postBarrierGraceWindows = 0;  // skip demotions for 3 s after a level/sector load barrier
    Clock::time_point frameWorkStart = Clock::now();
    Clock::time_point fpsWindowStart = Clock::now();
    int64_t fpsWindowWorkUs = 0;
    int64_t fpsWindowPureWorkUs = 0;
    int fpsWindowFrames = 0;
    bool frameHadLoadBarrier = false;
    bool inLoadBarrier = false;

    // Non-blocking Emscripten/web handshake & lockstep state (yields back to rAF instead of blocking).
    bool webSampledForFrame = false;
    Clock::time_point webWaitStart = Clock::now();
    Clock::time_point webLastResend = Clock::now();
    uint32_t webPendingBarrierSeq = 0;
    Clock::time_point webBarrierStart = Clock::now();
    Clock::time_point webBarrierLastTx = Clock::now();

    struct WebHandshake {
        bool active = false;
        Clock::time_point deadline = Clock::now();
        Clock::time_point lastTx = Clock::now();
        bool guestAccepted = false;
        bool gotWelcome = false;
        bool saveDone = false;
        bool peerGo = false;
        std::vector<uint8_t> saveBytes;
        uint32_t saveTotalBytes = 0;
        uint32_t saveCrc = 0;
        uint16_t chunkCount = 0;
        uint16_t windowBase = 0;
        uint16_t nextSend = 0;
        uint16_t expectedChunk = 0;
    } webHs;

    // Hot Rejoin + Replay input history state.
    enum class Phase : uint8_t {
        kOff = 0,
        kLive = 1,            // Active 2P lockstep Co-op
        kSoloAfterCoop = 2,   // Host playing Solo AI after P2 left (still recording deterministic history)
        kHostRejoinWait = 3,  // Host paused at simFrame while Guest downloads D2RJ bundle + fast-forwards
        kGuestCatchup = 4,    // Guest fast-forwarding recorded history[0..catchupTargetFrame-1] behind loading screen
    };
    std::atomic<Phase> phase{Phase::kOff};
    std::vector<uint8_t> initialSaveBytes;
    uint32_t initialSaveCrc = 0;
    std::vector<net::RecordedFrame> history;
    net::CompactPad soloCurrentP1 = net::NeutralCompactPad();
    std::vector<net::RecordedFrame> catchupHistory;
    uint32_t catchupTargetFrame = 0;
    bool catchupWasSoloAi = false;
    bool catchupSentStartGo = false;
    bool rejoinHostAcked = false;
    Clock::time_point catchupLastTx = Clock::now();
    Clock::time_point catchupLastUi = Clock::now();
    Clock::time_point rejoinWaitStart = Clock::now();
};

Session g_sess;
std::atomic<int> g_displayRefreshHz{0};
std::atomic<bool> g_soloFallbackPending{false};
SyncStateProvider g_syncProvider = nullptr;
PadSource g_localInputProvider = nullptr;

int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

int ElapsedMs(Clock::time_point since) {
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count());
}

void UpdateTitle(const std::string& title) {
    if (!g_sess.headless) {
        dotd::platform::sdl::SetWindowTitle(title.c_str());
        dotd::platform::android_bridge::NotifyCoopStatus(title.c_str());
    }
}

void PumpHostEventsIfWindowed() {
    if (g_sess.headless) return;
    dotd::platform::sdl::PumpEvents();
    cellSysutilCheckCallback();
}

bool ShouldAbortWait() {
    // Check if window close was queued (does not consume the game's callback in headless mode).
    return g_sess.exitRequested;
}

net::PacketHeader MakeHeader(net::MsgType type) {
    net::PacketHeader h = {};
    h.magic = net::kCoopMagic;
    h.version = net::kCoopProtocolVersion;
    h.type = static_cast<uint8_t>(type);
    h.flags = 0;
    h.sessionId = g_sess.sessionId;
    return h;
}

bool ValidHeader(const uint8_t* buf, int len, net::PacketHeader* outHdr) {
    if (len < static_cast<int>(sizeof(net::PacketHeader))) return false;
    std::memcpy(outHdr, buf, sizeof(net::PacketHeader));
    return outHdr->magic == net::kCoopMagic && outHdr->version == net::kCoopProtocolVersion;
}

// Deterministic virtual clock (microseconds):
// - kLock60: exact legacy 16667 us steps matching boot_helper.cpp.
// - kLock30 / kDynamic*: exact rational 1/240 s ticks (240Hz=+1, 120Hz=+2, 60Hz=+4, 30Hz=+8), zero drift.
int64_t CoopSystemTime() {
    if (g_sess.fpsMode == Config::CoopFpsMode::kLock60) {
        return 1000000LL + static_cast<int64_t>(g_sess.simFrame) * 16667LL;
    }
    return 1000000LL + (g_sess.simTick240 * 1000000LL) / 240LL;
}

const char* FpsModeName(Config::CoopFpsMode m) {
    switch (m) {
    case Config::CoopFpsMode::kLock60: return "lock60";
    case Config::CoopFpsMode::kLock30: return "lock30";
    case Config::CoopFpsMode::kDynamic60: return "auto60 (30/60)";
    case Config::CoopFpsMode::kDynamic120: return "auto120 (30/60/120)";
    case Config::CoopFpsMode::kDynamic240: return "auto240 (30/60/120/240)";
    }
    return "lock60";
}

bool ValidStepHz(int hz) { return hz == 30 || hz == 60 || hz == 120 || hz == 240; }

void ResetStatHistory() {
    g_sess.statSampleCount = 0;
    g_sess.statSampleCursor = 0;
    g_sess.slowWindows = 0;
}

void ScheduleRateSwitchHost(int newHz, bool recordDemotion = false) {
    if (!g_sess.isHost || !ValidStepHz(newHz)) return;
    if (g_sess.pendingSwitchFrame != 0 || newHz == g_sess.currentHz.load(std::memory_order_relaxed)) return;
    const int curHz = g_sess.currentHz.load(std::memory_order_relaxed);
    // Step DOWN promptly (~delay + 8 frames, ~120 ms at 120 Hz) to stop slow-motion/audio stutter quickly;
    // step UP with a generous lead window so both peers switch smoothly.
    const uint32_t lead = (newHz < curHz)
                              ? (g_sess.delayFrames + 8u)
                              : std::max<uint32_t>(g_sess.delayFrames + 12u, static_cast<uint32_t>(curHz / 2));
    g_sess.pendingSwitchFrame = g_sess.simFrame + lead;
    g_sess.pendingSwitchHz = static_cast<uint8_t>(newHz);
    g_sess.lastSwitchFrame = g_sess.pendingSwitchFrame;
    g_sess.lastSwitchHz = g_sess.pendingSwitchHz;
    ResetStatHistory();
    if (recordDemotion && newHz < curHz) {
        if (curHz == 60) {
            // Never permanently lock out 60 Hz (cutscenes / level loads can briefly dip to 30):
            // just wait 5 s (10 windows) and recover as soon as steady 60 fps headroom returns.
            g_sess.stepUpCooldownWindows = 10;
        } else {
            int demotions = 0;
            if (curHz == 240) demotions = ++g_sess.demotionsFrom240;
            else if (curHz == 120) demotions = ++g_sess.demotionsFrom120;
            if (demotions >= 3) {
                g_sess.convergedMaxHz = std::min(g_sess.convergedMaxHz, newHz);
                g_sess.stepUpCooldownWindows = 0;
                DOTD_LOG("coop: converged to <= %d Hz (%d Hz demoted %d times; locking out oscillation)",
                         g_sess.convergedMaxHz, curHz, demotions);
            } else {
                // Exponential backoff for >60 Hz bonus tiers: 1st drop -> 15 s (30w), 2nd drop -> 60 s (120w)
                g_sess.stepUpCooldownWindows = (demotions == 1) ? 30 : 120;
            }
        }
    }
    DOTD_LOG("coop: scheduling tick rate %d Hz -> %d Hz at frame %u (cur=%u)", curHz, newHz,
             g_sess.pendingSwitchFrame, g_sess.simFrame);
}

void ApplyRateSwitch(int newHz) {
    if (!ValidStepHz(newHz)) return;
    const int oldHz = g_sess.currentHz.exchange(newHz, std::memory_order_relaxed);
    g_sess.lastAppliedSwitchFrame = g_sess.simFrame;
    g_sess.pendingSwitchFrame = 0;
    g_sess.pendingSwitchHz = 0;
    g_sess.localFps.store(newHz, std::memory_order_relaxed);
    g_sess.remoteFps.store(newHz, std::memory_order_relaxed);
    g_sess.fpsWindowStart = Clock::now();
    g_sess.fpsWindowWorkUs = 0;
    g_sess.fpsWindowPureWorkUs = 0;
    g_sess.fpsWindowFrames = 0;
    if (!g_sess.headless) dotd::platform::SetCoopPacing(newHz);
    if (oldHz != newHz) {
        DOTD_LOG("coop: tick rate switched %d Hz -> %d Hz at frame %u", oldHz, newHz, g_sess.simFrame);
    }
}

void EvaluateDynamicRateShift() {
    if (!g_sess.isHost) return;
    if (g_sess.fpsMode != Config::CoopFpsMode::kDynamic60 && g_sess.fpsMode != Config::CoopFpsMode::kDynamic120 &&
        g_sess.fpsMode != Config::CoopFpsMode::kDynamic240) {
        return;
    }
    if (g_sess.simFrame < 180 || g_sess.pendingSwitchFrame != 0 || g_sess.inLoadBarrier) return;
    if (g_sess.postBarrierGraceWindows > 0) {
        --g_sess.postBarrierGraceWindows;
        g_sess.slowWindows = 0;
        return;
    }
    if (g_sess.stepUpCooldownWindows > 0) --g_sess.stepUpCooldownWindows;

    const int curHz = g_sess.currentHz.load(std::memory_order_relaxed);
    const int modeMaxHz = (g_sess.fpsMode == Config::CoopFpsMode::kDynamic240)
                              ? 240
                              : ((g_sess.fpsMode == Config::CoopFpsMode::kDynamic120) ? 120 : 60);
    const int maxAllowedHz = std::min(modeMaxHz, g_sess.convergedMaxHz);
    const int minDisplayed = std::min(g_sess.localFps.load(std::memory_order_relaxed),
                                      g_sess.remoteFps.load(std::memory_order_relaxed));
    const int minCap = std::min(g_sess.localCapFps.load(std::memory_order_relaxed),
                                g_sess.remoteCapFps.load(std::memory_order_relaxed));
    const int rtt = g_sess.rttMs.load(std::memory_order_relaxed);

    // Record into 10-second sliding statistical window (20 x 500 ms).
    g_sess.capSamples[g_sess.statSampleCursor] = minCap;
    g_sess.rttSamples[g_sess.statSampleCursor] = rtt;
    g_sess.statSampleCursor = (g_sess.statSampleCursor + 1) % Session::kStatWindowCount;
    if (g_sess.statSampleCount < Session::kStatWindowCount) ++g_sess.statSampleCount;

    // Realistic RTT budgets accounting for jitter + browser rAF quantization:
    //   60 Hz:  delay * 20 ms - 10 ms  (delay=3 -> 50 ms, delay=4 -> 70 ms, delay=8 -> 150 ms)
    //   120 Hz: delay * 8 ms - 10 ms on web (delay * 10 - 15 native)
    //   240 Hz: delay * 5 ms - 8 ms
    const int net60Max = static_cast<int>(g_sess.delayFrames) * 20 - 10;
#ifdef __EMSCRIPTEN__
    const int net120Max = static_cast<int>(g_sess.delayFrames) * 8 - 10;
#else
    const int net120Max = static_cast<int>(g_sess.delayFrames) * 10 - 15;
#endif
    const int net240Max = static_cast<int>(g_sess.delayFrames) * 5 - 8;

    // Fast Step DOWN: protect audio & smoothness immediately (0.5 s sharp dip, 1.0 s mild dip).
    if (curHz == 240 && (minDisplayed < 215 || minCap < 230 || rtt > net240Max)) {
        const int need = (minDisplayed < 200) ? 1 : 2;
        if (++g_sess.slowWindows >= need) ScheduleRateSwitchHost(120, /*recordDemotion=*/true);
        return;
    }
    if (curHz == 120 && (minDisplayed < 108 || minCap < 116 || rtt > net120Max)) {
        const int need = (minDisplayed < 102) ? 1 : 2;
        if (++g_sess.slowWindows >= need) ScheduleRateSwitchHost(60, /*recordDemotion=*/true);
        return;
    }
    if (curHz == 60 && (minDisplayed < 46 || (minDisplayed < 52 && minCap < 56))) {
        const int need = (minDisplayed < 42) ? 2 : 3;
        if (++g_sess.slowWindows >= need) ScheduleRateSwitchHost(30, /*recordDemotion=*/true);
        return;
    }
    g_sess.slowWindows = 0;

    // Statistical Step UP:
    // - Recovering 30 -> 60 needs only 5 s (10 samples) of steady headroom so cutscenes/loads never trap you at 30.
    // - Promoting > 60 Hz (60 -> 120 -> 240) requires a full 10 s (20 samples) of P10 CPU+GPU floor & P90 RTT.
    if (g_sess.stepUpCooldownWindows > 0) return;

    if (curHz == 30 && maxAllowedHz >= 60 && g_sess.statSampleCount >= 10) {
        const int n = g_sess.statSampleCount;
        std::array<int, Session::kStatWindowCount> sortedCap{};
        std::array<int, Session::kStatWindowCount> sortedRtt{};
        for (int i = 0; i < n; ++i) {
            sortedCap[i] = g_sess.capSamples[i];
            sortedRtt[i] = g_sess.rttSamples[i];
        }
        std::sort(sortedCap.begin(), sortedCap.begin() + n);
        std::sort(sortedRtt.begin(), sortedRtt.begin() + n);
        const int p10Cap = sortedCap[1];
        const int p90Rtt = sortedRtt[n - 2];
        if (p10Cap >= 58 && p90Rtt <= net60Max) ScheduleRateSwitchHost(60);
        return;
    }

    if (g_sess.statSampleCount < Session::kStatWindowCount) return;

    std::array<int, Session::kStatWindowCount> sortedCap = g_sess.capSamples;
    std::array<int, Session::kStatWindowCount> sortedRtt = g_sess.rttSamples;
    std::sort(sortedCap.begin(), sortedCap.end());
    std::sort(sortedRtt.begin(), sortedRtt.end());
    const int p10Cap = sortedCap[1];                              // 10th-percentile headroom floor (ignores 1 outlier)
    const int p90Rtt = sortedRtt[Session::kStatWindowCount - 2];  // 90th-percentile RTT ceiling

    if (curHz == 60 && maxAllowedHz >= 120) {
        const int reqCap = 150 + g_sess.demotionsFrom120 * 15;
        if (p10Cap >= reqCap && p90Rtt <= net120Max) ScheduleRateSwitchHost(120);
        return;
    }
    if (curHz == 120 && maxAllowedHz >= 240) {
        const int reqCap = 270 + g_sess.demotionsFrom240 * 20;
        if (p10Cap >= reqCap && p90Rtt <= net240Max) ScheduleRateSwitchHost(240);
        return;
    }
}

void StoreInput(std::array<InputSlot, kInputRingSize>& ring, uint32_t frame, const net::CompactPad& pad) {
    InputSlot& slot = ring[frame % kInputRingSize];
    slot.valid = true;
    slot.frame = frame;
    slot.pad = pad;
}

bool HasInput(const std::array<InputSlot, kInputRingSize>& ring, uint32_t frame, net::CompactPad* out) {
    const InputSlot& slot = ring[frame % kInputRingSize];
    if (!slot.valid || slot.frame != frame) return false;
    if (out) *out = slot.pad;
    return true;
}

// Pluggable PadSource for cellPadGetInfo2 / cellPadGetData.
// Port 0 = Host (Spyro), Port 1 = Guest (Cynder).
bool CoopPadSource(int port, uint16_t words[24]) {
    if (!g_sess.active.load(std::memory_order_acquire)) return false;
    if (port != 0 && port != 1) return false;
    const auto ph = g_sess.phase.load(std::memory_order_acquire);
    if (ph == Session::Phase::kSoloAfterCoop || ph == Session::Phase::kHostRejoinWait) {
        if (port != 0) return false;  // Port 1 disconnected -> AI Cynder
        net::DecodeCompactPad(g_sess.soloCurrentP1, words);
        return true;
    }
    if (ph == Session::Phase::kGuestCatchup) {
        if (g_sess.simFrame >= g_sess.catchupHistory.size()) return false;
        const net::RecordedFrame& rf = g_sess.catchupHistory[g_sess.simFrame];
        if (port == 0) {
            net::DecodeCompactPad(rf.p1, words);
            return true;
        }
        if ((rf.flags & net::kRecordedFlagSoloAi) != 0) return false;
        net::DecodeCompactPad(rf.p2, words);
        return true;
    }
    const bool wantLocal = (port == 0) == g_sess.isHost;
    net::CompactPad pad = net::NeutralCompactPad();
    HasInput(wantLocal ? g_sess.localRing : g_sess.remoteRing, g_sess.simFrame, &pad);
    net::DecodeCompactPad(pad, words);
    return true;
}

net::CompactPad SampleLocalPad() {
    uint16_t words[24] = {};
    bool ok = false;
    if (g_localInputProvider != nullptr) {
        ok = g_localInputProvider(g_sess.isHost ? 0 : 1, words);
    } else {
        ok = dotd::platform::sdl::ReadPad(0, words);
    }
    return ok ? net::EncodeCompactPad(words) : net::NeutralCompactPad();
}

void SendPingIfDue() {
    if (!g_sess.transport || ElapsedMs(g_sess.lastPingTx) < 500) return;
    g_sess.lastPingTx = Clock::now();
    net::PingPacket pkt = {};
    pkt.hdr = MakeHeader(net::MsgType::kPing);
    pkt.timestampUs = static_cast<uint64_t>(NowUs());
    g_sess.transport->Send(&pkt, sizeof(pkt));
}

void SendInputWindow(uint32_t latestFrame) {
    net::InputPacket pkt = {};
    pkt.hdr = MakeHeader(net::MsgType::kInputFrame);
    pkt.latestFrame = latestFrame;
    uint8_t count = 0;
    for (uint8_t i = 0; i < 4; ++i) {
        if (i > latestFrame) break;
        const uint32_t f = latestFrame - i;
        net::CompactPad p = net::NeutralCompactPad();
        if (!HasInput(g_sess.localRing, f, &p)) break;
        pkt.frames[count++] = p;
    }
    if (count == 0) return;
    pkt.frameCount = count;
    pkt.localFps = static_cast<uint8_t>(std::clamp(g_sess.localFps.load(std::memory_order_relaxed), 0, 255));
    pkt.localCapFpsDiv2 =
        static_cast<uint8_t>(std::clamp((g_sess.localCapFps.load(std::memory_order_relaxed) + 1) / 2, 1, 255));
    if (g_sess.isHost && g_sess.lastSwitchFrame != 0 &&
        g_sess.simFrame <= g_sess.lastSwitchFrame + g_sess.delayFrames + 12u) {
        pkt.targetHz = g_sess.lastSwitchHz;
        pkt.rateSwitchFrame = g_sess.lastSwitchFrame;
    } else {
        pkt.targetHz = 0;
        pkt.rateSwitchFrame = 0;
    }
    pkt.syncFrame = g_sess.lastSyncFrame;
    pkt.syncHash = g_sess.lastSyncHash;
    g_sess.transport->Send(&pkt, sizeof(pkt));
}

void SendLatestInputs(bool fullHistory = false) {
    if (!g_sess.transport || !g_sess.haveSentInput) return;
    SendInputWindow(g_sess.lastSentInputFrame);
    // When resending on a stall or load barrier, also cover older frames in the delay window (up to 12 frames)
    // so a dropped packet with delay >= 4 can never deadlock waiting for a frame outside the 4-frame window.
    if (fullHistory) {
        if (g_sess.lastSentInputFrame >= 4u) SendInputWindow(g_sess.lastSentInputFrame - 4u);
        if (g_sess.delayFrames >= 6u && g_sess.lastSentInputFrame >= 8u) {
            SendInputWindow(g_sess.lastSentInputFrame - 8u);
        }
    }
}

void WriteDesyncFile(uint32_t frame, const SyncState& local, const net::SyncDiagPacket* remote) {
    if (g_sess.desyncDir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(g_sess.desyncDir, ec);
    const std::string path = g_sess.desyncDir + "/desync_" + (g_sess.isHost ? "host" : "guest") + "_F" +
                             std::to_string(frame) + ".txt";
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "role=" << (g_sess.isHost ? "host" : "guest") << "\n";
    out << "frame=" << frame << "\n";
    out << std::hex;
    out << "local.combined=0x" << local.Combined() << " hRng=0x" << local.hRng << " hHeroes=0x" << local.hHeroes
        << " hWorld=0x" << local.hWorld << "\n";
    out << std::dec;
    out << "local.hero0=(" << local.hero0Pos[0] << "," << local.hero0Pos[1] << "," << local.hero0Pos[2] << ")\n";
    out << "local.hero1=(" << local.hero1Pos[0] << "," << local.hero1Pos[1] << "," << local.hero1Pos[2] << ")\n";
    if (remote) {
        out << std::hex;
        out << "remote.hRng=0x" << remote->hRng << " hHeroes=0x" << remote->hHeroes << " hWorld=0x" << remote->hWorld
            << "\n";
        out << std::dec;
        out << "remote.hero0=(" << remote->hero0Pos[0] << "," << remote->hero0Pos[1] << "," << remote->hero0Pos[2]
            << ")\n";
        out << "remote.hero1=(" << remote->hero1Pos[0] << "," << remote->hero1Pos[1] << "," << remote->hero1Pos[2]
            << ")\n";
    }
}

void CheckRemoteSyncHash(uint32_t remoteSyncFrame, uint64_t remoteSyncHash) {
    if (remoteSyncFrame == 0) return;
    SyncCheckpoint& cp = g_sess.syncHistory[(remoteSyncFrame / net::kSyncCheckIntervalFrames) % kSyncHistorySize];
    if (!cp.valid || cp.frame != remoteSyncFrame || cp.checked) return;
    cp.checked = true;
    if (cp.combined == remoteSyncHash) return;

    ++g_sess.desyncCount;
    DOTD_LOG("coop: DESYNC DETECTED at frame %u! local=0x%016llx remote=0x%016llx (total=%u)", remoteSyncFrame,
             static_cast<unsigned long long>(cp.combined), static_cast<unsigned long long>(remoteSyncHash),
             g_sess.desyncCount);
    UpdateTitle(std::string("Dawn of the Dragon (Co-op ") + (g_sess.isHost ? "Host" : "Guest") + " | DESYNC @ F" +
                std::to_string(remoteSyncFrame) + ")");

    net::SyncDiagPacket diag = {};
    diag.hdr = MakeHeader(net::MsgType::kSyncDiag);
    diag.frame = remoteSyncFrame;
    diag.hRng = cp.state.hRng;
    diag.hHeroes = cp.state.hHeroes;
    diag.hWorld = cp.state.hWorld;
    std::memcpy(diag.hero0Pos, cp.state.hero0Pos, sizeof(diag.hero0Pos));
    std::memcpy(diag.hero1Pos, cp.state.hero1Pos, sizeof(diag.hero1Pos));
    if (g_sess.transport) g_sess.transport->Send(&diag, sizeof(diag));
    WriteDesyncFile(remoteSyncFrame, cp.state, nullptr);
}

void HandleSyncDiag(const net::SyncDiagPacket& diag) {
    SyncCheckpoint& cp = g_sess.syncHistory[(diag.frame / net::kSyncCheckIntervalFrames) % kSyncHistorySize];
    if (!cp.valid || cp.frame != diag.frame) return;
    DOTD_LOG("coop: DESYNC DIFF @ F%u | RNG:%s HEROES:%s WORLD:%s | Spyro d=(%.3f,%.3f,%.3f) Cynder d=(%.3f,%.3f,%.3f)",
             diag.frame, cp.state.hRng == diag.hRng ? "OK" : "DIFF",
             cp.state.hHeroes == diag.hHeroes ? "OK" : "DIFF", cp.state.hWorld == diag.hWorld ? "OK" : "DIFF",
             cp.state.hero0Pos[0] - diag.hero0Pos[0], cp.state.hero0Pos[1] - diag.hero0Pos[1],
             cp.state.hero0Pos[2] - diag.hero0Pos[2], cp.state.hero1Pos[0] - diag.hero1Pos[0],
             cp.state.hero1Pos[1] - diag.hero1Pos[1], cp.state.hero1Pos[2] - diag.hero1Pos[2]);
    WriteDesyncFile(diag.frame, cp.state, &diag);
}

// Drains incoming UDP packets; returns false if peer sent GOODBYE.
bool DrainPackets(uint32_t* outPeerBarrierId = nullptr) {
    if (!g_sess.transport || !g_sess.transport->IsOpen()) return false;
    uint8_t buf[1500];
    while (true) {
        net::Endpoint from = {};
        const int len = g_sess.transport->Recv(buf, sizeof(buf), &from);
        if (len < 0) return false;
        if (len == 0) break;
        net::PacketHeader hdr = {};
        if (!ValidHeader(buf, len, &hdr)) continue;
        if (hdr.sessionId != g_sess.sessionId) continue;
        const net::Endpoint activePeer = g_sess.transport->Peer();
        if (activePeer.Valid() && from != activePeer) continue;
        g_sess.lastPacketRx = Clock::now();

        const auto type = static_cast<net::MsgType>(hdr.type);
        if (type == net::MsgType::kInputFrame && len >= static_cast<int>(sizeof(net::InputPacket))) {
            net::InputPacket pkt = {};
            std::memcpy(&pkt, buf, sizeof(pkt));
            const uint8_t count = std::min<uint8_t>(pkt.frameCount, 4);
            for (uint8_t i = 0; i < count; ++i) {
                if (i > pkt.latestFrame) break;
                const uint32_t f = pkt.latestFrame - i;
                // Ignore stale packets far behind the ring.
                if (f + kInputRingSize / 2 < g_sess.simFrame) continue;
                StoreInput(g_sess.remoteRing, f, pkt.frames[i]);
            }
            if (!g_sess.haveRemoteFrame || pkt.latestFrame > g_sess.lastRemoteFrame) {
                g_sess.lastRemoteFrame = pkt.latestFrame;
                g_sess.haveRemoteFrame = true;
            }
            if (pkt.localFps > 0) g_sess.remoteFps.store(pkt.localFps, std::memory_order_relaxed);
            if (pkt.localCapFpsDiv2 > 0) {
                g_sess.remoteCapFps.store(static_cast<int>(pkt.localCapFpsDiv2) * 2, std::memory_order_relaxed);
            }
            if (!g_sess.isHost && ValidStepHz(pkt.targetHz) && pkt.rateSwitchFrame >= g_sess.simFrame &&
                pkt.rateSwitchFrame > g_sess.lastAppliedSwitchFrame && pkt.rateSwitchFrame != g_sess.pendingSwitchFrame) {
                g_sess.pendingSwitchFrame = pkt.rateSwitchFrame;
                g_sess.pendingSwitchHz = pkt.targetHz;
                DOTD_LOG("coop: received scheduled tick rate -> %u Hz at frame %u (cur=%u)",
                         static_cast<unsigned>(pkt.targetHz), pkt.rateSwitchFrame, g_sess.simFrame);
            }
            CheckRemoteSyncHash(pkt.syncFrame, pkt.syncHash);
        } else if (type == net::MsgType::kPing && len >= static_cast<int>(sizeof(net::PingPacket))) {
            net::PingPacket ping = {};
            std::memcpy(&ping, buf, sizeof(ping));
            ping.hdr = MakeHeader(net::MsgType::kPong);
            g_sess.transport->Send(&ping, sizeof(ping));
        } else if (type == net::MsgType::kPong && len >= static_cast<int>(sizeof(net::PingPacket))) {
            net::PingPacket pong = {};
            std::memcpy(&pong, buf, sizeof(pong));
            const int64_t rttUs = NowUs() - static_cast<int64_t>(pong.timestampUs);
            if (rttUs >= 0 && rttUs < 10000000) {
                g_sess.rttMs.store(static_cast<int>(rttUs / 1000), std::memory_order_relaxed);
            }
        } else if (type == net::MsgType::kLoadBarrier && len >= static_cast<int>(sizeof(net::LoadBarrierPacket))) {
            net::LoadBarrierPacket lb = {};
            std::memcpy(&lb, buf, sizeof(lb));
            if (lb.barrierId > g_sess.peerBarrierSeq) g_sess.peerBarrierSeq = lb.barrierId;
            if (outPeerBarrierId != nullptr) *outPeerBarrierId = g_sess.peerBarrierSeq;
        } else if (type == net::MsgType::kSyncDiag && len >= static_cast<int>(sizeof(net::SyncDiagPacket))) {
            net::SyncDiagPacket diag = {};
            std::memcpy(&diag, buf, sizeof(diag));
            HandleSyncDiag(diag);
        } else if (type == net::MsgType::kStartGo && len >= static_cast<int>(sizeof(net::StartGoPacket))) {
            net::StartGoPacket goIn = {};
            std::memcpy(&goIn, buf, sizeof(goIn));
            if (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kGuestCatchup) {
                if (goIn.ack != 0) g_sess.rejoinHostAcked = true;
            } else {
                // Peer missed our final START_GO ack; resend once.
                net::StartGoPacket go = {};
                go.hdr = MakeHeader(net::MsgType::kStartGo);
                go.ack = 1;
                g_sess.transport->Send(&go, sizeof(go));
            }
        } else if (type == net::MsgType::kGoodbye) {
            DOTD_LOG("coop: partner sent GOODBYE");
            return false;
        }
    }
    return true;
}

void SeedNeutralRingFrom(uint32_t startFrame) {
    g_sess.localRing = {};
    g_sess.remoteRing = {};
    g_sess.haveSentInput = false;
    g_sess.haveRemoteFrame = false;
    const net::CompactPad neutral = net::NeutralCompactPad();
    for (uint32_t f = 0; f < g_sess.delayFrames; ++f) {
        StoreInput(g_sess.localRing, startFrame + f, neutral);
        StoreInput(g_sess.remoteRing, startFrame + f, neutral);
    }
}

bool UnpackHostBundleForGuest(const std::vector<uint8_t>& bundle, uint32_t expectedCrc) {
    g_sess.guestTempSaveDir = net::CreateGuestTempSaveDir();
    g_sess.catchupHistory.clear();
    g_sess.catchupTargetFrame = 0;
    g_sess.catchupWasSoloAi = false;
    g_sess.catchupSentStartGo = false;
    g_sess.rejoinHostAcked = false;
    if (net::IsRejoinBundle(bundle)) {
        uint32_t targetFrame = 0;
        std::vector<uint8_t> initSave;
        uint32_t initSaveCrc = 0;
        if (!net::UnpackRejoinBundle(bundle, expectedCrc, &targetFrame, &initSave, &initSaveCrc,
                                     &g_sess.catchupHistory)) {
            DOTD_LOG("coop: ERROR: received corrupted REJOIN bundle from Host");
            return false;
        }
        if (!initSave.empty() && !net::UnpackSaveFolder(initSave, initSaveCrc, g_sess.guestTempSaveDir)) {
            DOTD_LOG("coop: ERROR: received corrupted initial save inside REJOIN bundle");
            return false;
        }
        g_sess.catchupTargetFrame = targetFrame;
        DOTD_LOG("coop: REJOIN bundle unpacked (save=%zu bytes, catching up %u frames)", initSave.size(), targetFrame);
    } else {
        if (!net::UnpackSaveFolder(bundle, expectedCrc, g_sess.guestTempSaveDir)) {
            DOTD_LOG("coop: ERROR: received corrupted save bundle from Host");
            return false;
        }
    }
    dotd::platform::SetSaveDataRoot(g_sess.guestTempSaveDir.c_str());
    return true;
}

void FallbackHostToSoloAi(const char* reason) {
    DOTD_LOG("coop: %s - switching Host back to solo mode (Cynder returns to AI partner; rejoin stays available)",
             reason);
    g_soloFallbackPending.store(true, std::memory_order_release);
    // Keep deterministic clock, push audio, and input history active so Host can seamlessly re-open a room
    // and let Partner rejoin mid-level via fast-forward catch-up!
    g_sess.phase.store(Session::Phase::kSoloAfterCoop, std::memory_order_release);
    g_sess.active.store(true, std::memory_order_release);
    g_sess.webPendingBarrierSeq = 0;
    g_sess.webSampledForFrame = false;
    g_sess.pendingSwitchFrame = 0;
    g_sess.pendingSwitchHz = 0;
    g_sess.webHs = {};
    if (g_sess.upnpMappedPort != 0) {
        net::UpnpUnmapUdpPort(g_sess.upnpMappedPort);
        g_sess.upnpMappedPort = 0;
    }
    if (g_sess.transport) {
        g_sess.transport->Close();
        g_sess.transport.reset();
    }
    if (!g_sess.headless && g_sess.currentHz.load(std::memory_order_relaxed) < 60 &&
        g_sess.fpsMode != Config::CoopFpsMode::kLock30) {
        ApplyRateSwitch(60);
    }
    NotifyWebPauseState(0, 0);
    UpdateTitle("The Legend of Spyro: Dawn of the Dragon (Solo - Partner Disconnected)");
}

void SendGoodbye(uint8_t reason) {
    if (!g_sess.transport || !g_sess.transport->IsOpen()) return;
    net::GoodbyePacket pkt = {};
    pkt.hdr = MakeHeader(net::MsgType::kGoodbye);
    pkt.reason = reason;
    for (int i = 0; i < 3; ++i) g_sess.transport->Send(&pkt, sizeof(pkt));
}

void OnCoopExitEvent(uint64_t status, uint64_t, void*) {
    if (status == CELL_SYSUTIL_REQUEST_EXITGAME) g_sess.exitRequested = true;
}

void OnWebRtcRoomReady(const std::string& code) {
    g_sess.roomCode = code;
    dotd::platform::android_bridge::NotifyCoopRoomCode(code.c_str());
    UpdateTitle("Dawn of the Dragon - Co-op Host | ROOM CODE: " + code + " (waiting for Partner...)");
}

bool RunHostHandshake(Config& cfg) {
    g_sess.sessionId = static_cast<uint32_t>((NowUs() ^ 0x9e3779b9u) | 1u);
    g_sess.delayFrames = static_cast<uint32_t>(std::clamp(cfg.coopDelay, 1, 8));
    g_sess.usingWebRtc = cfg.coopUseRoom;
    g_sess.roomCode.clear();

    if (cfg.coopUseRoom) {
        auto rtc = std::make_unique<net::WebRtcTransport>();
        UpdateTitle("Dawn of the Dragon - Co-op Host: creating WebRTC Room Code...");
        std::string code;
        if (!rtc->ConnectHost(cfg.coopSignalUrl, cfg.coopRoomCode, cfg.coopTimeoutSec, &code, &OnWebRtcRoomReady,
                              &PumpHostEventsIfWindowed, &ShouldAbortWait)) {
            return false;
        }
        g_sess.roomCode = code;
        g_sess.transport = std::move(rtc);
    } else {
        auto udp = std::make_unique<net::UdpTransport>();
        const uint16_t port = static_cast<uint16_t>(cfg.coopPort);
        if (!udp->Open(port)) {
            DOTD_LOG("coop: ERROR: failed to bind UDP port %u", static_cast<unsigned>(port));
            return false;
        }
        const std::string lanIp = net::GetLocalLanIpv4();
        if (!cfg.coopNoUpnp) {
            DOTD_LOG("coop: attempting automatic UPnP port forwarding for UDP %u...", static_cast<unsigned>(port));
            const net::UpnpResult upnp = net::UpnpMapUdpPort(port, &udp->Socket(), "DotD Co-op");
            if (upnp.status == net::UpnpStatus::kOk) {
                g_sess.upnpMappedPort = upnp.mappedPort;
                DOTD_LOG("coop: UPnP OK (%s) - Share Public IP: %s:%u (LAN: %s:%u)", upnp.detail.c_str(),
                         upnp.externalIp.c_str(), static_cast<unsigned>(port), lanIp.c_str(),
                         static_cast<unsigned>(port));
            } else if (upnp.status == net::UpnpStatus::kCgnatOrDoubleNat) {
                g_sess.upnpMappedPort = upnp.mappedPort;  // still unmap on exit
                DOTD_LOG("coop: WARNING: Double-NAT or ISP CGNAT detected (%s). Direct internet UDP may not reach "
                         "you; use Room Code (WebRTC) or LAN (%s:%u).",
                         upnp.detail.c_str(), lanIp.c_str(), static_cast<unsigned>(port));
            } else {
                DOTD_LOG("coop: UPnP unavailable (%s). LAN (%s:%u) works directly; WAN can use Room Code (WebRTC) or "
                         "forward UDP %u.",
                         upnp.detail.c_str(), lanIp.c_str(), static_cast<unsigned>(port), static_cast<unsigned>(port));
            }
        } else {
            DOTD_LOG("coop: UPnP skipped (--coop-no-upnp); listening on UDP %u (LAN: %s:%u)",
                     static_cast<unsigned>(port), lanIp.c_str(), static_cast<unsigned>(port));
        }
        g_sess.transport = std::move(udp);
    }

    // Pack Host's SaveDataRoot() once before Guest connects.
    std::vector<uint8_t> saveBytes;
    uint32_t saveCrc = 0;
    const std::string saveRoot = dotd::platform::SaveDataRoot();
    if (!net::PackSaveFolder(saveRoot, &saveBytes, &saveCrc)) {
        DOTD_LOG("coop: ERROR: failed to pack Host save folder '%s'", saveRoot.c_str());
        return false;
    }
    g_sess.initialSaveBytes = saveBytes;
    g_sess.initialSaveCrc = saveCrc;
    g_sess.history.clear();
    g_sess.history.reserve(8192);
    const uint16_t chunkCount =
        static_cast<uint16_t>((saveBytes.size() + net::kSaveChunkMaxBytes - 1) / net::kSaveChunkMaxBytes);
    if (cfg.coopUseRoom) {
        DOTD_LOG("coop: packed Host saves (%u bytes, %u chunks, crc=0x%08x); syncing over WebRTC room %s...",
                 static_cast<unsigned>(saveBytes.size()), static_cast<unsigned>(chunkCount), saveCrc,
                 g_sess.roomCode.c_str());
        UpdateTitle("Dawn of the Dragon - Co-op Host: syncing saves (" + g_sess.roomCode + ")...");
    } else {
        DOTD_LOG("coop: packed Host saves (%u bytes, %u chunks, crc=0x%08x); waiting for Partner on UDP %u...",
                 static_cast<unsigned>(saveBytes.size()), static_cast<unsigned>(chunkCount), saveCrc,
                 static_cast<unsigned>(cfg.coopPort));
        UpdateTitle("Dawn of the Dragon - Co-op Host: waiting for Partner on UDP " + std::to_string(cfg.coopPort) +
                    "...");
    }

    constexpr uint16_t kSaveWindow = 32;
    const auto deadline = Clock::now() + std::chrono::seconds(std::max(5, cfg.coopTimeoutSec));
    bool guestAccepted = false;
    bool saveDone = false;
    bool guestGo = false;
    uint16_t windowBase = 0;  // first unacked chunk (Guest ACKs cumulative nextExpectedChunk)
    uint16_t nextSend = 0;
    auto lastTx = Clock::now() - std::chrono::seconds(1);
    uint8_t buf[1500];

    auto sendChunk = [&](uint16_t idx) {
        net::SaveChunkPacket cp = {};
        cp.hdr = MakeHeader(net::MsgType::kSaveChunk);
        cp.chunkIndex = idx;
        const size_t offset = static_cast<size_t>(idx) * net::kSaveChunkMaxBytes;
        const size_t chunkLen = std::min<size_t>(net::kSaveChunkMaxBytes, saveBytes.size() - offset);
        cp.chunkLen = static_cast<uint16_t>(chunkLen);
        std::memcpy(cp.data, saveBytes.data() + offset, chunkLen);
        g_sess.transport->Send(&cp, sizeof(net::PacketHeader) + 4 + chunkLen);
    };

    while (Clock::now() < deadline && !ShouldAbortWait()) {
        PumpHostEventsIfWindowed();
        while (true) {
            net::Endpoint from = {};
            const int len = g_sess.transport->Recv(buf, sizeof(buf), &from);
            if (len < 0) return false;
            if (len == 0) break;
            net::PacketHeader hdr = {};
            if (!ValidHeader(buf, len, &hdr)) continue;
            const auto type = static_cast<net::MsgType>(hdr.type);
            if (type == net::MsgType::kHello && len >= static_cast<int>(sizeof(net::HelloPacket))) {
                net::HelloPacket hello = {};
                std::memcpy(&hello, buf, sizeof(hello));
                const bool versionOk = (hello.buildTag == DOTD_BUILD_TAG);
                net::WelcomePacket wel = {};
                wel.hdr = MakeHeader(net::MsgType::kWelcome);
                wel.buildTag = DOTD_BUILD_TAG;
                wel.accepted = versionOk ? 1 : 0;
                wel.delayFrames = static_cast<uint8_t>(g_sess.delayFrames);
                wel.language = static_cast<uint8_t>(cfg.language & 0xff);
                wel.enterButton = static_cast<uint8_t>(cfg.enterButton & 0xff);
                wel.saveTotalBytes = static_cast<uint32_t>(saveBytes.size());
                wel.saveCrc32 = saveCrc;
                wel.saveChunkCount = chunkCount;
                wel.fpsMode = static_cast<uint8_t>(cfg.coopFpsMode);
                wel.initialHz = (cfg.coopFpsMode == Config::CoopFpsMode::kLock30) ? 30u : 60u;
                g_sess.transport->SendTo(from, &wel, sizeof(wel));
                if (!versionOk) {
                    DOTD_LOG("coop: rejected Guest %s (build mismatch: Host=0x%08x Guest=0x%08x - click Build to "
                             "update!)",
                             from.ToString().c_str(), DOTD_BUILD_TAG, hello.buildTag);
                } else if (!guestAccepted) {
                    g_sess.transport->SetPeer(from);
                    guestAccepted = true;
                    windowBase = 0;
                    nextSend = 0;
                    DOTD_LOG("coop: Guest %s connected! Syncing saves (%u bytes)...",
                             g_sess.transport->PeerLabel().c_str(), static_cast<unsigned>(saveBytes.size()));
                    UpdateTitle("Dawn of the Dragon - Co-op Host: syncing saves with Partner...");
                }
            } else if (guestAccepted && (!g_sess.transport->Peer().Valid() || from == g_sess.transport->Peer()) &&
                       hdr.sessionId == g_sess.sessionId) {
                if (type == net::MsgType::kSaveAck && len >= static_cast<int>(sizeof(net::SaveAckPacket))) {
                    net::SaveAckPacket ack = {};
                    std::memcpy(&ack, buf, sizeof(ack));
                    if (ack.complete != 0) {
                        saveDone = true;
                        DOTD_LOG("coop: Guest confirmed save bundle; sending START_GO");
                    } else if (ack.chunkIndex > windowBase) {
                        windowBase = std::min<uint16_t>(ack.chunkIndex, chunkCount);
                        lastTx = Clock::now();
                    }
                } else if (type == net::MsgType::kStartGo && len >= static_cast<int>(sizeof(net::StartGoPacket))) {
                    guestGo = true;
                    net::StartGoPacket go = {};
                    go.hdr = MakeHeader(net::MsgType::kStartGo);
                    go.ack = 1;
                    for (int k = 0; k < 3; ++k) g_sess.transport->Send(&go, sizeof(go));
                    break;
                }
            }
        }
        if (guestGo) break;

        if (guestAccepted && !saveDone && windowBase < chunkCount) {
            // Fill sliding window of up to 32 chunks in flight; retransmit window on kSaveRetransmitMs stall.
            if (ElapsedMs(lastTx) >= kSaveRetransmitMs) {
                nextSend = windowBase;
                lastTx = Clock::now();
            }
            while (nextSend < chunkCount && (nextSend - windowBase) < kSaveWindow) {
                sendChunk(nextSend++);
                lastTx = Clock::now();
            }
        } else if (guestAccepted && saveDone && ElapsedMs(lastTx) >= 60) {
            lastTx = Clock::now();
            net::StartGoPacket go = {};
            go.hdr = MakeHeader(net::MsgType::kStartGo);
            go.ack = 0;
            g_sess.transport->Send(&go, sizeof(go));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (!guestGo) {
        DOTD_LOG("coop: Host handshake %s", ShouldAbortWait() ? "cancelled" : "timed out waiting for Partner");
        return false;
    }
    return true;
}

bool RunGuestHandshake(Config& cfg) {
    g_sess.usingWebRtc = cfg.coopUseRoom;
    g_sess.roomCode = cfg.coopRoomCode;
    if (cfg.coopUseRoom) {
        auto rtc = std::make_unique<net::WebRtcTransport>();
        UpdateTitle("Dawn of the Dragon - Co-op Guest: joining room " + cfg.coopRoomCode + "...");
        if (!rtc->ConnectGuest(cfg.coopSignalUrl, cfg.coopRoomCode, cfg.coopTimeoutSec, &PumpHostEventsIfWindowed,
                               &ShouldAbortWait)) {
            return false;
        }
        g_sess.transport = std::move(rtc);
        DOTD_LOG("coop: WebRTC connected to room %s (build=0x%08x); starting D2P1 handshake...",
                 cfg.coopRoomCode.c_str(), DOTD_BUILD_TAG);
    } else {
        net::Endpoint hostEp = {};
        if (!net::ParseEndpoint(cfg.coopAddress, static_cast<uint16_t>(cfg.coopPort), &hostEp)) {
            DOTD_LOG("coop: ERROR: invalid Host address '%s:%d'", cfg.coopAddress.c_str(), cfg.coopPort);
            return false;
        }
        auto udp = std::make_unique<net::UdpTransport>();
        if (!udp->Open(0)) {
            DOTD_LOG("coop: ERROR: failed to open Guest UDP socket");
            return false;
        }
        udp->SetPeer(hostEp);
        g_sess.transport = std::move(udp);
        DOTD_LOG("coop: connecting to Host %s (build=0x%08x)...", hostEp.ToString().c_str(), DOTD_BUILD_TAG);
        UpdateTitle("Dawn of the Dragon - Co-op Guest: connecting to " + hostEp.ToString() + "...");
    }

    const auto deadline = Clock::now() + std::chrono::seconds(std::max(5, cfg.coopTimeoutSec));
    bool gotWelcome = false;
    bool saveDone = false;
    bool started = false;
    uint32_t saveTotalBytes = 0;
    uint32_t saveCrc = 0;
    uint16_t saveChunkCount = 0;
    uint16_t expectedChunk = 0;
    std::vector<uint8_t> saveBuf;
    auto lastTx = Clock::now() - std::chrono::seconds(1);
    uint8_t buf[1500];

    while (Clock::now() < deadline && !ShouldAbortWait()) {
        PumpHostEventsIfWindowed();
        bool needAck = false;
        while (true) {
            net::Endpoint from = {};
            const int len = g_sess.transport->Recv(buf, sizeof(buf), &from);
            if (len < 0) return false;
            if (len == 0) break;
            if (g_sess.transport->Peer().Valid() && from != g_sess.transport->Peer()) continue;
            net::PacketHeader hdr = {};
            if (!ValidHeader(buf, len, &hdr)) continue;
            const auto type = static_cast<net::MsgType>(hdr.type);
            if (type == net::MsgType::kWelcome && len >= static_cast<int>(sizeof(net::WelcomePacket))) {
                net::WelcomePacket wel = {};
                std::memcpy(&wel, buf, sizeof(wel));
                if (wel.accepted == 0) {
                    DOTD_LOG("coop: ERROR: Version mismatch! Host is build 0x%08x, you are build 0x%08x - click "
                             "Build in the launcher to update!",
                             wel.buildTag, DOTD_BUILD_TAG);
                    return false;
                }
                if (!gotWelcome) {
                    gotWelcome = true;
                    g_sess.sessionId = wel.hdr.sessionId;
                    g_sess.delayFrames = std::clamp<uint32_t>(wel.delayFrames, 1, 8);
                    cfg.language = wel.language;
                    cfg.enterButton = wel.enterButton;
                    cfg.coopFpsMode = static_cast<Config::CoopFpsMode>(std::min<uint8_t>(wel.fpsMode, 4));
                    g_sess.fpsMode = cfg.coopFpsMode;
                    const int initHz = ValidStepHz(wel.initialHz) ? static_cast<int>(wel.initialHz) : 60;
                    g_sess.currentHz.store(initHz, std::memory_order_relaxed);
                    MutableConfig().language = cfg.language;
                    MutableConfig().enterButton = cfg.enterButton;
                    MutableConfig().coopFpsMode = cfg.coopFpsMode;
                    saveTotalBytes = wel.saveTotalBytes;
                    saveCrc = wel.saveCrc32;
                    saveChunkCount = wel.saveChunkCount;
                    saveBuf.clear();
                    saveBuf.reserve(saveTotalBytes);
                    expectedChunk = 0;
                    DOTD_LOG("coop: accepted by Host (delay=%u, fps=%s @ %dHz, lang=%d, save=%u bytes)",
                             g_sess.delayFrames, FpsModeName(g_sess.fpsMode), initHz, cfg.language, saveTotalBytes);
                    if (saveChunkCount == 0) {
                        g_sess.guestTempSaveDir = net::CreateGuestTempSaveDir();
                        dotd::platform::SetSaveDataRoot(g_sess.guestTempSaveDir.c_str());
                        saveDone = true;
                    }
                }
            } else if (gotWelcome && hdr.sessionId == g_sess.sessionId) {
                if (type == net::MsgType::kSaveChunk && len >= static_cast<int>(sizeof(net::PacketHeader) + 4)) {
                    net::SaveChunkPacket cp = {};
                    const size_t copyLen = std::min<size_t>(static_cast<size_t>(len), sizeof(cp));
                    std::memcpy(&cp, buf, copyLen);
                    if (!saveDone && cp.chunkIndex == expectedChunk && cp.chunkLen <= net::kSaveChunkMaxBytes &&
                        copyLen >= sizeof(net::PacketHeader) + 4 + cp.chunkLen) {
                        saveBuf.insert(saveBuf.end(), cp.data, cp.data + cp.chunkLen);
                        ++expectedChunk;
                        needAck = true;
                        if (expectedChunk >= saveChunkCount) {
                            if (saveBuf.size() != saveTotalBytes || !UnpackHostBundleForGuest(saveBuf, saveCrc)) {
                                return false;
                            }
                            saveDone = true;
                            if (g_sess.catchupTargetFrame > 0) {
                                // Rejoin: acknowledge bundle and start fast-forwarding immediately (START_GO happens at targetFrame).
                                net::SaveAckPacket ack = {};
                                ack.hdr = MakeHeader(net::MsgType::kSaveAck);
                                ack.chunkIndex = saveChunkCount;
                                ack.complete = 1;
                                for (int k = 0; k < 3; ++k) g_sess.transport->Send(&ack, sizeof(ack));
                                started = true;
                                break;
                            }
                            DOTD_LOG("coop: Host saves unpacked to temp folder (your local saves are untouched)");
                        }
                    } else if (cp.chunkIndex < expectedChunk) {
                        needAck = true;
                    }
                } else if (type == net::MsgType::kStartGo && len >= static_cast<int>(sizeof(net::StartGoPacket))) {
                    if (saveDone) {
                        net::StartGoPacket go = {};
                        go.hdr = MakeHeader(net::MsgType::kStartGo);
                        go.ack = 1;
                        for (int k = 0; k < 3; ++k) g_sess.transport->Send(&go, sizeof(go));
                        started = true;
                        break;
                    }
                }
            }
        }
        if (started) break;
        if (needAck) {
            net::SaveAckPacket ack = {};
            ack.hdr = MakeHeader(net::MsgType::kSaveAck);
            ack.chunkIndex = expectedChunk;  // cumulative next-expected chunk index
            ack.complete = saveDone ? 1 : 0;
            g_sess.transport->Send(&ack, sizeof(ack));
        }

        if (ElapsedMs(lastTx) >= 100) {
            lastTx = Clock::now();
            if (!gotWelcome) {
                net::HelloPacket hello = {};
                hello.hdr.magic = net::kCoopMagic;
                hello.hdr.version = net::kCoopProtocolVersion;
                hello.hdr.type = static_cast<uint8_t>(net::MsgType::kHello);
                hello.buildTag = DOTD_BUILD_TAG;
                hello.requestedDelay = static_cast<uint8_t>(std::clamp(cfg.coopDelay, 1, 8));
                g_sess.transport->Send(&hello, sizeof(hello));
            } else if (saveDone) {
                net::SaveAckPacket ack = {};
                ack.hdr = MakeHeader(net::MsgType::kSaveAck);
                ack.chunkIndex = saveChunkCount;
                ack.complete = 1;
                g_sess.transport->Send(&ack, sizeof(ack));
                net::StartGoPacket go = {};
                go.hdr = MakeHeader(net::MsgType::kStartGo);
                go.ack = 0;
                g_sess.transport->Send(&go, sizeof(go));
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (!started) {
        DOTD_LOG("coop: Guest handshake %s", ShouldAbortWait() ? "cancelled" : "timed out connecting to Host");
        return false;
    }
    return true;
}

}  // namespace

bool IsActive() { return g_sess.active.load(std::memory_order_acquire); }
bool IsLiveCoop() {
    return IsActive() && g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kLive;
}
bool ShouldAuto2P() {
    if (!IsActive()) return false;
    const auto ph = g_sess.phase.load(std::memory_order_acquire);
    if (ph == Session::Phase::kLive) return true;
    if (ph == Session::Phase::kGuestCatchup && g_sess.simFrame < g_sess.catchupHistory.size()) {
        return (g_sess.catchupHistory[g_sess.simFrame].flags & net::kRecordedFlagSoloAi) == 0;
    }
    return false;
}
bool IsFastForwarding() {
    return IsActive() && g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kGuestCatchup;
}
bool CanHostRejoin() {
    return IsActive() && g_sess.isHost &&
           g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kSoloAfterCoop &&
           g_sess.simFrame <= g_sess.history.size();
}
int LocalPort() { return IsActive() ? (g_sess.isHost ? 0 : 1) : -1; }
uint32_t CurrentFrame() { return g_sess.simFrame; }
uint32_t DesyncCount() { return g_sess.desyncCount; }
uint64_t LastSyncHash() { return g_sess.lastSyncHash; }

bool GetPlayerFps(int* outP1Fps, int* outP2Fps, int* outRttMs) {
    if (!IsLiveCoop()) return false;
    const int local = g_sess.localFps.load(std::memory_order_relaxed);
    const int remote = g_sess.remoteFps.load(std::memory_order_relaxed);
    if (outP1Fps != nullptr) *outP1Fps = g_sess.isHost ? local : remote;
    if (outP2Fps != nullptr) *outP2Fps = g_sess.isHost ? remote : local;
    if (outRttMs != nullptr) *outRttMs = g_sess.rttMs.load(std::memory_order_relaxed);
    return true;
}

int CurrentHz() { return IsActive() ? g_sess.currentHz.load(std::memory_order_relaxed) : 0; }

void RequestRateSwitchForTest(int hz) {
    if (IsLiveCoop() && g_sess.isHost) ScheduleRateSwitchHost(hz);
}

void SetSyncStateProvider(SyncStateProvider provider) { g_syncProvider = provider; }
void SetLocalInputProvider(PadSource provider) { g_localInputProvider = provider; }

bool InitAndHandshake(Config& cfg, bool headless) {
    if (cfg.coopMode == Config::CoopMode::kOff) return true;
    g_sess.active.store(false, std::memory_order_relaxed);
    g_sess.isHost = (cfg.coopMode == Config::CoopMode::kHost);
    g_sess.headless = headless;
    g_sess.exitRequested = false;
    g_sess.simFrame = 0;
    g_sess.barrierSeq = 0;
    g_sess.peerBarrierSeq = 0;
    g_sess.desyncCount = 0;
    g_sess.lastSyncHash = 0;
    g_sess.lastSyncFrame = 0;
    g_sess.upnpMappedPort = 0;
    g_sess.guestTempSaveDir.clear();
    g_sess.desyncDir = cfg.coopDesyncDir;
    g_sess.localRing = {};
    g_sess.remoteRing = {};
    g_sess.syncHistory = {};
    g_sess.haveSentInput = false;
    g_sess.haveRemoteFrame = false;
    g_sess.fpsMode = cfg.coopFpsMode;
    const int hostInitHz = (cfg.coopFpsMode == Config::CoopFpsMode::kLock30) ? 30 : 60;
    g_sess.currentHz.store(hostInitHz, std::memory_order_relaxed);
    g_sess.simTick240 = 0;
    g_sess.pendingSwitchFrame = 0;
    g_sess.pendingSwitchHz = 0;
    g_sess.lastSwitchFrame = 0;
    g_sess.lastSwitchHz = 0;
    g_sess.lastAppliedSwitchFrame = 0;
    ResetStatHistory();
    g_sess.stepUpCooldownWindows = 0;
    g_sess.demotionsFrom240 = 0;
    g_sess.demotionsFrom120 = 0;
    g_sess.convergedMaxHz = 240;
    g_sess.postBarrierGraceWindows = 0;
    g_sess.rttMs.store(0, std::memory_order_relaxed);
    g_sess.localFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.remoteFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.localCapFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.remoteCapFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.frameWorkStart = Clock::now();
    g_sess.fpsWindowStart = Clock::now();
    g_sess.fpsWindowWorkUs = 0;
    g_sess.fpsWindowPureWorkUs = 0;
    g_sess.fpsWindowFrames = 0;
    g_sess.frameHadLoadBarrier = false;
    g_sess.inLoadBarrier = false;

    cellSysutilRegisterCallback(3, &OnCoopExitEvent, nullptr);
    const bool ok = g_sess.isHost ? RunHostHandshake(cfg) : RunGuestHandshake(cfg);
    cellSysutilUnregisterCallback(3);
    if (!ok) {
        Shutdown();
        return false;
    }

    // Apply negotiated tick rate & timing mode identically on Host and Guest before GameMain() starts.
    const bool isRejoin = !g_sess.isHost && g_sess.catchupTargetFrame > 0 && !g_sess.catchupHistory.empty();
    if (isRejoin && ValidStepHz(g_sess.catchupHistory[0].hz)) {
        g_sess.currentHz.store(g_sess.catchupHistory[0].hz, std::memory_order_relaxed);
    }
    const int initHz = g_sess.currentHz.load(std::memory_order_relaxed);
    dotd::fps::Configure(g_sess.fpsMode != Config::CoopFpsMode::kLock60);
    cfg.fps = initHz;
    cfg.frameRate = initHz;
    MutableConfig().fps = initHz;
    MutableConfig().frameRate = initHz;
    if (!g_sess.headless) dotd::platform::SetCoopPacing(isRejoin ? 0 : initHz);
    g_sess.localFps.store(initHz, std::memory_order_relaxed);
    g_sess.remoteFps.store(initHz, std::memory_order_relaxed);

    SeedNeutralRingFrom(0);

    g_sess.lastPacketRx = Clock::now();
    g_sess.lastPingTx = Clock::now();
    g_sess.catchupLastTx = g_sess.lastPacketRx;
    g_sess.catchupLastUi = g_sess.lastPacketRx;
    g_sess.phase.store(isRejoin ? Session::Phase::kGuestCatchup : Session::Phase::kLive, std::memory_order_release);
    g_sess.active.store(true, std::memory_order_release);
    if (isRejoin) {
        dotd::gfx::gpuprof::SetSkipMask(0x007fffffu);
        NotifyWebCatchupProgress(0, g_sess.catchupTargetFrame);
    }

    dotd::platform::SetSystemTimeSource(&CoopSystemTime);
    dotd::platform::SetDeterministicRequests(true);
    dotd::platform::SetPadSource(&CoopPadSource);

    const std::string roleLabel = g_sess.isHost ? "Host (P1 Spyro)" : "Guest (P2 Cynder)";
    DOTD_LOG("coop: session %s as %s | peer=%s | delay=%u frames | fps=%s (%dHz) | build=0x%08x",
             isRejoin ? "CATCHUP" : "LIVE", roleLabel.c_str(),
             g_sess.transport ? g_sess.transport->PeerLabel().c_str() : "?", g_sess.delayFrames,
             FpsModeName(g_sess.fpsMode), initHz, DOTD_BUILD_TAG);
    UpdateTitle("Dawn of the Dragon - Co-op " + roleLabel);
    g_sess.fpsWindowStart = Clock::now();
    g_sess.frameWorkStart = g_sess.fpsWindowStart;
    return true;
}

void Shutdown() {
    g_sess.phase.store(Session::Phase::kOff, std::memory_order_release);
    dotd::gfx::gpuprof::SetSkipMask(0u);
    if (g_sess.active.exchange(false, std::memory_order_acq_rel)) {
        SendGoodbye(0);
        dotd::platform::SetPadSource(nullptr);
        dotd::platform::SetSystemTimeSource(nullptr);
        dotd::platform::SetDeterministicRequests(false);
    }
    if (g_sess.upnpMappedPort != 0) {
        net::UpnpUnmapUdpPort(g_sess.upnpMappedPort);
        g_sess.upnpMappedPort = 0;
    }
    if (g_sess.transport) {
        g_sess.transport->Close();
        g_sess.transport.reset();
    }
    if (!g_sess.guestTempSaveDir.empty()) {
        net::CleanupGuestTempSaveDir(g_sess.guestTempSaveDir);
        g_sess.guestTempSaveDir.clear();
    }
}

namespace {

bool StartHostRejoinWithTransport(std::unique_ptr<net::CoopTransport> transport, int delayFrames) {
    if (!CanHostRejoin() || !transport || !transport->IsOpen()) return false;
    std::vector<uint8_t> bundle;
    uint32_t bundleCrc = 0;
    if (!net::PackRejoinBundle(g_sess.simFrame, g_sess.initialSaveBytes, g_sess.initialSaveCrc, g_sess.history, &bundle,
                               &bundleCrc)) {
        DOTD_LOG("coop: ERROR: failed to pack REJOIN bundle at frame %u (history=%zu)", g_sess.simFrame,
                 g_sess.history.size());
        return false;
    }
    g_sess.sessionId = static_cast<uint32_t>((NowUs() ^ 0x9e3779b9u) | 1u);
    if (delayFrames >= 1 && delayFrames <= 8) g_sess.delayFrames = static_cast<uint32_t>(delayFrames);
    g_sess.transport = std::move(transport);
    g_sess.webHs = {};
    g_sess.webHs.active = true;
    g_sess.webHs.saveBytes = std::move(bundle);
    g_sess.webHs.saveTotalBytes = static_cast<uint32_t>(g_sess.webHs.saveBytes.size());
    g_sess.webHs.saveCrc = bundleCrc;
    g_sess.webHs.chunkCount = static_cast<uint16_t>(
        (g_sess.webHs.saveBytes.size() + net::kSaveChunkMaxBytes - 1) / net::kSaveChunkMaxBytes);
    g_sess.webHs.deadline = Clock::now() + std::chrono::seconds(240);
    g_sess.webHs.lastTx = Clock::now() - std::chrono::seconds(1);
    g_sess.rejoinWaitStart = Clock::now();
    g_sess.phase.store(Session::Phase::kHostRejoinWait, std::memory_order_release);
    DOTD_LOG("coop: Host awaiting Partner REJOIN at frame %u (bundle=%u bytes, %u chunks)", g_sess.simFrame,
             g_sess.webHs.saveTotalBytes, static_cast<unsigned>(g_sess.webHs.chunkCount));
    NotifyWebPauseState(3, 0);
    return true;
}

FrameStep StepHostRejoinNonBlocking() {
    auto& hs = g_sess.webHs;
    if (!hs.active || !g_sess.transport || !g_sess.transport->IsOpen() || Clock::now() >= hs.deadline) {
        DOTD_LOG("coop: Host rejoin cancelled or timed out - staying in Solo AI mode");
        FallbackHostToSoloAi("Partner rejoin aborted");
        return FrameStep::kRun;
    }
    constexpr uint16_t kSaveWindow = 32;
    auto sendChunk = [&](uint16_t idx) {
        net::SaveChunkPacket cp = {};
        cp.hdr = MakeHeader(net::MsgType::kSaveChunk);
        cp.chunkIndex = idx;
        const size_t offset = static_cast<size_t>(idx) * net::kSaveChunkMaxBytes;
        const size_t chunkLen = std::min<size_t>(net::kSaveChunkMaxBytes, hs.saveBytes.size() - offset);
        cp.chunkLen = static_cast<uint16_t>(chunkLen);
        std::memcpy(cp.data, hs.saveBytes.data() + offset, chunkLen);
        g_sess.transport->Send(&cp, sizeof(net::PacketHeader) + 4 + chunkLen);
    };

    uint8_t buf[1500];
    while (true) {
        net::Endpoint from = {};
        const int len = g_sess.transport->Recv(buf, sizeof(buf), &from);
        if (len < 0) {
            FallbackHostToSoloAi("Partner disconnected during rejoin");
            return FrameStep::kRun;
        }
        if (len == 0) break;
        net::PacketHeader hdr = {};
        if (!ValidHeader(buf, len, &hdr)) continue;
        const auto type = static_cast<net::MsgType>(hdr.type);
        if (type == net::MsgType::kHello && len >= static_cast<int>(sizeof(net::HelloPacket))) {
            net::HelloPacket hello = {};
            std::memcpy(&hello, buf, sizeof(hello));
            const bool versionOk = (hello.buildTag == DOTD_BUILD_TAG);
            const Config& cfg = GetConfig();
            net::WelcomePacket wel = {};
            wel.hdr = MakeHeader(net::MsgType::kWelcome);
            wel.buildTag = DOTD_BUILD_TAG;
            wel.accepted = versionOk ? 1 : 0;
            wel.delayFrames = static_cast<uint8_t>(g_sess.delayFrames);
            wel.language = static_cast<uint8_t>(cfg.language & 0xff);
            wel.enterButton = static_cast<uint8_t>(cfg.enterButton & 0xff);
            wel.saveTotalBytes = hs.saveTotalBytes;
            wel.saveCrc32 = hs.saveCrc;
            wel.saveChunkCount = hs.chunkCount;
            wel.fpsMode = static_cast<uint8_t>(g_sess.fpsMode);
            wel.initialHz = static_cast<uint8_t>(g_sess.currentHz.load(std::memory_order_relaxed));
            g_sess.transport->SendTo(from, &wel, sizeof(wel));
            if (!versionOk) {
                DOTD_LOG("coop: rejected rejoining Guest (build mismatch)");
                FallbackHostToSoloAi("Partner version mismatch");
                return FrameStep::kRun;
            }
            if (!hs.guestAccepted) {
                g_sess.transport->SetPeer(from);
                hs.guestAccepted = true;
                hs.windowBase = 0;
                hs.nextSend = 0;
                hs.lastTx = Clock::now();
                DOTD_LOG("coop: sending REJOIN bundle (%u bytes, %u chunks)...", hs.saveTotalBytes,
                         static_cast<unsigned>(hs.chunkCount));
            }
        } else if (hs.guestAccepted && hdr.sessionId == g_sess.sessionId) {
            if (type == net::MsgType::kSaveAck && len >= static_cast<int>(sizeof(net::SaveAckPacket))) {
                net::SaveAckPacket ack = {};
                std::memcpy(&ack, buf, sizeof(ack));
                if (ack.complete != 0) {
                    if (!hs.saveDone) {
                        hs.saveDone = true;
                        DOTD_LOG("coop: Guest received REJOIN bundle; waiting for Guest fast-forward to frame %u...",
                                 g_sess.simFrame);
                    }
                } else if (ack.chunkIndex > hs.windowBase) {
                    hs.windowBase = std::min<uint16_t>(ack.chunkIndex, hs.chunkCount);
                    hs.lastTx = Clock::now();
                }
            } else if (type == net::MsgType::kPing && len >= static_cast<int>(sizeof(net::PingPacket))) {
                net::PingPacket ping = {};
                std::memcpy(&ping, buf, sizeof(ping));
                ping.hdr = MakeHeader(net::MsgType::kPong);
                g_sess.transport->Send(&ping, sizeof(ping));
            } else if (type == net::MsgType::kStartGo && len >= static_cast<int>(sizeof(net::StartGoPacket))) {
                hs.peerGo = true;
                net::StartGoPacket go = {};
                go.hdr = MakeHeader(net::MsgType::kStartGo);
                go.ack = 1;
                for (int k = 0; k < 3; ++k) g_sess.transport->Send(&go, sizeof(go));
                break;
            } else if (type == net::MsgType::kGoodbye) {
                FallbackHostToSoloAi("Partner cancelled rejoin");
                return FrameStep::kRun;
            }
        }
    }

    if (hs.guestAccepted && !hs.saveDone && hs.windowBase < hs.chunkCount) {
        if (ElapsedMs(hs.lastTx) >= kSaveRetransmitMs) {
            hs.nextSend = hs.windowBase;
            hs.lastTx = Clock::now();
        }
        while (hs.nextSend < hs.chunkCount && (hs.nextSend - hs.windowBase) < kSaveWindow) {
            sendChunk(hs.nextSend++);
            hs.lastTx = Clock::now();
        }
    } else if (hs.guestAccepted && hs.saveDone && !hs.peerGo) {
        SendPingIfDue();
    }

    if (!hs.peerGo) {
        NotifyWebPauseState(3, ElapsedMs(g_sess.rejoinWaitStart));
        return FrameStep::kWait;
    }

    // Guest caught up to g_sess.simFrame! Resume live 2P lockstep cleanly.
    hs.active = false;
    hs.saveBytes.clear();
    SeedNeutralRingFrom(g_sess.simFrame);
    g_sess.barrierSeq = 0;
    g_sess.peerBarrierSeq = 0;
    g_sess.webPendingBarrierSeq = 0;
    g_sess.webSampledForFrame = false;
    g_sess.pendingSwitchFrame = 0;
    g_sess.pendingSwitchHz = 0;
    g_sess.lastSwitchFrame = 0;
    g_sess.lastSwitchHz = 0;
    g_sess.lastAppliedSwitchFrame = g_sess.simFrame;
    g_sess.lastPacketRx = Clock::now();
    g_sess.lastPingTx = g_sess.lastPacketRx;
    g_sess.fpsWindowStart = g_sess.lastPacketRx;
    g_sess.fpsWindowWorkUs = 0;
    g_sess.fpsWindowPureWorkUs = 0;
    g_sess.fpsWindowFrames = 0;
    g_sess.phase.store(Session::Phase::kLive, std::memory_order_release);
    NotifyWebPauseState(0, 0);
    DOTD_LOG("coop: Partner REJOINED live at frame %u! (delay=%u, hz=%d)", g_sess.simFrame, g_sess.delayFrames,
             g_sess.currentHz.load(std::memory_order_relaxed));
    UpdateTitle("Dawn of the Dragon - Co-op Host (P1 Spyro)");
    return FrameStep::kRun;
}

FrameStep StepGuestCatchupNonBlocking() {
    if (g_sess.simFrame < g_sess.catchupTargetFrame) {
        const net::RecordedFrame& rf = g_sess.catchupHistory[g_sess.simFrame];
        if (ValidStepHz(rf.hz) && rf.hz != g_sess.currentHz.load(std::memory_order_relaxed)) {
            g_sess.currentHz.store(rf.hz, std::memory_order_relaxed);
        }
        const bool isSolo = (rf.flags & net::kRecordedFlagSoloAi) != 0;
        if (isSolo && !g_sess.catchupWasSoloAi) {
            g_soloFallbackPending.store(true, std::memory_order_release);
        }
        g_sess.catchupWasSoloAi = isSolo;

        if (ElapsedMs(g_sess.catchupLastTx) >= 250) {
            g_sess.catchupLastTx = Clock::now();
            if (!DrainPackets()) {
                Shutdown();
                return FrameStep::kEnd;
            }
            SendPingIfDue();
        }
        if (ElapsedMs(g_sess.catchupLastUi) >= 60) {
            g_sess.catchupLastUi = Clock::now();
            NotifyWebCatchupProgress(g_sess.simFrame, g_sess.catchupTargetFrame);
        }
        return FrameStep::kRun;
    }

    // Reached catchupTargetFrame! Restore rendering/audio and handshake START_GO with Host.
    if (!g_sess.catchupSentStartGo) {
        g_sess.catchupSentStartGo = true;
        g_sess.catchupLastTx = Clock::now() - std::chrono::seconds(1);
        dotd::gfx::gpuprof::SetSkipMask(0u);
        const int curHz = g_sess.currentHz.load(std::memory_order_relaxed);
        if (!g_sess.headless) dotd::platform::SetCoopPacing(curHz);
        NotifyWebCatchupProgress(g_sess.catchupTargetFrame, g_sess.catchupTargetFrame);
        DOTD_LOG("coop: Guest catch-up reached frame %u; syncing START_GO with Host...", g_sess.simFrame);
    }
    if (!DrainPackets()) {
        Shutdown();
        return FrameStep::kEnd;
    }
    if (!g_sess.rejoinHostAcked) {
        if (ElapsedMs(g_sess.catchupLastTx) >= 60) {
            g_sess.catchupLastTx = Clock::now();
            net::StartGoPacket go = {};
            go.hdr = MakeHeader(net::MsgType::kStartGo);
            go.ack = 0;
            if (g_sess.transport) g_sess.transport->Send(&go, sizeof(go));
        }
        return FrameStep::kWait;
    }

    // Host acknowledged START_GO! Transition cleanly into live 2P lockstep at simFrame == catchupTargetFrame.
    SeedNeutralRingFrom(g_sess.simFrame);
    g_sess.catchupHistory.clear();
    g_sess.catchupHistory.shrink_to_fit();
    g_sess.catchupTargetFrame = 0;
    g_sess.barrierSeq = 0;
    g_sess.peerBarrierSeq = 0;
    g_sess.webPendingBarrierSeq = 0;
    g_sess.webSampledForFrame = false;
    g_sess.pendingSwitchFrame = 0;
    g_sess.pendingSwitchHz = 0;
    g_sess.lastAppliedSwitchFrame = g_sess.simFrame;
    g_sess.lastPacketRx = Clock::now();
    g_sess.lastPingTx = g_sess.lastPacketRx;
    g_sess.fpsWindowStart = g_sess.lastPacketRx;
    g_sess.fpsWindowWorkUs = 0;
    g_sess.fpsWindowPureWorkUs = 0;
    g_sess.fpsWindowFrames = 0;
    g_sess.phase.store(Session::Phase::kLive, std::memory_order_release);
    DOTD_LOG("coop: web session LIVE (rejoined at frame %u, hz=%d)", g_sess.simFrame,
             g_sess.currentHz.load(std::memory_order_relaxed));
    return FrameStep::kRun;
}

}  // namespace

bool BeginHostRejoinWeb(int delayFrames) {
    auto rtc = std::make_unique<net::WebRtcTransport>();
    std::string code;
    if (!rtc->ConnectHost("", "", 15, &code, nullptr, nullptr, nullptr)) return false;
    return StartHostRejoinWithTransport(std::move(rtc), delayFrames);
}

bool BeginHostRejoinUdpForTest(int port, int delayFrames) {
    auto udp = std::make_unique<net::UdpTransport>();
    if (!udp->Open(static_cast<uint16_t>(port))) return false;
    return StartHostRejoinWithTransport(std::move(udp), delayFrames);
}

void CancelHostRejoin() {
    if (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kHostRejoinWait) {
        FallbackHostToSoloAi("Host cancelled rejoin");
    }
}

bool BeforeFrame() {
    if (!IsActive()) return true;
    auto ph = g_sess.phase.load(std::memory_order_acquire);
    if (ph == Session::Phase::kSoloAfterCoop) {
        g_sess.soloCurrentP1 = SampleLocalPad();
        ph = g_sess.phase.load(std::memory_order_acquire);
        if (ph == Session::Phase::kSoloAfterCoop) return true;
    }
    if (ph == Session::Phase::kHostRejoinWait) {
        while (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kHostRejoinWait) {
            const FrameStep st = StepHostRejoinNonBlocking();
            if (st == FrameStep::kRun) break;
            if (st == FrameStep::kEnd) return false;
            PumpHostEventsIfWindowed();
            if (g_sess.exitRequested) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kSoloAfterCoop) {
            g_sess.soloCurrentP1 = SampleLocalPad();
            return true;
        }
    } else if (ph == Session::Phase::kGuestCatchup) {
        while (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kGuestCatchup) {
            const FrameStep st = StepGuestCatchupNonBlocking();
            if (st == FrameStep::kRun) {
                if (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kGuestCatchup) return true;
                break;
            }
            if (st == FrameStep::kEnd) return false;
            PumpHostEventsIfWindowed();
            if (g_sess.exitRequested) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // Transitioned straight to kLive at catchupTargetFrame -> fall through to live frame input exchange.
    }

    // 1. Sample local input and schedule it for (simFrame + delayFrames).
    const uint32_t targetFrame = g_sess.simFrame + g_sess.delayFrames;
    const net::CompactPad localPad = SampleLocalPad();
    StoreInput(g_sess.localRing, targetFrame, localPad);
    g_sess.lastSentInputFrame = targetFrame;
    g_sess.haveSentInput = true;
    SendLatestInputs();
    SendPingIfDue();

    // 2. Wait until remote input for `simFrame` has arrived (brief PC glitches simply pause here cleanly!).
    const auto waitStart = Clock::now();
    auto lastResend = waitStart;
    bool showedLagBanner = false;
    while (!HasInput(g_sess.remoteRing, g_sess.simFrame, nullptr)) {
        if (!DrainPackets()) {
            if (g_sess.isHost) {
                FallbackHostToSoloAi("Partner disconnected");
                return true;
            }
            DOTD_LOG("coop: Host disconnected; ending Guest session");
            Shutdown();
            return false;
        }
        if (HasInput(g_sess.remoteRing, g_sess.simFrame, nullptr)) break;

        if (ElapsedMs(lastResend) >= 25) {
            lastResend = Clock::now();
            SendLatestInputs(/*fullHistory=*/true);
            SendPingIfDue();
            PumpHostEventsIfWindowed();
            if (g_sess.exitRequested) return false;
        }
        const int waitedMs = ElapsedMs(waitStart);
        if (waitedMs >= 400 && !showedLagBanner) {
            showedLagBanner = true;
            UpdateTitle("Dawn of the Dragon - Co-op: waiting for Partner...");
        }
        if (ElapsedMs(g_sess.lastPacketRx) >= kGameplayStallTimeoutMs) {
            if (g_sess.isHost) {
                FallbackHostToSoloAi("Partner timed out (15s)");
                return true;
            }
            DOTD_LOG("coop: connection to Host timed out (15s); ending Guest session");
            Shutdown();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (showedLagBanner) {
        const std::string roleLabel = g_sess.isHost ? "Host (P1 Spyro)" : "Guest (P2 Cynder)";
        UpdateTitle("Dawn of the Dragon - Co-op " + roleLabel);
    }

    // Drain any extra queued packets (sync hashes, pings, future inputs, rate switches).
    if (!DrainPackets()) {
        if (g_sess.isHost) {
            FallbackHostToSoloAi("Partner disconnected");
            return true;
        }
        Shutdown();
        return false;
    }
    // Apply any agreed step switch scheduled for this exact simFrame on BOTH Host and Guest before simulating.
    if (g_sess.pendingSwitchFrame != 0 && g_sess.simFrame >= g_sess.pendingSwitchFrame) {
        ApplyRateSwitch(g_sess.pendingSwitchHz);
    }
    g_sess.frameHadLoadBarrier = false;
    g_sess.frameWorkStart = Clock::now();
    return true;
}

void AfterFrame() {
    if (!IsActive()) return;

    const auto ph = g_sess.phase.load(std::memory_order_acquire);
    const int curHz = g_sess.currentHz.load(std::memory_order_relaxed);
    if (ph == Session::Phase::kGuestCatchup) {
        if (g_sess.fpsMode != Config::CoopFpsMode::kLock60 && curHz > 0) {
            g_sess.simTick240 += static_cast<int64_t>(240 / curHz);
        }
        ++g_sess.simFrame;
        return;
    }
    if (ph == Session::Phase::kSoloAfterCoop) {
        if (g_sess.isHost && g_sess.history.size() < net::kMaxRecordedFrames) {
            g_sess.history.push_back(
                {g_sess.soloCurrentP1, net::NeutralCompactPad(), static_cast<uint8_t>(curHz), net::kRecordedFlagSoloAi});
        }
        if (g_sess.fpsMode != Config::CoopFpsMode::kLock60 && curHz > 0) {
            g_sess.simTick240 += static_cast<int64_t>(240 / curHz);
        }
        ++g_sess.simFrame;
        return;
    }
    if (ph != Session::Phase::kLive) return;

    // Record exact P1/P2 inputs + tick rate on Host for Hot Rejoin & gameplay replays (~22 bytes/frame).
    if (g_sess.isHost && g_sess.history.size() < net::kMaxRecordedFrames) {
        net::CompactPad p1 = net::NeutralCompactPad();
        net::CompactPad p2 = net::NeutralCompactPad();
        HasInput(g_sess.localRing, g_sess.simFrame, &p1);
        HasInput(g_sess.remoteRing, g_sess.simFrame, &p2);
        g_sess.history.push_back({p1, p2, static_cast<uint8_t>(curHz), 0u});
    }

    // Measure local unblocked frame time (excludes waiting for partner in BeforeFrame and load barriers),
    // plus pure CPU+GPU work time (also excludes WaitForSlot timer sleep) for dynamic 30/60/120 Hz headroom.
    if (!g_sess.frameHadLoadBarrier) {
        const int64_t workUs =
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - g_sess.frameWorkStart).count();
        if (workUs > 0 && workUs < 2000000) {
            const int64_t paceWaitUs = g_sess.headless ? 0 : static_cast<int64_t>(dotd::platform::sdl::LastPaceWaitUs());
            const int64_t pureUs = std::max<int64_t>(500, workUs - paceWaitUs);
            g_sess.fpsWindowWorkUs += workUs;
            g_sess.fpsWindowPureWorkUs += pureUs;
            ++g_sess.fpsWindowFrames;
        }
    }
    const int windowElapsedMs = ElapsedMs(g_sess.fpsWindowStart);
    if (windowElapsedMs >= 500 && g_sess.fpsWindowFrames > 0) {
        const double avgWorkUs =
            static_cast<double>(g_sess.fpsWindowWorkUs) / static_cast<double>(g_sess.fpsWindowFrames);
        const double avgPureUs =
            static_cast<double>(g_sess.fpsWindowPureWorkUs) / static_cast<double>(g_sess.fpsWindowFrames);
        int fps = avgWorkUs > 0.0 ? std::clamp(static_cast<int>(1000000.0 / avgWorkUs + 0.5), 1, curHz) : curHz;
        int cap = avgPureUs > 0.0 ? std::clamp(static_cast<int>(1000000.0 / avgPureUs + 0.5), 1, 500) : 500;
        // Include wall-clock throughput so browser rAF caps (e.g. 60 Hz display) and network stalls are reflected
        // accurately instead of reporting a fake 120 FPS while running in slow motion.
        const int wallFps = std::clamp(
            static_cast<int>((static_cast<double>(g_sess.fpsWindowFrames) * 1000.0) /
                                 static_cast<double>(std::max(100, windowElapsedMs)) +
                             0.5),
            1, curHz);
        fps = std::min(fps, wallFps);
        const int dispHz = g_displayRefreshHz.load(std::memory_order_relaxed);
        if (dispHz > 0 && dispHz < 115) cap = std::min(cap, dispHz);
        g_sess.localFps.store(fps, std::memory_order_relaxed);
        g_sess.localCapFps.store(cap, std::memory_order_relaxed);
        g_sess.fpsWindowStart = Clock::now();
        g_sess.fpsWindowWorkUs = 0;
        g_sess.fpsWindowPureWorkUs = 0;
        g_sess.fpsWindowFrames = 0;
        EvaluateDynamicRateShift();
    }

    // Periodic 30-frame sync checkup.
    if (g_sess.simFrame > 0 && (g_sess.simFrame % net::kSyncCheckIntervalFrames == 0) && g_syncProvider != nullptr) {
        SyncState st = {};
        if (g_syncProvider(&st)) {
            const uint64_t combined = st.Combined();
            SyncCheckpoint& cp =
                g_sess.syncHistory[(g_sess.simFrame / net::kSyncCheckIntervalFrames) % kSyncHistorySize];
            cp.valid = true;
            cp.frame = g_sess.simFrame;
            cp.state = st;
            cp.combined = combined;
            cp.checked = false;
            g_sess.lastSyncFrame = g_sess.simFrame;
            g_sess.lastSyncHash = combined;
        }
    }

    if (g_sess.fpsMode != Config::CoopFpsMode::kLock60 && curHz > 0) {
        g_sess.simTick240 += static_cast<int64_t>(240 / curHz);
    }
    ++g_sess.simFrame;
}

void OnDeterministicRequestCompleted() {
    if (!IsLiveCoop() || g_sess.inLoadBarrier) return;
    g_sess.frameHadLoadBarrier = true;
    // Ignore shader/streaming warmup hiccups for 3 s (6 x 500 ms) after any level/sector load.
    g_sess.postBarrierGraceWindows = 6;
    g_sess.slowWindows = 0;
    const uint32_t myBarrier = ++g_sess.barrierSeq;

    net::LoadBarrierPacket pkt = {};
    pkt.hdr = MakeHeader(net::MsgType::kLoadBarrier);
    pkt.frame = g_sess.simFrame;
    pkt.barrierId = myBarrier;

#ifdef __EMSCRIPTEN__
    // On the browser main thread we must not block inside GameMain_Frame: announce our barrier now and let
    // TryBeforeFrameNonBlocking() yield to rAF before the next frame until the partner reaches myBarrier.
    if (g_sess.transport) {
        for (int i = 0; i < 2; ++i) g_sess.transport->Send(&pkt, sizeof(pkt));
    }
    if (myBarrier > g_sess.webPendingBarrierSeq) {
        g_sess.webPendingBarrierSeq = myBarrier;
        g_sess.webBarrierStart = Clock::now();
        g_sess.webBarrierLastTx = g_sess.webBarrierStart;
    }
    return;
#endif

    g_sess.inLoadBarrier = true;
    const auto start = Clock::now();
    auto lastTx = start - std::chrono::seconds(1);
    bool showedBanner = false;
    while (g_sess.peerBarrierSeq < myBarrier) {
        if (ElapsedMs(lastTx) >= 50) {
            lastTx = Clock::now();
            if (g_sess.transport) g_sess.transport->Send(&pkt, sizeof(pkt));
            SendLatestInputs(/*fullHistory=*/true);
            SendPingIfDue();
            PumpHostEventsIfWindowed();
        }
        if (!DrainPackets()) {
            g_sess.inLoadBarrier = false;
            if (g_sess.isHost) FallbackHostToSoloAi("Partner disconnected during load");
            else Shutdown();
            return;
        }
        if (g_sess.peerBarrierSeq >= myBarrier) break;

        if (ElapsedMs(start) >= 500 && !showedBanner) {
            showedBanner = true;
            UpdateTitle("Dawn of the Dragon - Co-op: waiting for Partner to finish loading...");
        }
        if (ElapsedMs(start) >= kLoadBarrierTimeoutMs) {
            g_sess.inLoadBarrier = false;
            if (g_sess.isHost) FallbackHostToSoloAi("Partner load barrier timed out");
            else Shutdown();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    // Send one extra ack burst so peer does not linger if it was still polling.
    if (g_sess.transport) {
        for (int i = 0; i < 2; ++i) g_sess.transport->Send(&pkt, sizeof(pkt));
    }
    g_sess.lastPacketRx = Clock::now();
    if (showedBanner) {
        const std::string roleLabel = g_sess.isHost ? "Host (P1 Spyro)" : "Guest (P2 Cynder)";
        UpdateTitle("Dawn of the Dragon - Co-op " + roleLabel);
    }
    g_sess.inLoadBarrier = false;
}

bool ConsumeSoloFallback() { return g_soloFallbackPending.exchange(false, std::memory_order_acq_rel); }

void SetDisplayRefreshHz(int hz) { g_displayRefreshHz.store(hz, std::memory_order_relaxed); }

bool BeginHandshakeNonBlocking(Config& cfg, bool headless) {
    g_soloFallbackPending.store(false, std::memory_order_relaxed);
    if (cfg.coopMode == Config::CoopMode::kOff) return true;
    g_sess.active.store(false, std::memory_order_relaxed);
    g_sess.isHost = (cfg.coopMode == Config::CoopMode::kHost);
    g_sess.headless = headless;
    g_sess.exitRequested = false;
    g_sess.simFrame = 0;
    g_sess.barrierSeq = 0;
    g_sess.peerBarrierSeq = 0;
    g_sess.desyncCount = 0;
    g_sess.lastSyncHash = 0;
    g_sess.lastSyncFrame = 0;
    g_sess.upnpMappedPort = 0;
    g_sess.guestTempSaveDir.clear();
    g_sess.desyncDir = cfg.coopDesyncDir;
    g_sess.localRing = {};
    g_sess.remoteRing = {};
    g_sess.syncHistory = {};
    g_sess.haveSentInput = false;
    g_sess.haveRemoteFrame = false;
    g_sess.fpsMode = cfg.coopFpsMode;
    const int hostInitHz = (cfg.coopFpsMode == Config::CoopFpsMode::kLock30) ? 30 : 60;
    g_sess.currentHz.store(hostInitHz, std::memory_order_relaxed);
    g_sess.simTick240 = 0;
    g_sess.pendingSwitchFrame = 0;
    g_sess.pendingSwitchHz = 0;
    g_sess.lastSwitchFrame = 0;
    g_sess.lastSwitchHz = 0;
    g_sess.lastAppliedSwitchFrame = 0;
    ResetStatHistory();
    g_sess.stepUpCooldownWindows = 0;
    g_sess.demotionsFrom240 = 0;
    g_sess.demotionsFrom120 = 0;
    g_sess.convergedMaxHz = 240;
    g_sess.postBarrierGraceWindows = 0;
    g_sess.rttMs.store(0, std::memory_order_relaxed);
    g_sess.localFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.remoteFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.localCapFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.remoteCapFps.store(hostInitHz, std::memory_order_relaxed);
    g_sess.frameWorkStart = Clock::now();
    g_sess.fpsWindowStart = Clock::now();
    g_sess.fpsWindowWorkUs = 0;
    g_sess.fpsWindowPureWorkUs = 0;
    g_sess.fpsWindowFrames = 0;
    g_sess.frameHadLoadBarrier = false;
    g_sess.inLoadBarrier = false;
    g_sess.webSampledForFrame = false;
    g_sess.webPendingBarrierSeq = 0;
    g_sess.webHs = {};

    auto rtc = std::make_unique<net::WebRtcTransport>();
    if (g_sess.isHost) {
        g_sess.sessionId = static_cast<uint32_t>((NowUs() ^ 0x9e3779b9u) | 1u);
        g_sess.delayFrames = static_cast<uint32_t>(std::clamp(cfg.coopDelay, 1, 8));
        std::string code;
        if (!rtc->ConnectHost(cfg.coopSignalUrl, cfg.coopRoomCode, cfg.coopTimeoutSec, &code, nullptr, nullptr,
                              nullptr)) {
            return false;
        }
        g_sess.roomCode = code;
        const std::string saveRoot = dotd::platform::SaveDataRoot();
        if (!net::PackSaveFolder(saveRoot, &g_sess.webHs.saveBytes, &g_sess.webHs.saveCrc)) {
            DOTD_LOG("coop: ERROR: failed to pack Host save folder '%s'", saveRoot.c_str());
            return false;
        }
        g_sess.initialSaveBytes = g_sess.webHs.saveBytes;
        g_sess.initialSaveCrc = g_sess.webHs.saveCrc;
        g_sess.history.clear();
        g_sess.history.reserve(8192);
        g_sess.webHs.saveTotalBytes = static_cast<uint32_t>(g_sess.webHs.saveBytes.size());
        g_sess.webHs.chunkCount = static_cast<uint16_t>(
            (g_sess.webHs.saveBytes.size() + net::kSaveChunkMaxBytes - 1) / net::kSaveChunkMaxBytes);
        DOTD_LOG("coop: web Host ready (save=%u bytes, %u chunks, build=0x%08x)", g_sess.webHs.saveTotalBytes,
                 static_cast<unsigned>(g_sess.webHs.chunkCount), DOTD_BUILD_TAG);
    } else {
        if (!rtc->ConnectGuest(cfg.coopSignalUrl, cfg.coopRoomCode, cfg.coopTimeoutSec, nullptr, nullptr)) {
            return false;
        }
        g_sess.roomCode = cfg.coopRoomCode;
        DOTD_LOG("coop: web Guest DataChannel open (build=0x%08x); sending HELLO...", DOTD_BUILD_TAG);
    }
    g_sess.usingWebRtc = true;
    g_sess.transport = std::move(rtc);
    g_sess.webHs.active = true;
    g_sess.webHs.deadline = Clock::now() + std::chrono::seconds(std::max(90, cfg.coopTimeoutSec));
    g_sess.webHs.lastTx = Clock::now() - std::chrono::seconds(1);
    return true;
}

HandshakeStep StepHandshakeNonBlocking(Config& cfg) {
    auto& hs = g_sess.webHs;
    if (!hs.active || !g_sess.transport || !g_sess.transport->IsOpen()) {
        DOTD_LOG("coop: web handshake failed (partner channel closed before start)");
        Shutdown();
        return HandshakeStep::kFailed;
    }
    if (Clock::now() >= hs.deadline) {
        DOTD_LOG("coop: web handshake failed (timed out waiting for partner to load)");
        Shutdown();
        return HandshakeStep::kFailed;
    }

    uint8_t buf[1500];
    if (g_sess.isHost) {
        constexpr uint16_t kSaveWindow = 32;
        auto sendChunk = [&](uint16_t idx) {
            net::SaveChunkPacket cp = {};
            cp.hdr = MakeHeader(net::MsgType::kSaveChunk);
            cp.chunkIndex = idx;
            const size_t offset = static_cast<size_t>(idx) * net::kSaveChunkMaxBytes;
            const size_t chunkLen = std::min<size_t>(net::kSaveChunkMaxBytes, hs.saveBytes.size() - offset);
            cp.chunkLen = static_cast<uint16_t>(chunkLen);
            std::memcpy(cp.data, hs.saveBytes.data() + offset, chunkLen);
            g_sess.transport->Send(&cp, sizeof(net::PacketHeader) + 4 + chunkLen);
        };

        while (true) {
            net::Endpoint from = {};
            const int len = g_sess.transport->Recv(buf, sizeof(buf), &from);
            if (len < 0) {
                Shutdown();
                return HandshakeStep::kFailed;
            }
            if (len == 0) break;
            net::PacketHeader hdr = {};
            if (!ValidHeader(buf, len, &hdr)) continue;
            const auto type = static_cast<net::MsgType>(hdr.type);
            if (type == net::MsgType::kHello && len >= static_cast<int>(sizeof(net::HelloPacket))) {
                net::HelloPacket hello = {};
                std::memcpy(&hello, buf, sizeof(hello));
                const bool versionOk = (hello.buildTag == DOTD_BUILD_TAG);
                net::WelcomePacket wel = {};
                wel.hdr = MakeHeader(net::MsgType::kWelcome);
                wel.buildTag = DOTD_BUILD_TAG;
                wel.accepted = versionOk ? 1 : 0;
                wel.delayFrames = static_cast<uint8_t>(g_sess.delayFrames);
                wel.language = static_cast<uint8_t>(cfg.language & 0xff);
                wel.enterButton = static_cast<uint8_t>(cfg.enterButton & 0xff);
                wel.saveTotalBytes = hs.saveTotalBytes;
                wel.saveCrc32 = hs.saveCrc;
                wel.saveChunkCount = hs.chunkCount;
                wel.fpsMode = static_cast<uint8_t>(cfg.coopFpsMode);
                wel.initialHz = (cfg.coopFpsMode == Config::CoopFpsMode::kLock30) ? 30u : 60u;
                g_sess.transport->Send(&wel, sizeof(wel));
                if (!versionOk) {
                    DOTD_LOG("coop: rejected Guest (build mismatch: Host=0x%08x Guest=0x%08x)", DOTD_BUILD_TAG,
                             hello.buildTag);
                    Shutdown();
                    return HandshakeStep::kFailed;
                }
                if (!hs.guestAccepted) {
                    hs.guestAccepted = true;
                    hs.windowBase = 0;
                    hs.nextSend = 0;
                    hs.lastTx = Clock::now();
                    if (hs.chunkCount == 0) {
                        hs.saveDone = true;
                        DOTD_LOG("coop: partner ready; starting session...");
                    } else {
                        DOTD_LOG("coop: syncing saves (%u bytes, %u chunks)...", hs.saveTotalBytes,
                                 static_cast<unsigned>(hs.chunkCount));
                    }
                }
            } else if (hs.guestAccepted && hdr.sessionId == g_sess.sessionId) {
                if (type == net::MsgType::kSaveAck && len >= static_cast<int>(sizeof(net::SaveAckPacket))) {
                    net::SaveAckPacket ack = {};
                    std::memcpy(&ack, buf, sizeof(ack));
                    if (ack.complete != 0) hs.saveDone = true;
                    else if (ack.chunkIndex > hs.windowBase) {
                        hs.windowBase = std::min<uint16_t>(ack.chunkIndex, hs.chunkCount);
                        hs.lastTx = Clock::now();
                    }
                } else if (type == net::MsgType::kStartGo && len >= static_cast<int>(sizeof(net::StartGoPacket))) {
                    hs.peerGo = true;
                    net::StartGoPacket go = {};
                    go.hdr = MakeHeader(net::MsgType::kStartGo);
                    go.ack = 1;
                    for (int k = 0; k < 3; ++k) g_sess.transport->Send(&go, sizeof(go));
                    break;
                }
            }
        }
        if (hs.guestAccepted && !hs.saveDone && hs.windowBase < hs.chunkCount) {
            if (ElapsedMs(hs.lastTx) >= kSaveRetransmitMs) {
                hs.nextSend = hs.windowBase;
                hs.lastTx = Clock::now();
            }
            while (hs.nextSend < hs.chunkCount && (hs.nextSend - hs.windowBase) < kSaveWindow) {
                sendChunk(hs.nextSend++);
                hs.lastTx = Clock::now();
            }
        } else if (hs.guestAccepted && hs.saveDone && !hs.peerGo && ElapsedMs(hs.lastTx) >= 60) {
            hs.lastTx = Clock::now();
            net::StartGoPacket go = {};
            go.hdr = MakeHeader(net::MsgType::kStartGo);
            go.ack = 0;
            g_sess.transport->Send(&go, sizeof(go));
        }
        if (!hs.peerGo) return HandshakeStep::kPending;
    } else {
        bool needAck = false;
        while (true) {
            net::Endpoint from = {};
            const int len = g_sess.transport->Recv(buf, sizeof(buf), &from);
            if (len < 0) {
                Shutdown();
                return HandshakeStep::kFailed;
            }
            if (len == 0) break;
            net::PacketHeader hdr = {};
            if (!ValidHeader(buf, len, &hdr)) continue;
            const auto type = static_cast<net::MsgType>(hdr.type);
            if (type == net::MsgType::kWelcome && len >= static_cast<int>(sizeof(net::WelcomePacket))) {
                net::WelcomePacket wel = {};
                std::memcpy(&wel, buf, sizeof(wel));
                if (wel.accepted == 0) {
                    DOTD_LOG("coop: ERROR: Version mismatch (Host=0x%08x Guest=0x%08x)", wel.buildTag, DOTD_BUILD_TAG);
                    Shutdown();
                    return HandshakeStep::kFailed;
                }
                if (!hs.gotWelcome) {
                    hs.gotWelcome = true;
                    g_sess.sessionId = wel.hdr.sessionId;
                    g_sess.delayFrames = std::clamp<uint32_t>(wel.delayFrames, 1, 8);
                    cfg.language = wel.language;
                    cfg.enterButton = wel.enterButton;
                    cfg.coopFpsMode = static_cast<Config::CoopFpsMode>(std::min<uint8_t>(wel.fpsMode, 4));
                    g_sess.fpsMode = cfg.coopFpsMode;
                    const int initHz = ValidStepHz(wel.initialHz) ? static_cast<int>(wel.initialHz) : 60;
                    g_sess.currentHz.store(initHz, std::memory_order_relaxed);
                    MutableConfig().language = cfg.language;
                    MutableConfig().enterButton = cfg.enterButton;
                    MutableConfig().coopFpsMode = cfg.coopFpsMode;
                    hs.saveTotalBytes = wel.saveTotalBytes;
                    hs.saveCrc = wel.saveCrc32;
                    hs.chunkCount = wel.saveChunkCount;
                    hs.saveBytes.clear();
                    hs.saveBytes.reserve(hs.saveTotalBytes);
                    hs.expectedChunk = 0;
                    if (hs.chunkCount == 0) {
                        g_sess.guestTempSaveDir = net::CreateGuestTempSaveDir();
                        dotd::platform::SetSaveDataRoot(g_sess.guestTempSaveDir.c_str());
                        hs.saveDone = true;
                    }
                }
            } else if (hs.gotWelcome && hdr.sessionId == g_sess.sessionId) {
                if (type == net::MsgType::kSaveChunk && len >= static_cast<int>(sizeof(net::PacketHeader) + 4)) {
                    net::SaveChunkPacket cp = {};
                    const size_t copyLen = std::min<size_t>(static_cast<size_t>(len), sizeof(cp));
                    std::memcpy(&cp, buf, copyLen);
                    if (!hs.saveDone && cp.chunkIndex == hs.expectedChunk && cp.chunkLen <= net::kSaveChunkMaxBytes &&
                        copyLen >= sizeof(net::PacketHeader) + 4 + cp.chunkLen) {
                        hs.saveBytes.insert(hs.saveBytes.end(), cp.data, cp.data + cp.chunkLen);
                        ++hs.expectedChunk;
                        needAck = true;
                        if (hs.expectedChunk >= hs.chunkCount) {
                            if (hs.saveBytes.size() != hs.saveTotalBytes ||
                                !UnpackHostBundleForGuest(hs.saveBytes, hs.saveCrc)) {
                                Shutdown();
                                return HandshakeStep::kFailed;
                            }
                            hs.saveDone = true;
                            if (g_sess.catchupTargetFrame > 0) {
                                // Rejoin: ack bundle now and immediately start fast-forwarding (START_GO waits until targetFrame).
                                net::SaveAckPacket ack = {};
                                ack.hdr = MakeHeader(net::MsgType::kSaveAck);
                                ack.chunkIndex = hs.chunkCount;
                                ack.complete = 1;
                                for (int k = 0; k < 3; ++k) g_sess.transport->Send(&ack, sizeof(ack));
                                hs.peerGo = true;
                                break;
                            }
                        }
                    } else if (cp.chunkIndex < hs.expectedChunk) {
                        needAck = true;
                    }
                } else if (type == net::MsgType::kStartGo && len >= static_cast<int>(sizeof(net::StartGoPacket))) {
                    if (hs.saveDone) {
                        net::StartGoPacket go = {};
                        go.hdr = MakeHeader(net::MsgType::kStartGo);
                        go.ack = 1;
                        for (int k = 0; k < 3; ++k) g_sess.transport->Send(&go, sizeof(go));
                        hs.peerGo = true;
                        break;
                    }
                }
            }
        }
        if (needAck) {
            net::SaveAckPacket ack = {};
            ack.hdr = MakeHeader(net::MsgType::kSaveAck);
            ack.chunkIndex = hs.expectedChunk;
            ack.complete = hs.saveDone ? 1 : 0;
            g_sess.transport->Send(&ack, sizeof(ack));
        }
        if (!hs.peerGo && ElapsedMs(hs.lastTx) >= 100) {
            hs.lastTx = Clock::now();
            if (!hs.gotWelcome) {
                net::HelloPacket hello = {};
                hello.hdr.magic = net::kCoopMagic;
                hello.hdr.version = net::kCoopProtocolVersion;
                hello.hdr.type = static_cast<uint8_t>(net::MsgType::kHello);
                hello.buildTag = DOTD_BUILD_TAG;
                hello.requestedDelay = static_cast<uint8_t>(std::clamp(cfg.coopDelay, 1, 8));
                g_sess.transport->Send(&hello, sizeof(hello));
            } else if (hs.saveDone) {
                net::SaveAckPacket ack = {};
                ack.hdr = MakeHeader(net::MsgType::kSaveAck);
                ack.chunkIndex = hs.chunkCount;
                ack.complete = 1;
                g_sess.transport->Send(&ack, sizeof(ack));
                net::StartGoPacket go = {};
                go.hdr = MakeHeader(net::MsgType::kStartGo);
                go.ack = 0;
                g_sess.transport->Send(&go, sizeof(go));
            }
        }
        if (!hs.peerGo) return HandshakeStep::kPending;
    }

    // Finalize session identically to InitAndHandshake().
    hs.active = false;
    hs.saveBytes.clear();
    const bool isRejoin = !g_sess.isHost && g_sess.catchupTargetFrame > 0 && !g_sess.catchupHistory.empty();
    if (isRejoin && ValidStepHz(g_sess.catchupHistory[0].hz)) {
        g_sess.currentHz.store(g_sess.catchupHistory[0].hz, std::memory_order_relaxed);
    }
    const int initHz = g_sess.currentHz.load(std::memory_order_relaxed);
    dotd::fps::Configure(g_sess.fpsMode != Config::CoopFpsMode::kLock60);
    cfg.fps = initHz;
    cfg.frameRate = initHz;
    MutableConfig().fps = initHz;
    MutableConfig().frameRate = initHz;
    if (!g_sess.headless) dotd::platform::SetCoopPacing(isRejoin ? 0 : initHz);
    g_sess.localFps.store(initHz, std::memory_order_relaxed);
    g_sess.remoteFps.store(initHz, std::memory_order_relaxed);

    SeedNeutralRingFrom(0);
    g_sess.lastPacketRx = Clock::now();
    g_sess.lastPingTx = Clock::now();
    g_sess.catchupLastTx = g_sess.lastPacketRx;
    g_sess.catchupLastUi = g_sess.lastPacketRx;
    g_sess.phase.store(isRejoin ? Session::Phase::kGuestCatchup : Session::Phase::kLive, std::memory_order_release);
    g_sess.active.store(true, std::memory_order_release);
    if (isRejoin) {
        dotd::gfx::gpuprof::SetSkipMask(0x007fffffu);
        NotifyWebCatchupProgress(0, g_sess.catchupTargetFrame);
    }
    dotd::platform::SetSystemTimeSource(&CoopSystemTime);
    dotd::platform::SetDeterministicRequests(true);
    dotd::platform::SetPadSource(&CoopPadSource);

    const std::string roleLabel = g_sess.isHost ? "Host (P1 Spyro)" : "Guest (P2 Cynder)";
    DOTD_LOG("coop: web session %s as %s | peer=%s | delay=%u | fps=%s (%dHz) | build=0x%08x",
             isRejoin ? "CATCHUP" : "LIVE", roleLabel.c_str(), g_sess.transport->PeerLabel().c_str(),
             g_sess.delayFrames, FpsModeName(g_sess.fpsMode), initHz, DOTD_BUILD_TAG);
    g_sess.fpsWindowStart = Clock::now();
    g_sess.frameWorkStart = g_sess.fpsWindowStart;
    return HandshakeStep::kReady;
}

FrameStep TryBeforeFrameNonBlocking() {
    if (!IsActive()) return FrameStep::kRun;
    const auto ph = g_sess.phase.load(std::memory_order_acquire);
    if (ph == Session::Phase::kSoloAfterCoop) {
        g_sess.soloCurrentP1 = SampleLocalPad();
        return FrameStep::kRun;
    }
    if (ph == Session::Phase::kHostRejoinWait) {
        const FrameStep st = StepHostRejoinNonBlocking();
        if (st != FrameStep::kRun) return st;
        if (g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kSoloAfterCoop) {
            g_sess.soloCurrentP1 = SampleLocalPad();
            return FrameStep::kRun;
        }
        // Transitioned straight to kLive -> fall through to live frame input exchange.
    } else if (ph == Session::Phase::kGuestCatchup) {
        const FrameStep st = StepGuestCatchupNonBlocking();
        if (st != FrameStep::kRun || g_sess.phase.load(std::memory_order_acquire) == Session::Phase::kGuestCatchup) {
            return st;
        }
        // Transitioned straight to kLive -> fall through to live frame input exchange.
    }

    // 1. If a load barrier was posted on the previous frame (Emscripten non-blocking mode), wait here cleanly.
    if (g_sess.webPendingBarrierSeq > g_sess.peerBarrierSeq) {
        if (!DrainPackets()) {
            NotifyWebPauseState(0, 0);
            if (g_sess.isHost) {
                FallbackHostToSoloAi("Partner disconnected during load");
                return FrameStep::kRun;
            }
            Shutdown();
            return FrameStep::kEnd;
        }
        if (g_sess.peerBarrierSeq >= g_sess.webPendingBarrierSeq) {
            g_sess.webPendingBarrierSeq = 0;
            g_sess.lastPacketRx = Clock::now();
        } else {
            const int barrierWaitMs = ElapsedMs(g_sess.webBarrierStart);
            if (ElapsedMs(g_sess.webBarrierLastTx) >= 50) {
                g_sess.webBarrierLastTx = Clock::now();
                net::LoadBarrierPacket pkt = {};
                pkt.hdr = MakeHeader(net::MsgType::kLoadBarrier);
                pkt.frame = g_sess.simFrame;
                pkt.barrierId = g_sess.webPendingBarrierSeq;
                if (g_sess.transport) g_sess.transport->Send(&pkt, sizeof(pkt));
                // Crucial: also resend our latest input window so a peer that dropped an earlier input
                // can finish advancing to this barrier instead of deadlocking!
                SendLatestInputs(/*fullHistory=*/true);
                SendPingIfDue();
            }
            NotifyWebPauseState(2, barrierWaitMs);
            if (barrierWaitMs >= kLoadBarrierTimeoutMs) {
                NotifyWebPauseState(0, 0);
                if (g_sess.isHost) {
                    FallbackHostToSoloAi("Partner load barrier timed out");
                    return FrameStep::kRun;
                }
                Shutdown();
                return FrameStep::kEnd;
            }
            return FrameStep::kWait;
        }
    }

    // 2. Sample local input once per simFrame.
    if (!g_sess.webSampledForFrame) {
        const uint32_t targetFrame = g_sess.simFrame + g_sess.delayFrames;
        const net::CompactPad localPad = SampleLocalPad();
        StoreInput(g_sess.localRing, targetFrame, localPad);
        g_sess.lastSentInputFrame = targetFrame;
        g_sess.haveSentInput = true;
        SendLatestInputs();
        SendPingIfDue();
        g_sess.webSampledForFrame = true;
        g_sess.webWaitStart = Clock::now();
        g_sess.webLastResend = g_sess.webWaitStart;
    }

    // 3. Drain packets and check if partner's input for simFrame is ready.
    if (!DrainPackets()) {
        NotifyWebPauseState(0, 0);
        if (g_sess.isHost) {
            FallbackHostToSoloAi("Partner disconnected");
            return FrameStep::kRun;
        }
        Shutdown();
        return FrameStep::kEnd;
    }
    if (!HasInput(g_sess.remoteRing, g_sess.simFrame, nullptr)) {
        const int waitMs = ElapsedMs(g_sess.webWaitStart);
        if (ElapsedMs(g_sess.webLastResend) >= 25) {
            g_sess.webLastResend = Clock::now();
            SendLatestInputs(/*fullHistory=*/true);
            SendPingIfDue();
        }
        NotifyWebPauseState(1, waitMs);
        if (ElapsedMs(g_sess.lastPacketRx) >= kGameplayStallTimeoutMs) {
            NotifyWebPauseState(0, 0);
            if (g_sess.isHost) {
                FallbackHostToSoloAi("Partner timed out");
                return FrameStep::kRun;
            }
            Shutdown();
            return FrameStep::kEnd;
        }
        return FrameStep::kWait;
    }

    NotifyWebPauseState(0, 0);
    g_sess.webSampledForFrame = false;
    if (g_sess.pendingSwitchFrame != 0 && g_sess.simFrame >= g_sess.pendingSwitchFrame) {
        ApplyRateSwitch(g_sess.pendingSwitchHz);
    }
    g_sess.frameHadLoadBarrier = false;
    g_sess.frameWorkStart = Clock::now();
    return FrameStep::kRun;
}

}  // namespace dotd::platform::coop
