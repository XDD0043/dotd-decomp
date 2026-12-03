// Unit tests for the platform shims that need no game data and no window.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "platform/cell/cell_errors.h"
#include "platform/cell/fs.h"
#include "platform/cell/l10n.h"
#include "platform/cell/pad.h"
#include "platform/cell/sys_sync.h"
#include "platform/cell/sysutil.h"
#include "platform/config.h"
#include "platform/net/coop_protocol.h"
#include "platform/net/save_bundle.h"
#include "platform/net/udp_socket.h"
#include "platform/net/upnp.h"

static int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static uint16_t g_fakeWords[24];
static bool FakePad(int port, uint16_t words[24]) {
    if (port != 0) return false;
    std::memcpy(words, g_fakeWords, sizeof(g_fakeWords));
    return true;
}

static int g_exitEvents = 0;
static void OnSysutil(uint64_t status, uint64_t, void*) {
    if (status == CELL_SYSUTIL_REQUEST_EXITGAME) ++g_exitEvents;
}

int main() {
    // path mapping
    dotd::platform::MutableConfig().usrdir = "D:/games/dotd/USRDIR";
    std::string host;
    bool writable = true;
    CHECK(dotd::platform::MapPs3Path("/dev_bdvd/PS3_GAME/USRDIR/GAME.KP3", &host, &writable));
    CHECK(host == "D:/games/dotd/USRDIR/GAME.KP3");
    CHECK(!writable);
    CHECK(dotd::platform::MapPs3Path("/app_home\\LVL000\\LVL000.KP3", &host, &writable));
    CHECK(host == "D:/games/dotd/USRDIR/LVL000/LVL000.KP3");
    CHECK(dotd::platform::MapPs3Path("/dev_bdvd/PS3_GAME/USRDIR", &host, &writable));
    CHECK(host == "D:/games/dotd/USRDIR");
    CHECK(!dotd::platform::MapPs3Path("/dev_bdvd/PS3_GAME/USRDIRX/a", &host, &writable));
    CHECK(!dotd::platform::MapPs3Path("/dev_hdd0/game/x", &host, &writable));
    CHECK(sizeof(CellFsStat) == 52);

    // UCS-2 -> UTF-8
    const uint16_t text[] = {'S', 'p', 0x00e9, 0x20ac};  // "Spé€"
    uint8_t out[16];
    size_t srcLen = 4, dstLen = sizeof(out);
    CHECK(UCS2stoUTF8s(text, &srcLen, out, &dstLen) == ConversionOK);
    CHECK(dstLen == 7 && out[2] == 0xC3 && out[3] == 0xA9 && out[4] == 0xE2 && out[5] == 0x82 && out[6] == 0xAC);
    srcLen = 4;
    dstLen = 3;
    CHECK(UCS2stoUTF8s(text, &srcLen, out, &dstLen) == DSTExhausted);
    CHECK(srcLen == 2 && dstLen == 2);

    // lwmutex: recursive lock on the owning thread, unlock balance
    sys_lwmutex_t m;
    sys_lwmutex_attribute_t attr = {0, 0x20, {'t', 'e', 's', 't'}};
    CHECK(sys_lwmutex_create(&m, &attr) == CELL_OK);
    CHECK(sys_lwmutex_lock(&m, 0) == CELL_OK);
    CHECK(sys_lwmutex_trylock(&m) == CELL_OK);
    CHECK(sys_lwmutex_unlock(&m) == CELL_OK);
    CHECK(sys_lwmutex_unlock(&m) == CELL_OK);
    CHECK(sys_lwmutex_unlock(&m) == CellError(CELL_EPERM));
    CHECK(sys_lwmutex_destroy(&m) == CELL_OK);

    // semaphore: max, trywait, timeout
    sys_semaphore_t s = 0;
    CHECK(sys_semaphore_create(&s, nullptr, 2, 3) == CELL_OK);
    CHECK(sys_semaphore_trywait(s) == CELL_OK);
    CHECK(sys_semaphore_trywait(s) == CELL_OK);
    CHECK(sys_semaphore_trywait(s) == CellError(CELL_EBUSY));
    CHECK(sys_semaphore_wait(s, 1000) == CellError(CELL_ETIMEDOUT));
    CHECK(sys_semaphore_post(s, 3) == CELL_OK);
    CHECK(sys_semaphore_post(s, 1) == CellError(CELL_EBUSY));  // above max
    CHECK(sys_semaphore_destroy(s) == CELL_OK);

    // pad: len = 0 when nothing changed, header word, press-mode area cleared
    dotd::platform::SetPadSource(&FakePad);
    std::memset(g_fakeWords, 0, sizeof(g_fakeWords));
    g_fakeWords[4] = g_fakeWords[5] = g_fakeWords[6] = g_fakeWords[7] = 0x80;
    CHECK(cellPadInit(7) == CELL_OK);
    CHECK(cellPadInit(7) == CellError(CELL_PAD_ERROR_ALREADY_INITIALIZED));
    CellPadData d;
    std::memset(&d, 0xcd, sizeof(d));
    CHECK(cellPadGetData(0, &d) == CELL_OK);
    CHECK(d.len == CELL_PAD_LEN_CHANGE_DEFAULT && d.button[0] == 0 && d.button[1] == 0x74);
    CHECK(d.button[8] == 0);  // pressure area cleared when press mode is off
    CHECK(cellPadGetData(0, &d) == CELL_OK && d.len == CELL_PAD_LEN_NO_CHANGE);
    g_fakeWords[3] = CELL_PAD_CTRL_CROSS;
    CHECK(cellPadGetData(0, &d) == CELL_OK && d.len == CELL_PAD_LEN_CHANGE_DEFAULT && d.button[3] == CELL_PAD_CTRL_CROSS);
    g_fakeWords[14] = 200;  // pressure only: not reported without press mode
    CHECK(cellPadGetData(0, &d) == CELL_OK && d.len == CELL_PAD_LEN_NO_CHANGE);
    CHECK(cellPadSetPressMode(0, CELL_PAD_PRESS_MODE_ON) == CELL_OK);
    CHECK(cellPadGetData(0, &d) == CELL_OK && d.len == CELL_PAD_LEN_CHANGE_PRESS_ON && d.button[14] == 200);
    CHECK(cellPadGetData(1, &d) == CellError(CELL_PAD_ERROR_NO_DEVICE));
    CellPadInfo2 info;
    CHECK(cellPadGetInfo2(&info) == CELL_OK && info.now_connect == 1 && info.port_status[0] == CELL_PAD_STATUS_CONNECTED);
    CHECK(cellPadEnd() == CELL_OK);

    // sysutil: queued events reach registered callbacks on CheckCallback
    CHECK(cellSysutilRegisterCallback(0, OnSysutil, nullptr) == CELL_OK);
    dotd::platform::PostSysutilEvent(CELL_SYSUTIL_REQUEST_EXITGAME, 0);
    CHECK(g_exitEvents == 0);
    CHECK(cellSysutilCheckCallback() == CELL_OK);
    CHECK(g_exitEvents == 1);
    int32_t lang = -1;
    CHECK(cellSysutilGetSystemParamInt(CELL_SYSUTIL_SYSTEMPARAM_ID_LANG, &lang) == CELL_OK && lang == 1);

    // P2P co-op: CompactPad round-trip
    {
        uint16_t src[24] = {};
        src[CELL_PAD_BTN_OFFSET_DIGITAL1] = CELL_PAD_CTRL_START | CELL_PAD_CTRL_UP;
        src[CELL_PAD_BTN_OFFSET_DIGITAL2] = CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_L2;
        src[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = 200;
        src[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = 40;
        src[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X] = 10;
        src[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y] = 250;
        src[18] = 180;
        src[19] = 0;
        const dotd::platform::net::CompactPad cp = dotd::platform::net::EncodeCompactPad(src);
        uint16_t dst[24] = {};
        dotd::platform::net::DecodeCompactPad(cp, dst);
        CHECK(dst[2] == src[2] && dst[3] == src[3]);
        CHECK(dst[4] == 200 && dst[5] == 40 && dst[6] == 10 && dst[7] == 250);
        CHECK(dst[10] == 255 && dst[14] == 255 && dst[15] == 0);
        CHECK(dst[18] == 180 && dst[19] == 0);
    }

    // P2P co-op: UDP non-blocking loopback
    {
        namespace net = dotd::platform::net;
        net::UdpSocket a, b;
        CHECK(a.Open(0) && a.LocalPort() != 0);
        CHECK(b.Open(0) && b.LocalPort() != 0);
        uint8_t rx[64] = {};
        net::Endpoint from = {};
        CHECK(b.RecvFrom(rx, sizeof(rx), &from) == 0);  // non-blocking empty
        net::Endpoint epB = {};
        CHECK(net::ParseEndpoint("127.0.0.1", b.LocalPort(), &epB));
        const char msg[] = "spyro-p2p";
        CHECK(a.SendTo(epB, msg, sizeof(msg)));
        int got = 0;
        for (int i = 0; i < 50 && got == 0; ++i) got = b.RecvFrom(rx, sizeof(rx), &from);
        CHECK(got == static_cast<int>(sizeof(msg)));
        CHECK(std::memcmp(rx, msg, sizeof(msg)) == 0);
        CHECK(from.port == a.LocalPort());
    }

    // P2P co-op: UPnP / CGNAT IP classifier, XML parser, STUN response decoder
    {
        namespace net = dotd::platform::net;
        uint32_t ip = 0;
        CHECK(net::ParseIpv4String("100.64.12.34", &ip) && net::IsPrivateOrCgnatIpv4(ip));   // CGNAT
        CHECK(net::ParseIpv4String("100.127.255.1", &ip) && net::IsPrivateOrCgnatIpv4(ip));  // CGNAT upper
        CHECK(net::ParseIpv4String("192.168.1.1", &ip) && net::IsPrivateOrCgnatIpv4(ip));
        CHECK(net::ParseIpv4String("10.0.0.5", &ip) && net::IsPrivateOrCgnatIpv4(ip));
        CHECK(net::ParseIpv4String("172.20.0.1", &ip) && net::IsPrivateOrCgnatIpv4(ip));
        CHECK(net::ParseIpv4String("8.8.8.8", &ip) && !net::IsPrivateOrCgnatIpv4(ip));
        CHECK(net::ParseIpv4String("100.63.0.1", &ip) && !net::IsPrivateOrCgnatIpv4(ip));

        std::string val;
        const std::string soap =
            "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
            "<NewExternalIPAddress>203.0.113.42</NewExternalIPAddress>"
            "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>";
        CHECK(net::ExtractXmlTagValue(soap, "NewExternalIPAddress", &val) && val == "203.0.113.42");

        // Synthesize RFC 5389 STUN Binding Success Response with XOR-MAPPED-ADDRESS for 203.0.113.42:54321.
        uint8_t stun[32] = {};
        stun[0] = 0x01; stun[1] = 0x01;  // Binding Success
        stun[2] = 0x00; stun[3] = 0x0c;  // length 12
        stun[4] = 0x21; stun[5] = 0x12; stun[6] = 0xA4; stun[7] = 0x42;  // magic cookie
        for (int i = 0; i < 12; ++i) stun[8 + i] = static_cast<uint8_t>(0x10 + i);
        stun[20] = 0x00; stun[21] = 0x20;  // XOR-MAPPED-ADDRESS
        stun[22] = 0x00; stun[23] = 0x08;  // attr len 8
        stun[24] = 0x00; stun[25] = 0x01;  // IPv4
        const uint16_t xPort = static_cast<uint16_t>(54321u ^ 0x2112u);
        stun[26] = static_cast<uint8_t>(xPort >> 8);
        stun[27] = static_cast<uint8_t>(xPort & 0xffu);
        stun[28] = 203u ^ 0x21u;
        stun[29] = 0u ^ 0x12u;
        stun[30] = 113u ^ 0xA4u;
        stun[31] = 42u ^ 0x42u;
        net::Endpoint parsed = {};
        CHECK(net::ParseStunBindingResponse(stun, sizeof(stun), stun + 8, &parsed));
        CHECK(parsed.IpString() == "203.0.113.42" && parsed.port == 54321u);
    }

    // P2P co-op: save bundle pack / unpack + CRC verification
    {
        namespace net = dotd::platform::net;
        namespace fs = std::filesystem;
        const std::string srcDir = net::CreateGuestTempSaveDir();
        const std::string dstDir = net::CreateGuestTempSaveDir();
        fs::create_directories(fs::path(srcDir) / "BLUS30205-SLOT0");
        {
            std::ofstream f1(fs::path(srcDir) / "BLUS30205-SLOT0" / "USR-DATA", std::ios::binary);
            const char payload[] = "dotd-save-test-payload-12345";
            f1.write(payload, sizeof(payload));
        }
        std::vector<uint8_t> blob;
        uint32_t crc = 0;
        CHECK(net::PackSaveFolder(srcDir, &blob, &crc));
        CHECK(blob.size() > 16);
        CHECK(!net::UnpackSaveFolder(blob, crc ^ 1u, dstDir));  // bad CRC rejected
        CHECK(net::UnpackSaveFolder(blob, crc, dstDir));
        std::ifstream f2(fs::path(dstDir) / "BLUS30205-SLOT0" / "USR-DATA", std::ios::binary);
        std::string got((std::istreambuf_iterator<char>(f2)), std::istreambuf_iterator<char>());
        CHECK(got.size() == sizeof("dotd-save-test-payload-12345") && std::memcmp(got.data(), "dotd-save-test-payload-12345", got.size()) == 0);
        net::CleanupGuestTempSaveDir(srcDir);
        net::CleanupGuestTempSaveDir(dstDir);
    }

    if (g_failures == 0) std::printf("platform: all tests passed\n");
    return g_failures == 0 ? 0 : 1;
}
