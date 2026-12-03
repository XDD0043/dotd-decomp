# 2-Player Online Co-op (P2P Deterministic Lockstep) — Implementation Plan

> **Branch:** `p2p-coop`  
> **Audience:** Implementing engineer or LLM agent working directly in `dotd/`  
> **Strategy:** Option A — Deterministic P2P Input-Sync over UDP (`--coop-host` / `--coop-join`), configured from `launcher.ps1`, with periodic sync verification and Host-only persistent saves.

---

## 0. Hard Rules & Invariants (READ BEFORE TOUCHING CODE)

1. **Zero Regression in Vanilla Mode:** Running `dotd.exe` without `--coop-host` or `--coop-join` MUST execute the exact existing code paths. All existing tests (`work/tests_x64.cmd`), `newgame_test`, and replays MUST continue to pass unchanged.
2. **Never Mutate `DOTD_ASSERT_SIZE`-Checked Structs:** Do not add fields to `k2000/` or `Spyro2008/` classes. All co-op state lives in `dotd/src/platform/net/` (and one small read-only state-hash callback in `dotd/src/Spyro2008/`).
3. **Game Files Are Read-Only:** Never write to `PS3_GAME/USRDIR`. Guest temporary saves go strictly into an OS temp directory (`std::filesystem::temp_directory_path() / "dotd-coop-guest-<pid>"`) and are deleted on exit.
4. **Keep WASM Build Compiling:** Guard all native socket code (`winsock2.h` / POSIX `<sys/socket.h>`) behind `#ifndef __EMSCRIPTEN__` and provide no-op stubs under `#ifdef __EMSCRIPTEN__` so `build_wasm.bat` never breaks.
5. **No New Third-Party Dependencies for MVP:** Use raw OS UDP sockets (Winsock2 `ws2_32` on Windows, BSD sockets on Linux/macOS). Wrap the transport behind a tiny `INetTransport` interface so WebRTC (`libdatachannel`) / Room Codes can be dropped in cleanly in Phase 2 without rewriting `CoopSession`.
6. **MSVC `/W3` Clean & Deterministic Float Rules:** Follow `dotd/CMakeLists.txt` warning/FP flags (`/fp:precise`, `/W3`, C++17). Do not introduce unguarded warnings or non-deterministic wall-clock reads inside game logic.
7. **Launcher-Driven UX (Do NOT Modify Flash Menus):** Host/Join configuration happens in `dotd/launcher.ps1` and CLI flags (`--coop-host` / `--coop-join`). Handshake completes **before** `GameMain()` enters Frame 0 so save data, language, confirm button, and RNG are identical from boot.

---

## 1. Architecture & Exact Codebase Touchpoints

```mermaid
flowchart LR
    subgraph Launcher["dotd/launcher.ps1"]
        LH["Host Mode<br/>Port + Delay + Copy IP"]
        LJ["Join Mode<br/>Host IP:Port"]
    end

    subgraph Host["Host Instance (dotd.exe --coop-host 7777)"]
        HNet["CoopSession (Role::Host)<br/>UDP + Reliable Handshake + Input Ring"]
        HPad["SetPadSource:<br/>Port 0 = Local SDL<br/>Port 1 = Remote Guest"]
        HSave["SaveDataRoot:<br/>Host's Real Save Folder"]
        HGame["CKGameLoop::RunFrame()<br/>Virtual Clock (16667 us/tick)"]
    end

    subgraph Guest["Guest Instance (dotd.exe --coop-join IP:7777)"]
        GNet["CoopSession (Role::Guest)<br/>UDP + Reliable Handshake + Input Ring"]
        GPad["SetPadSource:<br/>Port 0 = Remote Host<br/>Port 1 = Local SDL (from local port 0)"]
        GSave["SaveDataRoot:<br/>Temp Dir Seeded From Host"]
        GGame["CKGameLoop::RunFrame()<br/>Virtual Clock (16667 us/tick)"]
    end

    LH --> Host
    LJ --> Guest
    HNet <-->|"UDP: Handshake + Save Bundle<br/>60 Hz Pad Packets (10B x 4 redundant)<br/>Load Barriers + 30-frame Sync Hash"| GNet
```

### Files to Create
| New File | Purpose |
|---|---|
| `dotd/src/platform/net/udp_socket.h` / `.cpp` | Cross-platform non-blocking UDP socket wrapper (Winsock2 + POSIX; stubbed on Emscripten). |
| `dotd/src/platform/net/coop_protocol.h` | Packed little-endian wire packet structs, magic/version constants, `CompactPad` encode/decode, FNV-1a helpers. |
| `dotd/src/platform/net/save_bundle.h` / `.cpp` | Packs Host's `SaveDataRoot()` directory tree into a deterministic byte buffer (max 4 MB) and unpacks into Guest's temp folder. |
| `dotd/src/platform/net/coop_session.h` / `.cpp` | Core state machine: Handshake, Save Transfer, Virtual Clock, Input Ring Buffer, Lockstep Frame Gate, Drift Pacing, Load Barrier, 30-frame Sync Checkup, Disconnect handling. |
| `dotd/src/Spyro2008/misc/CoopStateHash.h` / `.cpp` | Read-only state-hash callback (`ComputeCoopSyncState`) registered with `dotd::platform::coop` so `dotd_platform` never depends on `Spyro2008` headers. |
| `dotd/tests/c15/coop_loopback_test.cpp` | Automated 2-process headless loopback test proving handshake, save sync, dual-player input exchange, and 0 desyncs over 600+ frames. |

### Existing Files to Modify (Minimal, Surgical Edits)
| Existing File | Exact Change |
|---|---|
| `dotd/CMakeLists.txt` | Link `ws2_32` to `dotd_platform` on `WIN32` (`if(WIN32) target_link_libraries(dotd_platform PRIVATE ws2_32) endif()`). Note `GLOB_RECURSE src/platform/*.cpp` already picks up `src/platform/net/*.cpp` automatically. Register `coop_loopback_test` as a standalone test or via `dotd_runner_test`. |
| `dotd/src/platform/config.h` & `config.cpp` | Add co-op fields to `Config` (`coopMode`, `coopAddress`, `coopPort`, `coopDelay`, `coopTimeoutSec`, `coopDesyncDir`) and register CLI flags in `kOptions` + `.ini` keys (`coop_port`, `coop_host_addr`, `coop_delay`). When co-op is active, force `fps = 60`, `frameRate = 60`, `fps::Configure(false)`. |
| `dotd/src/main.cpp` | Before `GameMain()`: if co-op is active, force `1280x720` game framebuffer (while keeping user's 16:9 pixel res), call `coop::InitAndHandshake(cfg)` (which syncs `language`, `enterButton`, `saveDataRoot`, installs `SetSystemTimeSource`, `SetDeterministicRequests(true)`, and `SetPadSource`), register `CoopStateHash` callback, and clean up temp dir in `OnProcessExit()`. |
| `dotd/src/platform/frame_loop.cpp` | In native `RunFrames`: call `coop::BeforeFrame()` before `frame()` and `coop::AfterFrame()` after `frame()` (no-ops when co-op is inactive). In `SetFps`: ignore F2 unlock while co-op is active. |
| `dotd/src/platform/sdl/app.cpp` | Ignore `F1` (freecam toggle) and `F2` (fps toggle) while `coop::IsActive()` is true. |
| `dotd/src/platform/cell/pad.cpp` | In `cellPadSetActDirect(port_no, param)`: when `coop::IsActive()`, only call `sdl::Rumble(0, ...)` if `port_no == coop::LocalPort()`, ignoring the remote player's rumble. |
| `dotd/src/k2000/misc/KRequest.cpp` & `dotd/src/k2000/io/SaveDataRequest.cpp` | (1) In `SaveDataRequest` / `CKMemcardRequestQueue`: mark `SetWaitOnPoll()` (matching `CKLoadRequestQueue`) so save/load requests finish deterministically on the exact same frame when `DeterministicRequests()` is true. (2) In `KRequest::IsFinished`: right after waiting for a worker request to finish, call `coop::OnLoadBarrier()` (no-op outside co-op) so fast NVMe peers wait for slower HDD peers without tripping input timeouts! |
| `dotd/src/crt/rand.h` & `rand.cpp` | Add `crt::cosmetic_rand()` (separate thread-local LCG) and optionally route render-path FX (`CGlowNodeFx.cpp`, `CFogBoxNodeFx.cpp`, `CCloudsNodeFx.cpp`, `CSparkNodeFx.cpp`, `CParticlesNodeFx_2.cpp`) to it when `coop::IsActive()` as an extra anti-desync safety belt. |
| `dotd/launcher.ps1` | Add **"Online Co-op (2P)"** UI panel (Solo / Host / Join, IP:Port, Delay, Copy IP button, clear Host-saves-only note) and pass `--coop-host` / `--coop-join` / `--coop-delay` in `Start-Game`. |

---

## 2. Wire Protocol Specification

All multi-byte fields are **little-endian**. Maximum packet payload ≤ 1200 bytes (safe under standard 1500-byte Ethernet MTU, avoiding IP fragmentation).

### 2.1 Common Header (12 bytes)
```cpp
#pragma pack(push, 1)
struct PacketHeader {
    uint32_t magic;      // 'D2P1' = 0x31503244
    uint16_t version;    // 1
    uint8_t  type;       // MsgType enum
    uint8_t  flags;      // reserved (0)
    uint32_t sessionId;  // random u32 chosen by Host during handshake
};
#pragma pack(pop)
```

### 2.2 Message Types
| `MsgType` | Direction | Reliability | Payload |
|---|---|---|---|
| `1 = HELLO` | Guest → Host | Retransmit every 100 ms until `WELCOME` | `{ uint32_t buildTag, uint32_t dataHash, uint8_t requestedDelay }` |
| `2 = WELCOME` | Host → Guest | Retransmit every 100 ms until `SAVE_ACK` / `START_GO` | `{ uint8_t delayFrames, uint8_t language, uint8_t enterButton, uint8_t pad, uint32_t initialSeed, uint32_t saveTotalBytes, uint32_t saveCrc32, uint16_t saveChunkCount }` |
| `3 = SAVE_CHUNK` | Host → Guest | Stop-and-wait or sliding window (1024 B chunks) | `{ uint16_t chunkIndex, uint16_t chunkLen, uint8_t data[1024] }` |
| `4 = SAVE_ACK` | Guest → Host | Sent per received chunk (and final ack when CRC matches) | `{ uint16_t chunkIndex, uint8_t complete }` |
| `5 = START_GO` | Host ↔ Guest | Retransmit until both acknowledge; starts Frame 0 | `{ uint32_t sessionId }` |
| `6 = INPUT_FRAME` | Host ↔ Guest | Unreliable UDP, **redundant last 4 frames** | See §2.3 below |
| `7 = LOAD_BARRIER` | Host ↔ Guest | Retransmit every 50 ms until peer sends matching `barrierId` | `{ uint32_t frame, uint32_t barrierId }` |
| `8 = PING` / `9 = PONG` | Host ↔ Guest | Every 500 ms (also serves as keepalive during pauses/loads) | `{ uint64_t timestampUs }` |
| `10 = SYNC_DIAG` | Host ↔ Guest | Reliable on first mismatch | `{ uint32_t frame, uint64_t hRng, uint64_t hHeroes, uint64_t hWorld, float h0Pos[3], float h1Pos[3] }` |
| `11 = GOODBYE` | Host ↔ Guest | Sent 3x on clean shutdown | `{ uint8_t reason }` (`0=NormalExit`, `1=DesyncAbort`, `2=UserCancel`) |

> **Auto-versioning `buildTag` (Simulation Source Hash):** Compute `DOTD_BUILD_TAG` automatically in `CMakeLists.txt` as a deterministic hash over the sorted contents (LF-normalized) of `src/{k2000,Spyro2008,Renderware,crt}/**/*.{cpp,h}`. Unlike hashing `dotd.exe` (which breaks when two friends build locally with different MSVC versions, Release vs RelWithDebInfo, or across Windows/Linux/WASM) and unlike `git rev-parse` (which breaks on GitHub `.zip` downloads), hashing the simulation sources works everywhere, updates automatically on any arithmetic/logic edit (even uncommitted), and guarantees mismatched builds fail fast at `HELLO` with *"Version mismatch — click Build in the launcher to update"*.

### 2.3 Compact Pad & Input Packet (~64 bytes total)
```cpp
#pragma pack(push, 1)
struct CompactPad {
    uint16_t digital1;  // CellPadData.button[2]
    uint16_t digital2;  // CellPadData.button[3]
    uint8_t  rx, ry;    // button[4..5] (0..255, centre 128)
    uint8_t  lx, ly;    // button[6..7] (0..255, centre 128)
    uint8_t  l2, r2;    // button[18..19] analog triggers (0..255)
};  // 10 bytes

struct InputPacket {
    PacketHeader hdr;
    uint32_t latestFrame;     // frame index of frames[0]
    uint8_t  frameCount;      // 1..4 (frames[i] is for latestFrame - i)
    uint8_t  reserved;
    int16_t  leadQuarterMs;   // how far ahead sender is, for drift pacing
    CompactPad frames[4];     // 40 bytes (last 4 frames redundant!)
    uint32_t syncFrame;       // most recent 30-frame checkpoint (0 if none)
    uint64_t syncHash;        // combined 64-bit hash at syncFrame
};  // 72 bytes total (~4.3 KB/s at 60 Hz)
#pragma pack(pop)
```

**Reconstructing `words[24]` from `CompactPad`:**
- Zero all 24 `uint16_t` words.
- Set `words[2] = digital1`, `words[3] = digital2`, `words[4..7] = {rx, ry, lx, ly}`, `words[18] = l2`, `words[19] = r2`.
- Reconstruct digital pressure words `words[8..17]` deterministically from `digital1`/`digital2` bits (255 if pressed, 0 if not), matching `sdl/app.cpp:ReadGamepad()` lines 69–82 (`Right=8, Left=9, Up=10, Down=11, Triangle=12, Circle=13, Cross=14, Square=15, L1=16, R1=17`).
- Neutral `CompactPad`: `digital1=0, digital2=0, rx=128, ry=128, lx=128, ly=128, l2=0, r2=0`.

### 2.4 Edge-Case Semantics: Slow Loads, Cutscenes, PC Glitches & Disconnects
- **Asymmetric Loading & Web Download Mode:** `OnDeterministicRequestCompleted()` enters `LOAD_BARRIER` with a **generous 180 s barrier timeout** (separate from the 15 s gameplay stall timeout), sending `LOAD_BARRIER` + `PING` keepalives every 250 ms. Even if one peer finishes loading in 0.2 s (NVMe) and the other takes 20 s (HDD or web OPFS download), both exit `KRequest::IsFinished()` on the **exact same virtual frame `T`** with zero drift.
- **Cutscenes & Skips:** Because `bink.cpp` reads `sys_time_get_system_time()` (our virtual clock) and cutscene skips are driven by pad inputs, buffer underruns only stall wall-clock time momentarily (never virtual ticks) and skipping triggers on the exact same frame on both peers.
- **Brief PC Glitch / Freeze (<15 s):** If Peer B freezes (OS hitch, alt-tab, antivirus scan), Peer A's `BeforeFrame()` simply pauses simulation cleanly (pumping SDL events + keepalives, updating window title with *"Waiting for Partner..."*). Once Peer B unfreezes and sends frame `T`, both resume seamlessly with zero lost progress.
- **Full Disconnect (>15 s or `GOODBYE`):**
  - **Host:** Exits lockstep gracefully rather than crashing — unhooks `SetPadSource` / `SetSystemTimeSource` (restoring local clock & local Port 0 pad, dropping Port 1 so `CKS08GameManager` hands Cynder back to the built-in AI partner via `SetPlayerCount(1)`!) and lets Host continue playing & saving solo.
  - **Guest:** Shows disconnect status and exits cleanly (temp save dir deleted).
  - *(Phase 2 Reconnect: Host keeps the UDP socket listening while playing solo; on `RECONNECT_HELLO`, Host packs its latest checkpoint save, streams it to Guest, and both reload that checkpoint simultaneously at `frame = 0`. Or if Host stayed paused instead of continuing solo and Guest's process stayed open, they resume immediately at exact frame `T` without reloading!)*

---

## 3. Step-by-Step Implementation Plan

Execute these steps **in exact order**. Do not proceed to the next step until the current step compiles cleanly and passes its verification check.

---

### Step 1 — CLI Options, Config Guardrails & Build Wiring
**Goal:** Parse co-op flags cleanly, enforce deterministic settings when co-op is active, and link Winsock2 on Windows.

1. **`dotd/CMakeLists.txt`:**
   - Right after `target_link_libraries(dotd_platform PUBLIC SDL3::SDL3-static)`:
     ```cmake
     if(WIN32 AND NOT EMSCRIPTEN)
       target_link_libraries(dotd_platform PRIVATE ws2_32)
     endif()
     ```
2. **`dotd/src/platform/config.h`:**
   - Add to `struct Config`:
     ```cpp
     enum class CoopMode : uint8_t { kOff = 0, kHost = 1, kJoin = 2 };
     CoopMode coopMode = CoopMode::kOff;
     std::string coopAddress;   // Guest target IP/hostname (from --coop-join IP:PORT or coop_host_addr)
     int coopPort = 7777;       // UDP port (from --coop-host PORT or --coop-join IP:PORT)
     int coopDelay = 3;         // Input delay frames at 60 Hz (clamped 1..8)
     int coopTimeoutSec = 60;   // Handshake wait timeout in seconds
     std::string coopDesyncDir; // Optional folder for desync dumps (--coop-desync-dump PATH)
     ```
3. **`dotd/src/platform/config.cpp`:**
   - Add CLI options to `kOptions` (remember `LoadConfig` warns on unknown flags!):
     - `--coop-host` (`Value::kInt`, port e.g. `7777`)
     - `--coop-join` (`Value::kString`, `host:port` e.g. `192.168.1.5:7777` or `127.0.0.1:7777`)
     - `--coop-delay` (`Value::kInt`, clamped to `1..8`)
     - `--coop-timeout` (`Value::kInt`, default `60`)
     - `--coop-desync-dump` (`Value::kString`)
   - Add `.ini` keys in `Apply()`: `coop_port`, `coop_host_addr`, `coop_delay` (note: `.ini` only stores defaults for the launcher; co-op mode itself is ONLY activated via `--coop-host` or `--coop-join` so launching `dotd.exe` directly stays vanilla!).
   - At the end of `LoadConfig()`: if `c.coopMode != CoopMode::kOff`:
     - Force `c.fps = 60; c.frameRate = 60; fps::Configure(false);`
     - Log `"coop: forcing locked 60 Hz timing for deterministic P2P sync"`.
4. **`dotd/src/main.cpp`:**
   - Before `ConfigureScreen(screen)`: if `cfg.coopMode != CoopMode::kOff`:
     - If `screen.gameWidth != 1280 || screen.gameHeight != 720` (i.e. non-16:9 aspect like 21:9), clamp `screen.gameWidth = 1280; screen.gameHeight = 720;` and adjust pixel height/width to 16:9 so both peers have identical `1280x720` game frustum geometry! (Any 16:9 resolution like 1080p, 1440p, or 4K ALREADY keeps `1280x720` untouched.)
5. **`dotd/src/platform/sdl/app.cpp` & `frame_loop.cpp`:**
   - Guard `F1` (freecam toggle) and `F2` (`platform::SetFps`) so pressing them while `coop::IsActive()` logs `"coop: disabled during online session"` and does nothing.

**Verification (Step 1):**
- Build with `cmake --build dotd/build/windows-msvc --config RelWithDebInfo --target dotd platform_test`.
- Run `dotd.exe --coop-host 7777 --check-game` → confirm zero `config: WARNING:` messages.
- Run `work/tests_x64.cmd` → all existing tests pass.

---

### Step 2 — Non-Blocking Cross-Platform UDP Socket (`udp_socket.{h,cpp}`)
**Goal:** Clean, zero-dependency UDP socket abstraction + unit test.

1. Create `dotd/src/platform/net/udp_socket.h` and `udp_socket.cpp`:
   ```cpp
   namespace dotd::platform::net {
   struct Endpoint {
       uint32_t ipv4 = 0;   // network byte order
       uint16_t port = 0;   // host byte order
       bool Valid() const { return ipv4 != 0 && port != 0; }
       bool operator==(const Endpoint& o) const { return ipv4 == o.ipv4 && port == o.port; }
       std::string ToString() const;
   };
   bool ParseEndpoint(const std::string& text, int defaultPort, Endpoint* out); // supports IPv4 & hostname via getaddrinfo

   class UdpSocket {
   public:
       UdpSocket();
       ~UdpSocket();
       bool Open(uint16_t bindPort); // 0 = OS ephemeral port
       void Close();
       uint16_t LocalPort() const;
       bool SendTo(const Endpoint& to, const void* data, size_t bytes);
       // Non-blocking: returns >0 bytes read, 0 if EWOULDBLOCK/no packet, -1 on error.
       int RecvFrom(void* buffer, size_t maxBytes, Endpoint* from);
   };
   }
   ```
2. Windows specifics:
   - Call `WSAStartup(MAKEWORD(2, 2), ...)` once (ref-counted/static).
   - Set `FIONBIO = 1` via `ioctlsocket`.
   - **Important Windows UDP quirk:** Disable `SIO_UDP_CONNRESET` (`WSAIoctl` with `BOOL bNewBehavior = FALSE`)! Otherwise, if the remote peer hasn't opened its port yet, Windows returns ICMP Port Unreachable and causes subsequent `recvfrom()` calls to fail with `WSAECONNRESET` (10054)!
3. Emscripten guard: under `#ifdef __EMSCRIPTEN__`, stub `Open()` to return `false` cleanly.

**Verification (Step 2):**
- Add a UDP loopback test case to `dotd/tests/platform_test.cpp`: open two `UdpSocket`s on `127.0.0.1` (ephemeral ports), exchange packets both ways, verify non-blocking `0` return when empty. Run `ctest -R platform`.

---

### Step 2.5 — Automatic UPnP Port Forwarding + CGNAT / Double-NAT Detection (`upnp.{h,cpp}`)
**Goal:** Automatically open the Host's UDP port on UPnP-capable home routers (no manual router setup!), retrieve the real external IP, detect CGNAT / Double-NAT / UPnP failures in <1.5 s, and remove the mapping cleanly on exit.

1. Create `dotd/src/platform/net/upnp.h` and `upnp.cpp` (zero external dependencies; stubbed under `#ifdef __EMSCRIPTEN__`):
   ```cpp
   namespace dotd::platform::net {
   enum class UpnpStatus : uint8_t {
       kOk,             // Mapping added AND external IP is a real routable public IPv4
       kNoGateway,      // No router answered SSDP M-SEARCH within 1.5 s (UPnP off/unsupported)
       kRejected,       // Router rejected AddPortMapping (SOAP error)
       kCgnatOrDoubleNat // Router succeeded, BUT external IP is RFC 6598 (100.64.0.0/10), RFC 1918, or disagrees with STUN!
   };
   struct UpnpResult {
       UpnpStatus status = UpnpStatus::kNoGateway;
       std::string externalIp;
       uint16_t mappedPort = 0;
       std::string detail;  // human-readable diagnostic shown in launcher/log
   };
   // Discovers IGD via SSDP (239.255.255.250:1900), fetches XML device description, calls SOAP
   // AddPortMapping(UDP, externalPort -> localIp:internalPort, lease=3600) and GetExternalIPAddress.
   // Retries lease=0 on SOAP error 725 (OnlyPermanentLeasesSupported).
   UpnpResult UpnpMapUdpPort(uint16_t port, const char* description = "DotD Co-op");
   void UpnpUnmapUdpPort(uint16_t port);  // Called in CoopSession::Shutdown() / OnProcessExit()

   // Lightweight 20-byte RFC 5389 STUN Binding Request (e.g. stun.l.google.com:19302, 500 ms timeout)
   // to discover our NAT-visible public IPv4:port. Used to catch silent Double-NAT/CGNAT where UPnP
   // reports a private/intermediate IP instead of the true internet IP!
   bool QueryStunPublicEndpoint(UdpSocket& sock, Endpoint* outPublic);
   }
   ```
2. **Failure & Fallback Detection Logic (runs automatically in Host `InitAndHandshake`):**
   - Call `UpnpMapUdpPort(cfg.coopPort)` (unless `--no-upnp` or loopback `127.0.0.1`).
   - Check if `externalIp` falls in private/CGNAT ranges (`10.0.0.0/8`, `172.16.0.0/12`, `192.168.0.0/16`, `100.64.0.0/10`).
   - Optionally cross-check `externalIp` against `QueryStunPublicEndpoint(sock)` (~20 ms): if `UPnP_IP != STUN_IP`, mark `UpnpStatus::kCgnatOrDoubleNat`!
   - Log a crystal-clear status line (streamed directly to `launcher.ps1`):
     - `kOk`: `"coop: UPnP port UDP 7777 opened automatically! Share: <externalIp>:7777"`
     - `kCgnatOrDoubleNat`: `"coop: WARNING: Double-NAT or ISP CGNAT detected (router=<upnpIp>, internet=<stunIp>). Direct WAN UDP will not reach you; use LAN / Tailscale / ZeroTier (or Phase 2 Hole Punching)."`
     - `kNoGateway` / `kRejected`: `"coop: UPnP unavailable (<detail>). Works on LAN / VPN, or forward UDP <port> manually."`
   - Always call `UpnpUnmapUdpPort(cfg.coopPort)` on clean exit (`Shutdown()` / `OnProcessExit()`).

**Verification (Step 2.5):**
- Add unit tests in `platform_test.cpp` for `IsPrivateOrCgnatIpv4()` (testing `100.64.0.1`, `192.168.1.1`, `10.0.0.1`, `172.16.0.1`, and a public IP like `8.8.8.8`), SOAP response XML parsing, and STUN XOR-MAPPED-ADDRESS decoding.


---

### Step 3 — Host-Only Save Data Bundler (`save_bundle.{h,cpp}`)
**Goal:** Host packs its current save folder at connect time; Guest unpacks it into an isolated temp folder so both start with identical saves, while **only Host persists saves**.

1. Create `dotd/src/platform/net/save_bundle.h` and `.cpp`:
   - `bool PackSaveFolder(const std::string& rootDir, std::vector<uint8_t>* outBytes, uint32_t* outCrc32);`
     - Walks `rootDir` deterministically (sorted lexicographically by relative path using `/` separators!).
     - Format: `[uint32_t magic 'DSV1'] [uint32_t fileCount]` followed by `fileCount` entries of `[uint16_t relPathLen][char relPath...][uint32_t fileSize][uint8_t bytes...]`.
     - Rejects paths containing `..` or absolute roots; caps total bundle size at 4 MiB (DotD PS3 saves are typically 50–300 KB).
     - If `rootDir` does not exist or is empty, packs `fileCount = 0` (valid empty save state!).
   - `bool UnpackSaveFolder(const std::vector<uint8_t>& bytes, uint32_t expectedCrc32, const std::string& tempDir);`
     - Verifies CRC32 and magic, removes any stale files in `tempDir`, validates every `relPath` is safe/relative, and writes every file.
   - `std::string CreateGuestTempSaveDir();` / `void CleanupGuestTempSaveDir(const std::string& dir);`
     - Creates `std::filesystem::temp_directory_path() / ("dotd-coop-guest-" + std::to_string(pid))`.
     - Guest calls `dotd::platform::SetSaveDataRoot(tempDir.c_str())` right after unpack.
     - During gameplay, when the game triggers auto-save or manual save:
       - Host writes to Host's real `%LOCALAPPDATA%\dotd\savedata` (persisted permanently!).
       - Guest writes to Guest's temp folder (keeps `cellSaveData` return codes & state identical on both peers, then deleted on exit!).

**Verification (Step 3):**
- Add round-trip unit test in `platform_test.cpp`: create nested test save files, `PackSaveFolder` → `UnpackSaveFolder` into temp dir → verify byte-for-byte equality and CRC rejection on corrupted byte.

---

### Step 4 — Determinism Hardening (Eliminating All Known Desync Traps)
**Goal:** Guarantee that two processes receiving identical inputs produce identical state forever.

1. **`SaveDataRequest` Determinism (`dotd/src/k2000/io/SaveDataRequest.cpp`):**
   - Inspect `CKMemcardRequestQueue::CKMemcardRequestQueue()` (line 26). Add `SetWaitOnPoll();` (identical to `CKLoadRequestQueue` in `BootLoadRequest.cpp:53`) so that when `dotd::platform::DeterministicRequests()` is true, `SaveDataRequest::CheckDone()` (`KRequest::IsFinished`) waits for the worker thread instead of racing with frame count!
   - *Verify:* Confirm no existing `ctest` breaks (especially `menus_c16_test` / save tests — note replays using `SetSaveDataPacer` call `SaveDataAdvance`, so only call `SetWaitOnPoll()` or guard with `!HasSaveDataPacer()` so `SetSaveDataPacer` tests keep exact replay timing!).
2. **`LoadBarrier` Hook in `KRequest::IsFinished` (`dotd/src/k2000/misc/KRequest.cpp`):**
   - Right after `KRequest::IsFinished` finishes waiting on a pending worker request under `DeterministicRequests()`, call `dotd::platform::coop::OnDeterministicRequestCompleted();`.
   - Why? While Host's NVMe loads `LVL010.KP3` in 0.2 s and Guest's HDD takes 1.8 s, `OnDeterministicRequestCompleted()` sends `LOAD_BARRIER` packets and pumps keepalives until BOTH peers finish the load, then both continue on the exact same tick `T` with zero timeout or drift!
3. **Rumble Isolation (`dotd/src/platform/cell/pad.cpp`):**
   - In `cellPadSetActDirect(uint32_t port_no, CellPadActParam* param)`:
     ```cpp
     if (dotd::platform::coop::IsActive()) {
         if (static_cast<int>(port_no) != dotd::platform::coop::LocalPort()) return CELL_OK;
         dotd::platform::sdl::Rumble(0, param->motor[0], param->motor[1]);
         return CELL_OK;
     }
     ```
4. **Cosmetic Render-Path RNG Isolation (`dotd/src/crt/rand.h` & `.cpp`):**
   - Add `int32_t crt::cosmetic_rand();` (its own thread-local LCG).
   - Add helper `inline int32_t CoopSafeCosmeticRand() { return dotd::platform::coop::IsActive() ? crt::cosmetic_rand() : Rand_Int(); }` and use it in the 5 purely visual frustum-culled FX files:
     - `dotd/src/k2000/scenegraph/CGlowNodeFx.cpp`
     - `dotd/src/k2000/scenegraph/CFogBoxNodeFx.cpp`
     - `dotd/src/k2000/scenegraph/CCloudsNodeFx.cpp`
     - `dotd/src/k2000/scenegraph/CSparkNodeFx.cpp`
     - `dotd/src/k2000/scenegraph/CParticlesNodeFx_2.cpp`
   - Notice: When `coop::IsActive()` is `false`, `Rand_Int()` is called identically, preserving 100% vanilla parity!

**Verification (Step 4):**
- Run `work/tests_x64.cmd` → 100% of existing tests pass with zero diff.

---

### Step 5 — Core `CoopSession` State Machine (`coop_session.{h,cpp}`) & `RunFrames` Integration
**Goal:** Implement handshake, save transfer, virtual clock, dual-port input ring buffer, lockstep gate, and drift pacing.

1. **Public API (`dotd/src/platform/net/coop_session.h`):**
   ```cpp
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

   bool IsActive();
   int  LocalPort();         // 0 for Host, 1 for Guest
   void SetSyncStateProvider(SyncStateProvider fn);
   // Optional override for automated headless tests (replaces sdl::ReadPad(0, ...) when set):
   void SetLocalInputProvider(PadSource fn);

   // Runs blocking handshake (pumping SDL events if windowed so OS window stays alive) before GameMain().
   // On success: overrides cfg.language / cfg.enterButton (Guest), configures SaveDataRoot (Guest),
   // installs SetSystemTimeSource, SetDeterministicRequests(true), and SetPadSource.
   bool InitAndHandshake(Config& cfg, bool headless);
   void Shutdown();

   // Called from platform/frame_loop.cpp around every GameMain_Frame():
   // BeforeFrame returns false if connection dropped / user aborted.
   bool BeforeFrame();
   void AfterFrame();

   // Called from KRequest::IsFinished after a deterministic load settles:
   void OnDeterministicRequestCompleted();
   }
   ```

2. **Handshake Flow (`InitAndHandshake`):**
   - **Host:**
     - Opens `UdpSocket` on `cfg.coopPort`.
     - Packs Host's `SaveDataRoot()` via `PackSaveFolder()`.
     - Updates window title: `"Dawn of the Dragon — Co-op Host: waiting for Partner on UDP port <port>..."` and logs the same message (so `launcher.ps1`'s log pane shows it immediately!).
     - Loops (pumping `sdl::PumpEvents()` + checking `CELL_SYSUTIL_REQUEST_EXITGAME` if not headless) until `HELLO` arrives from Guest (or `coopTimeoutSec` expires).
     - Validates `buildTag` / `dataHash`, sends `WELCOME`, streams `SAVE_CHUNK`s with stop-and-wait ACK (fast: 300 KB = ~300 chunks, completes in <100 ms over LAN/broadband), sends `START_GO`, waits for Guest's `START_GO` ACK.
   - **Guest:**
     - Resolves `cfg.coopAddress` + `cfg.coopPort` into `Endpoint`.
     - Opens `UdpSocket` on port `0` (ephemeral).
     - Updates window title: `"Dawn of the Dragon — Co-op Guest: connecting to <ip>:<port>..."`.
     - Sends `HELLO` every 100 ms until `WELCOME` arrives.
     - Applies `cfg.language = welcome.language`, `cfg.enterButton = welcome.enterButton`, `delay = welcome.delayFrames`.
     - Receives all `SAVE_CHUNK`s, verifies CRC32, unpacks to `CreateGuestTempSaveDir()`, calls `SetSaveDataRoot(tempDir)`.
     - Exchanges `START_GO`, then enters Frame 0!

3. **Virtual Clock & Pad Routing:**
   - Virtual clock callback: `int64_t CoopTime() { return 1000000LL + static_cast<int64_t>(g_simFrame) * 16667LL; }`.
   - `CoopPadSource(int port, uint16_t words[24])`:
     - If `port == 0`: decode `g_confirmedHostPad[g_simFrame]` into `words`, return `true`.
     - If `port == 1`: decode `g_confirmedGuestPad[g_simFrame]` into `words`, return `true`.
     - If `port >= 2`: return `false`.
   - **Crucial detail:** Because `CoopPadSource` returns `true` for BOTH port 0 and port 1 from Frame 0, `cellPadGetInfo2` automatically reports 2 connected DualShock controllers!
     - On **Host**, local `sdl::ReadPad(0, ...)` produces Port 0 inputs (Spyro).
     - On **Guest**, local `sdl::ReadPad(0, ...)` produces Port 1 inputs (Cynder) — so Guest plays with their own keyboard/controller seamlessly!
   - Pre-fill neutral `CompactPad` for both ports on frames `0 .. D-1` (so frame 0 runs immediately without deadlock).

4. **Per-Frame Lockstep (`BeforeFrame` / `AfterFrame`):**
   - `BeforeFrame()`:
     1. Read local input (from `g_localInputProvider` if set, else `sdl::ReadPad(0, words)`), encode to `CompactPad`, store in `g_localRing[(g_simFrame + D) % kRingSize]`.
     2. Build `InputPacket` with the last 4 local frames (`g_simFrame + D` down to `g_simFrame + D - 3`) + latest 30-frame `(syncFrame, syncHash)` + `leadQuarterMs`, send via `UdpSocket::SendTo`.
     3. Poll `RecvFrom` in a loop until `g_remoteRing` has a confirmed entry for `g_simFrame`:
        - Store every received redundant frame `latestFrame - i` not already present.
        - Check incoming `syncHash` against our stored local hash for `pkt.syncFrame` (see Step 6).
        - Respond to `PING` / `PONG`, `LOAD_BARRIER`, and `GOODBYE`.
        - Every 25 ms while waiting: resend latest `InputPacket`, pump `sdl::PumpEvents()` (so the user can close the window if Partner crashed!), and check stall timeout (default 15 s → log disconnect and exit cleanly).
     4. Return `true` so `GameMain_Frame()` executes with `g_simFrame` inputs and `CoopTime()`.
   - `AfterFrame()`:
     1. If `g_simFrame > 0 && (g_simFrame % 30 == 0)`: invoke `g_syncProvider(&state)`, store `(g_simFrame, state)` in a small history ring (last 64 checkpoints = 32 s) so incoming hashes from the peer (which arrive a few frames later) can be compared against the exact matching `syncFrame`!
     2. Increment `g_simFrame`.
     3. **Phase-Lock Drift Pacing (native windowed):** If our local peer is consistently receiving remote packets late while the remote peer reports receiving ours early (`leadQuarterMs`), adjust the frame pacing sleep slightly (±0.5 ms) or let SDL's 60 Hz pacer handle steady cadence with a soft catch-up clamp so both machines stay aligned within <1 frame.

5. **`dotd/src/platform/frame_loop.cpp`:**
   ```cpp
   void RunFrames(bool (*frame)(), void (*done)()) {
       while (true) {
           if (!coop::BeforeFrame()) break;
           const bool more = frame();
           coop::AfterFrame();
           if (!more) break;
       }
       done();
   }
   ```

---

### Step 6 — Periodic Sync Checkup & Desync Diagnostics (`CoopStateHash.{h,cpp}`)
**Goal:** Detect any divergence within 0.5 seconds (30 frames) and pinpoint *which* subsystem diverged first.

1. Create `dotd/src/Spyro2008/misc/CoopStateHash.h` and `.cpp`:
   - Implements `bool ComputeCoopSyncState(dotd::platform::coop::SyncState* out)`:
     - **`hRng`:** FNV-1a 64-bit hash of `crt::ThreadRandState()` (`seed`, `initialized`, `last`, `table[32]`).
     - **`hHeroes`:** If `g_pEngine && g_pEngine->m_gameManager`, read hero group (`CKGrpS08Hero*`) via `CKS08GameManager`; hash Hero 0 & Hero 1 world positions (`m_unk54c[3]`), HP, mana, fury, movement mode (`+0x1808`), and state flags; populate `out->hero0Pos[3]` and `out->hero1Pos[3]`.
     - **`hWorld`:** Hash `g_pEngine->m_gameLoop->m_mode`, `CKS08GameManager::m_gameState.m_ui8Current`, `CKS08GameManager::GetPlayerCount()`, `CKLoadingManager::m_i32NumCurrentLevel`, `m_ai8LoadedStream[0]`, and `CKTime` current game time (`m_afCurrentTime[0]`).
   - Register `coop::SetSyncStateProvider(&ComputeCoopSyncState)` in `main.cpp` right before `GameMain()`.
2. **Mismatch Handling in `coop_session.cpp`:**
   - When remote `pkt.syncFrame` matches a stored local checkpoint and `pkt.syncHash != local.Combined()`:
     - Log a loud, structured error once per mismatch:
       ```
       coop: DESYNC DETECTED at frame 1470! local=0x... remote=0x...
       ```
     - Send `SYNC_DIAG` packet containing `{hRng, hHeroes, hWorld, hero0Pos, hero1Pos}` to peer.
     - Upon receiving peer's `SYNC_DIAG`, log an exact side-by-side diff (`RNG: MATCH/DIFF`, `HEROES: MATCH/DIFF`, `WORLD: MATCH/DIFF`, `Spyro delta=(dx,dy,dz)`, `Cynder delta=(dx,dy,dz)`).
     - Update window title with `[DESYNC @ F1470]` so testers notice immediately.
     - If `--coop-desync-dump <dir>` was passed, write `desync_<role>_F<frame>.txt` to that directory.
     - *(Phase 1.5 follow-up: add optional auto-resync button / hotkey that calls `CKSavingManager` checkpoint reload on both peers.)*

---

### Step 7 — Automated Headless 2-Process Loopback Test (`coop_loopback_test.cpp`)
**Goal:** Prove end-to-end 2P P2P co-op automatically in `ctest` with zero manual clicking!

1. Create `dotd/tests/c15/coop_loopback_test.cpp`:
   - Supports acting as a coordinator (spawns two child processes of itself or `dotd.exe` using OS process spawn: Host on an ephemeral UDP port + Guest joining `127.0.0.1:<port>`).
   - Feeds deterministic synthetic inputs to both Host (Port 0: presses Start through menus / moves Spyro) and Guest (Port 1: presses buttons / moves Cynder) for **600 frames** (and optionally a longer `--frames 3000` stress mode).
   - Asserts:
     1. Handshake + Save Bundle transfer succeeds in <5 s.
     2. Both processes exit cleanly with code `0`.
     3. Both processes report **0 desyncs** across all 20 sync checkpoints (frames 30, 60, ..., 600).
     4. Final `syncHash` printed by Host and Guest are **identical**.
     5. Guest's temp save directory is cleaned up, and Host's real save directory is untouched (uses a test temp dir for Host too).
2. Wire into `dotd/CMakeLists.txt` (skipped with return code `77` when `DOTD_USRDIR` is unset, matching all other C15 tests).

**Verification (Step 7):**
- Run `ctest --test-dir dotd/build/windows-msvc -C RelWithDebInfo -R coop_loopback --output-on-failure`.
- Manual visual test on one PC: open two terminals, run:
  - Terminal 1: `dotd.exe --windowed --window 960x540 --coop-host 7777 --coop-delay 3`
  - Terminal 2: `dotd.exe --windowed --window 960x540 --coop-join 127.0.0.1:7777`
  - Boot into LVL010, confirm Spyro (Window 1) and Cynder (Window 2) both respond independently, play through the first fight, save at a checkpoint, verify save appears ONLY in Host's save folder and 0 desyncs are logged!

---

### Step 8 — Launcher UI Integration (`dotd/launcher.ps1`)
**Goal:** Clean, zero-confusion Host / Join controls right inside the existing Windows Forms launcher.

1. Add an **"Online Co-op (2P)"** `GroupBox` to `$layout` in `dotd/launcher.ps1` (right below the `Game` group box, above the `$log` text box):
   - **Mode selector** (`ComboBox` or 3 `RadioButton`s):
     - `Solo / Local Co-op` *(default — launches vanilla `dotd.exe` with no co-op flags)*
     - `Host Online Co-op (Player 1 - Spyro)`
     - `Join Online Co-op (Player 2 - Cynder)`
   - **Host controls** (shown/enabled in Host mode):
     - `Port` numeric/text input (default `7777`, saved to `dotd.ini` as `coop_port`)
     - `Input delay` dropdown: `2 frames (LAN / <40 ms)`, `3 frames (Default / <80 ms)`, `4 frames (High ping)`, `5 frames`, `6 frames` (saved as `coop_delay`)
     - **`Copy LAN IP`** button (copies local IPv4 + `:port` to clipboard) + short tooltip explaining port-forwarding / ZeroTier / Tailscale for WAN until WebRTC Room Codes arrive.
     - Info label: *"Your save data is shared at start and saved only on your PC."*
   - **Join controls** (shown/enabled in Join mode):
     - `Host IP:Port` text box (default `127.0.0.1:7777`, saved as `coop_host_addr`)
     - Info label: *"Wait for Host to start; settings & save sync automatically (your local saves are untouched)."*
2. Update **`Start-Game`** (`launcher.ps1` lines 871–885):
   - Build `$args = @()`:
     - If Host: `$args += @("--coop-host", $port, "--coop-delay", $delay)`
     - If Join: `$args += @("--coop-join", $hostAddr)` (validate non-empty `ip:port` before launching!)
   - Launch `"$Exe" $($args -join ' ')` inside the existing `Start-BatchJob` so all connection/handshake/desync logs stream straight into the launcher's log box!
3. Update `launcher.ps1 -SelfTest`:
   - Add test assertions verifying `coop_port`, `coop_host_addr`, and `coop_delay` round-trip through `Read-Ini` / `Write-IniValues`.

**Verification (Step 8):**
- Run `powershell -NoProfile -ExecutionPolicy Bypass -File dotd/launcher.ps1 -SelfTest` → exits 0.
- Run `powershell -NoProfile -ExecutionPolicy Bypass -File dotd/launcher.ps1 -Screenshot work/scratch-coop/launcher.png` → inspect visually to confirm clean DPI-scaled layout with no clipped labels.

---

## 4. Phase 2 Roadmap (After MVP Is Solid & Playtested)

Once Steps 1–8 are rock-solid over LAN / UPnP / Tailscale:
1. **Automatic 3-Stage Connection Cascade (UPnP → Hole Punching → Rate-Limited TURN):**
   - **Stage 1 (Direct UDP + UPnP):** Try `UpnpMapUdpPort()` + STUN IP cross-check. If `kOk`, try direct UDP `HELLO` for 3 seconds. Fastest path, zero external servers.
   - **Stage 2 (Automatic Fallback → UDP Hole Punching / WebRTC ICE+STUN):** Triggered automatically whenever `UpnpStatus != kOk` (UPnP disabled, Double-NAT, CGNAT) *or* Direct `HELLO` times out after 3 s. Both peers exchange a **6-letter Room Code** via a tiny stateless Cloudflare Worker signaling endpoint, query STUN, and punch simultaneous outbound UDP pinholes (`libdatachannel` natively + `RTCPeerConnection` in WASM — also enabling **Desktop ↔ Chrome WebAssembly cross-play**!).
   - **Stage 3 (Automatic Fallback → Anti-Abuse Rate-Limited TURN Relay):** Used *only* when both peers report Stage 2 hole-punching failed (strict symmetric NAT, ~5–10% of networks). **Abuse-prevention guardrails:**
     - **Zero hardcoded static credentials in source/binaries:** The signaling Worker mints short-lived HMAC/ephemeral TURN credentials (e.g. 10–60 min TTL via Cloudflare Calls TURN API or `coturn` `use-auth-secret`) *only* for a valid 2-peer room where both peers reported `punch_failed`.
     - **Strict per-IP & room limits:** Max 5 rooms/hour per IP, strictly 2 peers per room, automatic room expiry after 5 min idle.
     - **Strict bandwidth & session caps:** Cap TURN allocation rate at **~64 KB/s (512 kbps)** and **~50 MB/session** (ample for 3+ hours of 4.3 KB/s DotD co-op, useless for streaming/torrent abuse!).
     - **Global monthly budget kill-switch:** Track cumulative relay usage in the Worker; if approaching free-tier limit (e.g. 500 GB/month out of 1 TB), gracefully return `"Relay quota paused — use Direct IP / Tailscale"` so there is never an unexpected bill. Also support optional user-supplied `coop_turn_url` in `dotd.ini` for self-hosted `coturn`.
2. **Checkpoint Auto-Resync on Rare Desync:** Trigger `CKSavingManager` checkpoint snapshot + reload automatically if a desync ever triggers in the wild.
3. **Independent Per-Player Cameras + Optional Loose Tether:** Split `RenderGameFrame`'s camera per local peer while packing 2-byte quantized camera yaw into `CompactPad` so camera-relative movement stays 100% deterministic.
4. **Mid-Session Drop-In / Reconnect:** Allow Guest to disconnect and reconnect seamlessly without restarting the host's game (via Host checkpoint save sync).

---

## 5. Quick Checklist for the Implementing Agent

- [ ] Step 1: `CMakeLists.txt` (`ws2_32`, `DOTD_BUILD_TAG` source hash), `config.h/.cpp` CLI flags & 60 Hz lock, `main.cpp` 1280x720 FB clamp, `app.cpp`/`frame_loop.cpp` disable F1/F2 in co-op.
- [ ] Step 2: `udp_socket.h/.cpp` (with `SIO_UDP_CONNRESET` disabled on Windows!) + `platform_test` loopback pass.
- [ ] Step 2.5: `upnp.h/.cpp` (SSDP + SOAP `AddPortMapping`/`DeletePortMapping` + CGNAT/RFC1918 + 20-byte STUN cross-check) + `platform_test` parsing tests.
- [ ] Step 3: `save_bundle.h/.cpp` pack/unpack + CRC32 + temp dir cleanup + `platform_test` round-trip pass.
- [ ] Step 4: `SaveDataRequest` deterministic wait-on-poll, `KRequest::IsFinished` load barrier hook, `pad.cpp` rumble isolation, `crt::cosmetic_rand()` for the 5 FX render classes.
- [ ] Step 5: `coop_protocol.h` + `coop_session.h/.cpp` + `frame_loop.cpp` hooks.
- [ ] Step 6: `CoopStateHash.h/.cpp` + 30-frame sync checkup + `SYNC_DIAG` diff logging.
- [ ] Step 7: `coop_loopback_test.cpp` passing in `ctest` + manual 2-window LVL010 playtest.
- [ ] Step 8: `launcher.ps1` Online Co-op UI (with UPnP status + copy IP) + `-SelfTest` pass + `work/tests_x64.cmd` full vanilla parity regression pass.
