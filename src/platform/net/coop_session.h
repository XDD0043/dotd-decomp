// coop_session.h - 2-player P2P deterministic lockstep co-op runtime (UDP + UPnP auto-forwarding).
#pragma once
#include <cstdint>

#include "platform/cell/pad.h"

namespace dotd::platform {
struct Config;
}

namespace dotd::platform::coop {

struct SyncState {
    uint64_t hRng = 0;
    uint64_t hHeroes = 0;
    uint64_t hWorld = 0;
    float hero0Pos[3] = {};
    float hero1Pos[3] = {};

    uint64_t Combined() const;
};

using SyncStateProvider = bool (*)(SyncState* out);

// True while a deterministic co-op session is running (live 2P, Host Solo-after-Co-op, Host rejoin wait, or Guest catch-up).
bool IsActive();
// True only while Host and Guest are actively running together in live 2P lockstep.
bool IsLiveCoop();
// True when CKS08GameManager should activate 2-player control (live 2P, or Guest replaying a 2P segment during catch-up).
bool ShouldAuto2P();
// True while a rejoining Guest is fast-forwarding recorded inputs behind the loading screen (mutes GPU draw & audio output).
bool IsFastForwarding();
// True when Host is in Solo-after-Co-op mode and can re-open a room for a seamless mid-game rejoin.
bool CanHostRejoin();
// Starts waiting for a rejoining Guest on an already-opened WebRTC DataChannel (Emscripten) or UDP port (native test).
bool BeginHostRejoinWeb(int delayFrames);
bool BeginHostRejoinUdpForTest(int port, int delayFrames);
void CancelHostRejoin();
// 0 for Host (Spyro), 1 for Guest (Cynder), -1 when inactive.
int LocalPort();
// Current deterministic simulation frame index.
uint32_t CurrentFrame();
// Number of 30-frame sync mismatches observed in this session (0 = perfectly synced).
uint32_t DesyncCount();
// Most recent combined 64-bit sync hash computed (for tests / diagnostics).
uint64_t LastSyncHash();
// Returns true while co-op is active and fills P1 (Host/Spyro) and P2 (Guest/Cynder) local FPS (0..CurrentHz), plus optional RTT ms.
bool GetPlayerFps(int* outP1Fps, int* outP2Fps, int* outRttMs = nullptr);
// Active lockstep tick rate (30, 60, or 120) when co-op is active, or 0 when inactive.
int CurrentHz();
// Host-only helper for automated tests: schedules a clean agreed step switch to 30/60/120 Hz.
void RequestRateSwitchForTest(int hz);

void SetSyncStateProvider(SyncStateProvider provider);
// Optional local input override for automated headless tests (replaces sdl::ReadPad(0, ...) when set).
void SetLocalInputProvider(PadSource provider);

// Runs UPnP auto-forwarding (Host) + UDP handshake + Host->Guest save bundle transfer before GameMain().
// Overrides cfg.language / cfg.enterButton on Guest, sets Guest temp SaveDataRoot, and installs
// SetSystemTimeSource, SetDeterministicRequests(true), and SetPadSource.
// Returns false if cancelled, timed out, or version-mismatched.
bool InitAndHandshake(Config& cfg, bool headless);

// Cleanly disconnects, removes any UPnP mapping, restores hooks, and deletes Guest's temp save directory.
void Shutdown();

// Frame loop hooks (called from platform/frame_loop.cpp around GameMain_Frame).
// BeforeFrame returns false only if the local user closed the window or Guest lost connection and must exit;
// on Host disconnect it gracefully falls back to solo/AI mode and returns true so Host keeps playing!
bool BeforeFrame();
void AfterFrame();

// Returns true once after the Host falls back from Online Co-op to Solo AI so CKS08GameManager can drop cleanly
// to 1-player mode without popping up the blocking PS3 "Player 2's controller is not connected" modal dialog.
bool ConsumeSoloFallback();

// Non-blocking Emscripten/web equivalents (yield back to the browser event loop instead of spinning).
void SetDisplayRefreshHz(int hz);
enum class HandshakeStep : uint8_t { kPending = 0, kReady = 1, kFailed = 2 };
enum class FrameStep : uint8_t { kRun = 0, kWait = 1, kEnd = 2 };
bool BeginHandshakeNonBlocking(Config& cfg, bool headless);
HandshakeStep StepHandshakeNonBlocking(Config& cfg);
FrameStep TryBeforeFrameNonBlocking();

// Called from KRequest::IsFinished right after a deterministic worker request completes so fast and slow peers
// synchronize across level/sector/save loads with a generous barrier timeout.
void OnDeterministicRequestCompleted();

}  // namespace dotd::platform::coop
