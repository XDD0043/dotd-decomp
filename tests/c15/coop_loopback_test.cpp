// coop_loopback_test.cpp - automated 2-process headless P2P co-op loopback verification.
// Spawns Host and Guest instances talking over 127.0.0.1 UDP, transfers a synthetic Host save folder,
// exchanges scripted Port 0 + Port 1 inputs for 450 deterministic frames, and verifies 0 desyncs and
// identical final state hashes across both processes.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "Spyro2008/misc/CoopStateHash.h"
#include "k2000/misc/ClassRegistry.h"
#include "k2000/system/CellSysutilCallback.h"
#include "platform/cell/pad.h"
#include "platform/cell/savedata.h"
#include "platform/cell/sysutil.h"
#include "platform/config.h"
#include "platform/gfx/device.h"
#include "platform/net/coop_session.h"
#include "platform/net/save_bundle.h"
#include "platform/net/udp_socket.h"

namespace {

std::string g_childOutFile;
bool g_childIsHost = false;
int g_lastActiveHz = 0;
int g_rejoinPort = 0;
uint32_t g_rejoinAtFrame = 0;
bool g_rejoinTriggered = false;

bool ScriptedLocalInput(int port, uint16_t words[24]) {
    std::memset(words, 0, sizeof(uint16_t) * 24);
    words[4] = words[5] = words[6] = words[7] = 128;
    const uint32_t f = dotd::platform::coop::CurrentFrame();
    const int hz = dotd::platform::coop::CurrentHz();
    if (hz > 0) g_lastActiveHz = hz;
    if (port == 0 && g_rejoinPort > 0 && !g_rejoinTriggered && f >= g_rejoinAtFrame &&
        dotd::platform::coop::CanHostRejoin()) {
        g_rejoinTriggered = true;
        dotd::platform::coop::BeginHostRejoinUdpForTest(g_rejoinPort, 3);
    }
    if (port == 0) {
        // Host exercises dynamic 60 -> 120 -> 240 -> 30 -> 60 Hz step transitions mid-session to prove bit-exact sync.
        if (f == 40) dotd::platform::coop::RequestRateSwitchForTest(120);
        if (f == 120) dotd::platform::coop::RequestRateSwitchForTest(240);
        if (f == 270) dotd::platform::coop::RequestRateSwitchForTest(30);
        if (f == 400) dotd::platform::coop::RequestRateSwitchForTest(60);
        // Host presses Cross/Start periodically to advance logos/menus deterministically.
        if (f == 120 || f == 240 || f == 320) words[3] |= CELL_PAD_CTRL_START;
        if (f >= 340 && f <= 360) words[6] = 220;
    } else if (port == 1) {
        // Guest exercises independent stick + face buttons on Port 1.
        if (f >= 200 && f <= 260) words[6] = 32;
        if (f == 300 || f == 380) words[3] |= CELL_PAD_CTRL_CROSS;
    }
    return true;
}

void OnChildExit() {
    const uint32_t desyncs = dotd::platform::coop::DesyncCount();
    const uint64_t hash = dotd::platform::coop::LastSyncHash();
    const uint32_t ranFrames = dotd::platform::coop::CurrentFrame();
    const int curHz = dotd::platform::coop::CurrentHz();
    const int endHz = curHz > 0 ? curHz : g_lastActiveHz;
    dotd::platform::coop::Shutdown();
    if (!g_childOutFile.empty()) {
        std::ofstream out(g_childOutFile, std::ios::trunc);
        out << desyncs << " " << hash << " " << ranFrames << " " << endHz << "\n";
    }
    std::printf("coop_loopback(%s): frames=%u desyncs=%u hz=%d hash=0x%016llx\n", g_childIsHost ? "host" : "guest",
                ranFrames, desyncs, endHz, static_cast<unsigned long long>(hash));
    std::fflush(stdout);
}

int RunPeerChild(bool isHost, int port, const std::string& hostSaveDir, long frames, const std::string& outFile) {
    g_childIsHost = isHost;
    g_childOutFile = outFile;
    dotd::platform::Config cfg;
    dotd::platform::LoadConfig(0, nullptr, cfg);
    if (cfg.usrdir.empty()) return 77;

    cfg.coopMode = isHost ? dotd::platform::Config::CoopMode::kHost : dotd::platform::Config::CoopMode::kJoin;
    cfg.coopFpsMode = dotd::platform::Config::CoopFpsMode::kDynamic240;
    cfg.coopAddress = "127.0.0.1";
    cfg.coopPort = port;
    cfg.coopDelay = 3;
    cfg.coopTimeoutSec = 25;
    cfg.coopNoUpnp = true;
    cfg.fps = 60;
    cfg.frameRate = 60;
    dotd::platform::MutableConfig() = cfg;

    if (isHost && !hostSaveDir.empty()) {
        dotd::platform::SetSaveDataRoot(hostSaveDir.c_str());
    }

    const dotd::gfx::ScreenSize screen = dotd::gfx::ScreenSizeFor(0, 0);
    dotd::gfx::ConfigureScreen(screen);
    dotd::platform::SetFrameLimit(frames);
    dotd::platform::coop::SetSyncStateProvider(&dotd::coop::ComputeSyncState);
    dotd::platform::coop::SetLocalInputProvider(&ScriptedLocalInput);

    if (!dotd::platform::coop::InitAndHandshake(cfg, /*headless=*/true)) {
        std::fprintf(stderr, "coop_loopback_test(%s): handshake failed\n", isHost ? "host" : "guest");
        return 1;
    }

    // Verify Guest received Host's synthetic save file in its isolated temp save folder.
    if (!isHost) {
        const std::filesystem::path expected =
            std::filesystem::path(dotd::platform::SaveDataRoot()) / "BLUS30205-TEST" / "MARKER.BIN";
        if (!std::filesystem::exists(expected)) {
            std::fprintf(stderr, "coop_loopback_test(guest): Host save marker missing at %s\n",
                         expected.string().c_str());
            dotd::platform::coop::Shutdown();
            return 2;
        }
    }

    std::atexit(OnChildExit);
    RegisterAllClasses();
    const char* const gameArgv[] = {"/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN"};
    return GameMain(1, gameArgv);
}

}  // namespace

int main(int argc, char** argv) {
    // Child mode?
    std::string role;
    int port = 0;
    long frames = 450;
    std::string hostSaveDir;
    std::string outFile;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--role") == 0 && i + 1 < argc) role = argv[++i];
        else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--rejoin-port") == 0 && i + 1 < argc) g_rejoinPort = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--rejoin-at") == 0 && i + 1 < argc) {
            g_rejoinAtFrame = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frames = std::atol(argv[++i]);
        else if (std::strcmp(argv[i], "--savedir") == 0 && i + 1 < argc) hostSaveDir = argv[++i];
        else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) outFile = argv[++i];
    }
    if (!role.empty()) {
        return RunPeerChild(role == "host", port, hostSaveDir, frames, outFile);
    }

    // Coordinator mode: check DOTD_USRDIR first.
    dotd::platform::Config cfg;
    dotd::platform::LoadConfig(0, nullptr, cfg);
    if (cfg.usrdir.empty()) {
        std::printf("coop_loopback_test: skipped (no DOTD_USRDIR)\n");
        return 77;
    }

    // Pick a free ephemeral UDP port cleanly, then close it before spawning Host.
    int chosenPort = 0;
    {
        dotd::platform::net::UdpSocket probe;
        if (!probe.Open(0)) return 1;
        chosenPort = probe.LocalPort();
    }

    // Create a temporary Host save dir with a marker file to prove Host->Guest save transfer.
    const std::string tempHostSave = dotd::platform::net::CreateGuestTempSaveDir();
    const std::string tempOutDir = dotd::platform::net::CreateGuestTempSaveDir();
    const std::string hostOut = tempOutDir + "/host.txt";
    const std::string guestOut = tempOutDir + "/guest.txt";
    {
        std::filesystem::create_directories(std::filesystem::path(tempHostSave) / "BLUS30205-TEST");
        std::ofstream marker(std::filesystem::path(tempHostSave) / "BLUS30205-TEST" / "MARKER.BIN", std::ios::binary);
        marker << "HOST_SAVE_SYNC_OK";
    }

#ifdef _WIN32
    auto spawnChild = [&](const std::string& cmdLine, PROCESS_INFORMATION* pi) -> bool {
        STARTUPINFOA si = {};
        si.cb = sizeof(si);
        std::string mutableCmd = cmdLine;
        return CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, pi) != 0;
    };

    const std::string exe = std::string("\"") + argv[0] + "\"";
    const std::string hostCmd = exe + " --role host --port " + std::to_string(chosenPort) + " --frames " +
                                std::to_string(frames) + " --savedir \"" + tempHostSave + "\" --out \"" + hostOut +
                                "\"";
    const std::string guestCmd = exe + " --role guest --port " + std::to_string(chosenPort) + " --frames " +
                                 std::to_string(frames) + " --out \"" + guestOut + "\"";

    PROCESS_INFORMATION piHost = {}, piGuest = {};
    if (!spawnChild(hostCmd, &piHost)) {
        std::fprintf(stderr, "coop_loopback_test: failed to spawn Host\n");
        return 1;
    }
    Sleep(150);
    if (!spawnChild(guestCmd, &piGuest)) {
        TerminateProcess(piHost.hProcess, 1);
        CloseHandle(piHost.hProcess);
        CloseHandle(piHost.hThread);
        std::fprintf(stderr, "coop_loopback_test: failed to spawn Guest\n");
        return 1;
    }

    HANDLE handles[2] = {piHost.hProcess, piGuest.hProcess};
    const DWORD waitRc = WaitForMultipleObjects(2, handles, TRUE, 90000);
    DWORD hostCode = 99, guestCode = 99;
    if (waitRc == WAIT_TIMEOUT) {
        std::fprintf(stderr, "coop_loopback_test: TIMEOUT waiting for Host/Guest\n");
        TerminateProcess(piHost.hProcess, 1);
        TerminateProcess(piGuest.hProcess, 1);
    } else {
        GetExitCodeProcess(piHost.hProcess, &hostCode);
        GetExitCodeProcess(piGuest.hProcess, &guestCode);
    }
    CloseHandle(piHost.hProcess);
    CloseHandle(piHost.hThread);
    CloseHandle(piGuest.hProcess);
    CloseHandle(piGuest.hThread);

    uint32_t hDesync = 999, gDesync = 999, hFrames = 0, gFrames = 0;
    int hHz = 0, gHz = 0;
    uint64_t hHash = 0, gHash = 0;
    {
        std::ifstream f(hostOut);
        f >> hDesync >> hHash >> hFrames >> hHz;
    }
    {
        std::ifstream f(guestOut);
        f >> gDesync >> gHash >> gFrames >> gHz;
    }

    dotd::platform::net::CleanupGuestTempSaveDir(tempHostSave);
    dotd::platform::net::CleanupGuestTempSaveDir(tempOutDir);

    std::printf("coop_loopback_test: host(rc=%lu frames=%u desync=%u hz=%d hash=0x%016llx) "
                "guest(rc=%lu frames=%u desync=%u hz=%d hash=0x%016llx)\n",
                hostCode, hFrames, hDesync, hHz, static_cast<unsigned long long>(hHash), guestCode, gFrames, gDesync,
                gHz, static_cast<unsigned long long>(gHash));
    if (hostCode != 0 || guestCode != 0) return 1;
    if (hDesync != 0 || gDesync != 0) return 1;
    if (hHash == 0 || hHash != gHash) return 1;
    if (hFrames < 420 || gFrames < 420) return 1;
    if (gHz != 60) return 1;
    std::printf("coop_loopback_test: PASS (0 desyncs across 60->120->240->30->60 Hz, bit-exact final hash 0x%016llx)\n",
                static_cast<unsigned long long>(hHash));

    // ---- Phase 2: End-to-end Hot Rejoin proof (Host+Guest1 -> Guest1 disconnects @ F200 -> Host plays Solo AI
    // F200..F300 -> Guest2 rejoins from F0, fast-forwards F0..F300, plays live F300..F420 -> bit-exact hash!) ----
    int p1 = 0, p2 = 0;
    {
        dotd::platform::net::UdpSocket a, b;
        if (!a.Open(0) || !b.Open(0)) return 1;
        p1 = a.LocalPort();
        p2 = b.LocalPort();
    }
    const std::string rSave = dotd::platform::net::CreateGuestTempSaveDir();
    const std::string rOut = dotd::platform::net::CreateGuestTempSaveDir();
    const std::string rHostOut = rOut + "/rhost.txt";
    const std::string rGuest1Out = rOut + "/rguest1.txt";
    const std::string rGuest2Out = rOut + "/rguest2.txt";
    {
        std::filesystem::create_directories(std::filesystem::path(rSave) / "BLUS30205-TEST");
        std::ofstream marker(std::filesystem::path(rSave) / "BLUS30205-TEST" / "MARKER.BIN", std::ios::binary);
        marker << "HOST_SAVE_SYNC_OK";
    }
    const std::string rHostCmd = exe + " --role host --port " + std::to_string(p1) + " --rejoin-port " +
                                 std::to_string(p2) + " --rejoin-at 300 --frames 420 --savedir \"" + rSave +
                                 "\" --out \"" + rHostOut + "\"";
    const std::string rGuest1Cmd =
        exe + " --role guest --port " + std::to_string(p1) + " --frames 200 --out \"" + rGuest1Out + "\"";
    const std::string rGuest2Cmd =
        exe + " --role guest --port " + std::to_string(p2) + " --frames 420 --out \"" + rGuest2Out + "\"";

    PROCESS_INFORMATION rHost = {}, rG1 = {}, rG2 = {};
    if (!spawnChild(rHostCmd, &rHost)) return 1;
    Sleep(150);
    if (!spawnChild(rGuest1Cmd, &rG1)) { TerminateProcess(rHost.hProcess, 1); return 1; }
    // Wait for Guest #1 to disconnect at frame 200, then let Host run Solo AI to frame 300 and spawn Guest #2!
    WaitForSingleObject(rG1.hProcess, 60000);
    CloseHandle(rG1.hProcess);
    CloseHandle(rG1.hThread);
    Sleep(300);
    if (!spawnChild(rGuest2Cmd, &rG2)) { TerminateProcess(rHost.hProcess, 1); return 1; }

    HANDLE rHandles[2] = {rHost.hProcess, rG2.hProcess};
    const DWORD rWait = WaitForMultipleObjects(2, rHandles, TRUE, 90000);
    DWORD rhCode = 99, rg2Code = 99;
    if (rWait == WAIT_TIMEOUT) {
        std::fprintf(stderr, "coop_loopback_test: REJOIN TIMEOUT\n");
        TerminateProcess(rHost.hProcess, 1);
        TerminateProcess(rG2.hProcess, 1);
    } else {
        GetExitCodeProcess(rHost.hProcess, &rhCode);
        GetExitCodeProcess(rG2.hProcess, &rg2Code);
    }
    CloseHandle(rHost.hProcess);
    CloseHandle(rHost.hThread);
    CloseHandle(rG2.hProcess);
    CloseHandle(rG2.hThread);

    uint32_t rhDes = 999, rg2Des = 999, rhFr = 0, rg2Fr = 0;
    int rhHz = 0, rg2Hz = 0;
    uint64_t rhHash = 0, rg2Hash = 0;
    { std::ifstream f(rHostOut); f >> rhDes >> rhHash >> rhFr >> rhHz; }
    { std::ifstream f(rGuest2Out); f >> rg2Des >> rg2Hash >> rg2Fr >> rg2Hz; }
    dotd::platform::net::CleanupGuestTempSaveDir(rSave);
    dotd::platform::net::CleanupGuestTempSaveDir(rOut);

    std::printf("coop_rejoin_test: host(rc=%lu frames=%u desync=%u hz=%d hash=0x%016llx) "
                "rejoined_guest(rc=%lu frames=%u desync=%u hz=%d hash=0x%016llx)\n",
                rhCode, rhFr, rhDes, rhHz, static_cast<unsigned long long>(rhHash), rg2Code, rg2Fr, rg2Des, rg2Hz,
                static_cast<unsigned long long>(rg2Hash));
    if (rhCode != 0 || rg2Code != 0 || rhDes != 0 || rg2Des != 0 || rhHash == 0 || rhHash != rg2Hash || rhFr < 400 ||
        rg2Fr < 400) {
        return 1;
    }
    std::printf("coop_rejoin_test: PASS (disconnect -> Solo AI -> Hot Rejoin fast-forward -> bit-exact hash 0x%016llx)\n",
                static_cast<unsigned long long>(rhHash));
    return 0;
#else
    dotd::platform::net::CleanupGuestTempSaveDir(tempHostSave);
    dotd::platform::net::CleanupGuestTempSaveDir(tempOutDir);
    std::printf("coop_loopback_test: skipped on non-Windows\n");
    return 77;
#endif
}
