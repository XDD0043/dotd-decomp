// webrtc_transport.cpp - see webrtc_transport.h.
#include "platform/net/webrtc_transport.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "platform/log.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#elif defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

#if !defined(__EMSCRIPTEN__) && defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC
#include <rtc/rtc.hpp>
namespace {
void EnsureRtcLogger() {
    static bool s_inited = false;
    if (s_inited) return;
    s_inited = true;
    rtc::InitLogger(rtc::LogLevel::Error, [](rtc::LogLevel level, std::string msg) {
        const char* tag = (level == rtc::LogLevel::Fatal) ? "FATAL" : "ERROR";
        DOTD_LOG("coop/webrtc/rtc[%s]: %s", tag, msg.c_str());
    });
}
}  // namespace
#endif

namespace dotd::platform::net {
namespace {

using Clock = std::chrono::steady_clock;

// Synthetic stable endpoint returned by Recv() so coop_session.cpp can treat UDP and WebRTC uniformly.
constexpr Endpoint kWebRtcPeerEndpoint = {0x7f000001u, 1u};

#if !defined(__EMSCRIPTEN__) && !(defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC)
#ifdef _WIN32
constexpr char kWebRtcUnavailable[] = "coop/webrtc: Room Code requires a WebRTC-enabled build. "
                                      "Install Git for Windows, then click Build in the launcher (see thirdparty/README.md).";
#else
constexpr char kWebRtcUnavailable[] = "coop/webrtc: Room Code requires libdatachannel and Mbed TLS at build time "
                                      "(see thirdparty/README.md).";
#endif
#endif

std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 32);
    for (unsigned char c : in) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\r': out += "\\r"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c >= 0x20) out.push_back(static_cast<char>(c));
            break;
        }
    }
    return out;
}

// Minimal JSON string field extractor (sufficient for signaling worker's flat JSON replies).
bool JsonGetString(const std::string& json, const std::string& key, std::string* out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string val;
    while (pos < json.size()) {
        const char ch = json[pos++];
        if (ch == '"') {
            *out = std::move(val);
            return true;
        }
        if (ch == '\\' && pos < json.size()) {
            const char esc = json[pos++];
            switch (esc) {
            case '"': val.push_back('"'); break;
            case '\\': val.push_back('\\'); break;
            case '/': val.push_back('/'); break;
            case 'r': val.push_back('\r'); break;
            case 'n': val.push_back('\n'); break;
            case 't': val.push_back('\t'); break;
            default: val.push_back(esc); break;
            }
        } else {
            val.push_back(ch);
        }
    }
    return false;
}

bool JsonGetBool(const std::string& json, const std::string& key, bool* out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (json.compare(pos, 4, "true") == 0) {
        *out = true;
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        *out = false;
        return true;
    }
    return false;
}

std::string TrimTrailingSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

#if !defined(__EMSCRIPTEN__) && defined(_WIN32)
struct ParsedUrl {
    bool https = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring path;
};

bool ParseHttpUrl(const std::string& url, ParsedUrl* out) {
    std::string rest = url;
    if (rest.rfind("https://", 0) == 0) {
        out->https = true;
        out->port = 443;
        rest = rest.substr(8);
    } else if (rest.rfind("http://", 0) == 0) {
        out->https = false;
        out->port = 80;
        rest = rest.substr(7);
    } else {
        return false;
    }
    const size_t slash = rest.find('/');
    std::string hostPort = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    std::string pathStr = (slash == std::string::npos) ? "/" : rest.substr(slash);
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos) {
        const int p = std::atoi(hostPort.substr(colon + 1).c_str());
        if (p <= 0 || p > 65535) return false;
        out->port = static_cast<INTERNET_PORT>(p);
        hostPort = hostPort.substr(0, colon);
    }
    if (hostPort.empty()) return false;
    out->host.assign(hostPort.begin(), hostPort.end());
    out->path.assign(pathStr.begin(), pathStr.end());
    return true;
}

bool HttpJsonRequest(const std::string& method, const std::string& fullUrl, const std::string& reqBody,
                     int* outStatus, std::string* outBody) {
    *outStatus = 0;
    outBody->clear();
    ParsedUrl u;
    if (!ParseHttpUrl(fullUrl, &u)) return false;

    HINTERNET hSession = WinHttpOpen(L"DotD-Coop/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 5000);

    HINTERNET hConnect = WinHttpConnect(hSession, u.host.c_str(), u.port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }
    std::wstring wMethod(method.begin(), method.end());
    const DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, wMethod.c_str(), u.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    const wchar_t* hdrs = L"Content-Type: application/json\r\n";
    BOOL ok = WinHttpSendRequest(hReq, reqBody.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrs,
                                 reqBody.empty() ? 0 : static_cast<DWORD>(-1),
                                 reqBody.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(reqBody.data()),
                                 static_cast<DWORD>(reqBody.size()), static_cast<DWORD>(reqBody.size()), 0);
    if (ok) ok = WinHttpReceiveResponse(hReq, nullptr);
    if (ok) {
        DWORD status = 0;
        DWORD statusLen = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &statusLen, WINHTTP_NO_HEADER_INDEX);
        *outStatus = static_cast<int>(status);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            std::string chunk(avail, '\0');
            DWORD read = 0;
            if (!WinHttpReadData(hReq, chunk.data(), avail, &read) || read == 0) break;
            chunk.resize(read);
            outBody->append(chunk);
            if (outBody->size() > 65536) break;
        }
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok != FALSE;
}
#elif defined(__ANDROID__)
// Android HTTPS signaling helper: calls DotdActivity.httpJsonRequest(method, url, body) over JNI so we automatically
// inherit Android's system CA bundle, TLS 1.3, and network routing without extra C++ HTTP libraries.
bool HttpJsonRequest(const std::string& method, const std::string& fullUrl, const std::string& reqBody,
                     int* outStatus, std::string* outBody) {
    *outStatus = 0;
    outBody->clear();
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return false;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) {
        env->DeleteLocalRef(activity);
        return false;
    }
    jmethodID mid = env->GetStaticMethodID(cls, "httpJsonRequest",
                                           "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (!mid) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        env->DeleteLocalRef(activity);
        return false;
    }
    jstring jMethod = env->NewStringUTF(method.c_str());
    jstring jUrl = env->NewStringUTF(fullUrl.c_str());
    jstring jBody = env->NewStringUTF(reqBody.c_str());
    jstring jRes = static_cast<jstring>(env->CallStaticObjectMethod(cls, mid, jMethod, jUrl, jBody));
    bool ok = false;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    } else if (jRes) {
        const char* utf = env->GetStringUTFChars(jRes, nullptr);
        if (utf) {
            const std::string raw(utf);
            env->ReleaseStringUTFChars(jRes, utf);
            const size_t nl = raw.find('\n');
            if (nl != std::string::npos) {
                *outStatus = std::atoi(raw.substr(0, nl).c_str());
                *outBody = raw.substr(nl + 1);
                ok = (*outStatus > 0);
            }
        }
        env->DeleteLocalRef(jRes);
    }
    env->DeleteLocalRef(jMethod);
    env->DeleteLocalRef(jUrl);
    env->DeleteLocalRef(jBody);
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return ok;
}
#endif

#ifdef __EMSCRIPTEN__
EM_JS(int, DotdWebRtc_IsOpen, (), {
    return (window.__dotdWebRtc && window.__dotdWebRtc.isOpen && window.__dotdWebRtc.isOpen()) ? 1 : 0;
});
EM_JS(int, DotdWebRtc_Send, (const uint8_t* ptr, int len), {
    if (!window.__dotdWebRtc || !window.__dotdWebRtc.send) return 0;
    const copy = new Uint8Array(HEAPU8.buffer, ptr, len).slice();
    return window.__dotdWebRtc.send(copy) ? 1 : 0;
});
EM_JS(int, DotdWebRtc_Recv, (uint8_t* ptr, int cap), {
    if (!window.__dotdWebRtc || !window.__dotdWebRtc.recv) return 0;
    const pkt = window.__dotdWebRtc.recv();
    if (!pkt) return 0;
    const n = Math.min(pkt.byteLength, cap);
    HEAPU8.set(pkt.subarray(0, n), ptr);
    return n;
});
EM_JS(void, DotdWebRtc_Close, (), {
    if (window.__dotdWebRtc && window.__dotdWebRtc.close) window.__dotdWebRtc.close();
});
#endif

}  // namespace

struct WebRtcTransport::Impl {
    std::string roomCode;
    std::atomic<bool> open{false};
    std::atomic<bool> closed{false};
    std::mutex rxMutex;
    std::deque<std::vector<uint8_t>> rxQueue;
#if !defined(__EMSCRIPTEN__) && defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::DataChannel> dc;
    std::atomic<bool> gatheringDone{false};
    std::atomic<bool> iceFailed{false};
    std::mutex sdpMutex;
    std::string localSdp;
#endif
};

WebRtcTransport::WebRtcTransport() : m_impl(std::make_unique<Impl>()) {}
WebRtcTransport::~WebRtcTransport() { Close(); }

bool WebRtcTransport::IsSupported() {
#if defined(__EMSCRIPTEN__) || (defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC)
    return true;
#else
    return false;
#endif
}

bool WebRtcTransport::ConnectHost(const std::string& signalUrl, const std::string& requestedCode, int timeoutSec,
                                  std::string* outRoomCode, RoomReadyFn onRoomReady, PumpFn pumpFn, AbortFn abortFn) {
#ifdef __EMSCRIPTEN__
    (void)signalUrl;
    (void)timeoutSec;
    (void)pumpFn;
    (void)abortFn;
    m_impl->roomCode = requestedCode.empty() ? "WEB" : requestedCode;
    if (outRoomCode) *outRoomCode = m_impl->roomCode;
    if (onRoomReady) onRoomReady(m_impl->roomCode);
    const bool ready = DotdWebRtc_IsOpen() != 0;
    m_impl->open.store(ready, std::memory_order_release);
    if (!ready) DOTD_LOG("coop/webrtc: browser DataChannel is not open (host via the page's Co-op panel first)");
    return ready;
#elif (defined(_WIN32) || defined(__ANDROID__)) && defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC
    const std::string base = TrimTrailingSlash(signalUrl);
    if (base.empty()) {
        DOTD_LOG("coop/webrtc: ERROR: no signaling URL configured (--coop-signal or coop_signal_url in dotd.ini)");
        return false;
    }

    auto buildAndConnect = [&](const std::vector<std::string>& extraIceServers, std::string* outHostToken,
                               std::string* outCode) -> bool {
        Close();
        m_impl->open.store(false);
        m_impl->closed.store(false);
        m_impl->gatheringDone.store(false);
        m_impl->iceFailed.store(false);

        EnsureRtcLogger();
        rtc::Configuration cfg;
        cfg.iceServers.emplace_back("stun:stun.cloudflare.com:3478");
        cfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
        for (const std::string& s : extraIceServers) cfg.iceServers.emplace_back(s);

        auto pc = std::make_shared<rtc::PeerConnection>(cfg);
        m_impl->pc = pc;
        Impl* implPtr = m_impl.get();

        pc->onGatheringStateChange([implPtr, pc](rtc::PeerConnection::GatheringState st) {
            if (st == rtc::PeerConnection::GatheringState::Complete) {
                if (auto desc = pc->localDescription()) {
                    std::lock_guard<std::mutex> lk(implPtr->sdpMutex);
                    implPtr->localSdp = desc->generateSdp();
                }
                implPtr->gatheringDone.store(true, std::memory_order_release);
            }
        });
        pc->onStateChange([implPtr](rtc::PeerConnection::State st) {
            if (st == rtc::PeerConnection::State::Failed || st == rtc::PeerConnection::State::Closed) {
                implPtr->iceFailed.store(true, std::memory_order_release);
                if (st == rtc::PeerConnection::State::Closed) implPtr->closed.store(true, std::memory_order_release);
            }
        });

        rtc::DataChannelInit dcInit;
        dcInit.reliability.unordered = true;
        dcInit.reliability.maxRetransmits = 0;
        auto dc = pc->createDataChannel("dotd-d2p1", dcInit);
        m_impl->dc = dc;
        dc->onOpen([implPtr]() { implPtr->open.store(true, std::memory_order_release); });
        dc->onClosed([implPtr]() {
            implPtr->open.store(false, std::memory_order_release);
            implPtr->closed.store(true, std::memory_order_release);
        });
        std::weak_ptr<rtc::DataChannel> weakDc = dc;
        dc->onMessage([implPtr, weakDc](rtc::message_variant msg) {
            if (auto* bin = std::get_if<rtc::binary>(&msg)) {
                const size_t n = bin->size();
                if (n == 5 && std::to_integer<uint8_t>((*bin)[0]) == 0x50 &&
                    std::to_integer<uint8_t>((*bin)[2]) == 0x4E && std::to_integer<uint8_t>((*bin)[3]) == 0x47) {
                    const uint8_t kind = std::to_integer<uint8_t>((*bin)[1]);
                    if (kind == 0x49) {  // Browser RTT probe PING -> echo PONG
                        if (auto ch = weakDc.lock(); ch && ch->isOpen()) {
                            const std::byte pong[5] = {std::byte{0x50}, std::byte{0x4F}, std::byte{0x4E},
                                                       std::byte{0x47}, (*bin)[4]};
                            try { ch->send(pong, 5); } catch (...) {}
                        }
                        return;
                    }
                    if (kind == 0x4F) return;  // PONG
                }
                if (n == 6 && std::to_integer<uint8_t>((*bin)[0]) == 0x53 &&
                    std::to_integer<uint8_t>((*bin)[1]) == 0x54 && std::to_integer<uint8_t>((*bin)[2]) == 0x41 &&
                    std::to_integer<uint8_t>((*bin)[3]) == 0x54) {
                    return;  // Browser peer status sideband ("STAT")
                }
                std::vector<uint8_t> pkt(n);
                for (size_t i = 0; i < n; ++i) pkt[i] = std::to_integer<uint8_t>((*bin)[i]);
                std::lock_guard<std::mutex> lk(implPtr->rxMutex);
                if (implPtr->rxQueue.size() < 2048) implPtr->rxQueue.push_back(std::move(pkt));
            }
        });

        // Wait up to 4 s for ICE candidate gathering (STUN).
        const auto gatherDeadline = Clock::now() + std::chrono::seconds(4);
        while (!m_impl->gatheringDone.load(std::memory_order_acquire) && Clock::now() < gatherDeadline) {
            if (pumpFn) pumpFn();
            if (abortFn && abortFn()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::string offerSdp;
        {
            std::lock_guard<std::mutex> lk(m_impl->sdpMutex);
            offerSdp = m_impl->localSdp;
        }
        if (offerSdp.empty()) {
            if (auto desc = pc->localDescription()) offerSdp = desc->generateSdp();
        }
        if (offerSdp.empty()) {
            DOTD_LOG("coop/webrtc: ERROR: failed to generate local SDP offer");
            return false;
        }

        // POST /room to create Room Code on signaling server.
        std::string postBody = "{\"offer\":\"" + JsonEscape(offerSdp) + "\"";
        if (!requestedCode.empty()) postBody += ",\"code\":\"" + JsonEscape(requestedCode) + "\"";
        postBody += "}";
        int httpStatus = 0;
        std::string resp;
        if (!HttpJsonRequest("POST", base + "/room", postBody, &httpStatus, &resp) || httpStatus != 200) {
            DOTD_LOG("coop/webrtc: ERROR: POST %s/room failed (HTTP %d: %s)", base.c_str(), httpStatus, resp.c_str());
            return false;
        }
        std::string code, hostToken;
        if (!JsonGetString(resp, "code", &code) || !JsonGetString(resp, "hostToken", &hostToken)) {
            DOTD_LOG("coop/webrtc: ERROR: invalid signaling response: %s", resp.c_str());
            return false;
        }
        m_impl->roomCode = code;
        if (outCode) *outCode = code;
        if (outHostToken) *outHostToken = hostToken;
        if (outRoomCode) *outRoomCode = code;
        DOTD_LOG("coop: ROOM CODE: %s (share with Partner! Waiting for Guest via WebRTC...)", code.c_str());
        if (onRoomReady) onRoomReady(code);

        // Poll GET /room/<code>/answer?token=<hostToken> until Guest joins.
        const auto deadline = Clock::now() + std::chrono::seconds(std::max(10, timeoutSec));
        std::string answerSdp;
        auto lastPoll = Clock::now() - std::chrono::seconds(1);
        while (Clock::now() < deadline) {
            if (pumpFn) pumpFn();
            if (abortFn && abortFn()) return false;
            if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - lastPoll).count() >= 350) {
                lastPoll = Clock::now();
                int st = 0;
                std::string ansResp;
                const std::string url = base + "/room/" + code + "/answer?token=" + hostToken;
                if (HttpJsonRequest("GET", url, "", &st, &ansResp) && st == 200) {
                    bool ready = false;
                    if (JsonGetBool(ansResp, "ready", &ready) && ready && JsonGetString(ansResp, "answer", &answerSdp)) {
                        break;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        if (answerSdp.empty()) {
            DOTD_LOG("coop/webrtc: timed out waiting for Guest to join room %s", code.c_str());
            return false;
        }

        DOTD_LOG("coop/webrtc: Guest joined room %s! Punching P2P UDP tunnel...", code.c_str());
        pc->setRemoteDescription(rtc::Description(answerSdp, rtc::Description::Type::Answer));

        // Wait up to 15 s for DataChannel to open.
        const auto openDeadline = Clock::now() + std::chrono::seconds(15);
        while (!m_impl->open.load(std::memory_order_acquire) && !m_impl->iceFailed.load(std::memory_order_acquire) &&
               Clock::now() < openDeadline) {
            if (pumpFn) pumpFn();
            if (abortFn && abortFn()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!m_impl->open.load(std::memory_order_acquire)) {
            DOTD_LOG("coop/webrtc: P2P DataChannel failed to open (strict NAT or firewall)");
            return false;
        }
        DOTD_LOG("coop/webrtc: P2P DataChannel OPEN for room %s!", code.c_str());
        return true;
    };

    std::string hostToken, code;
    return buildAndConnect({}, &hostToken, &code);
#else
    (void)signalUrl;
    (void)requestedCode;
    (void)timeoutSec;
    (void)outRoomCode;
    (void)onRoomReady;
    (void)pumpFn;
    (void)abortFn;
    DOTD_LOG("%s", kWebRtcUnavailable);
    return false;
#endif
}

bool WebRtcTransport::ConnectGuest(const std::string& signalUrl, const std::string& roomCode, int timeoutSec,
                                   PumpFn pumpFn, AbortFn abortFn) {
#ifdef __EMSCRIPTEN__
    (void)signalUrl;
    (void)timeoutSec;
    (void)pumpFn;
    (void)abortFn;
    m_impl->roomCode = roomCode.empty() ? "WEB" : roomCode;
    const bool ready = DotdWebRtc_IsOpen() != 0;
    m_impl->open.store(ready, std::memory_order_release);
    if (!ready) DOTD_LOG("coop/webrtc: browser DataChannel is not open (join via the page's Co-op panel first)");
    return ready;
#elif (defined(_WIN32) || defined(__ANDROID__)) && defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC
    const std::string base = TrimTrailingSlash(signalUrl);
    if (base.empty() || roomCode.empty()) {
        DOTD_LOG("coop/webrtc: ERROR: signaling URL and Room Code are required to join");
        return false;
    }
    std::string code = roomCode;
    for (char& ch : code) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    m_impl->roomCode = code;

    // Fetch Host's SDP offer (retry up to timeoutSec in case Host is still starting).
    const auto deadline = Clock::now() + std::chrono::seconds(std::max(10, timeoutSec));
    std::string offerSdp;
    auto lastPoll = Clock::now() - std::chrono::seconds(1);
    DOTD_LOG("coop/webrtc: looking up room %s on %s...", code.c_str(), base.c_str());
    while (Clock::now() < deadline) {
        if (pumpFn) pumpFn();
        if (abortFn && abortFn()) return false;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - lastPoll).count() >= 500) {
            lastPoll = Clock::now();
            int st = 0;
            std::string resp;
            if (HttpJsonRequest("GET", base + "/room/" + code, "", &st, &resp)) {
                if (st == 200 && JsonGetString(resp, "offer", &offerSdp)) break;
                if (st == 409) {
                    DOTD_LOG("coop/webrtc: ERROR: room %s is already full", code.c_str());
                    return false;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (offerSdp.empty()) {
        DOTD_LOG("coop/webrtc: ERROR: room %s not found or timed out", code.c_str());
        return false;
    }

    EnsureRtcLogger();
    rtc::Configuration cfg;
    cfg.iceServers.emplace_back("stun:stun.cloudflare.com:3478");
    cfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
    auto pc = std::make_shared<rtc::PeerConnection>(cfg);
    m_impl->pc = pc;
    Impl* implPtr = m_impl.get();

    pc->onGatheringStateChange([implPtr, pc](rtc::PeerConnection::GatheringState st) {
        if (st == rtc::PeerConnection::GatheringState::Complete) {
            if (auto desc = pc->localDescription()) {
                std::lock_guard<std::mutex> lk(implPtr->sdpMutex);
                implPtr->localSdp = desc->generateSdp();
            }
            implPtr->gatheringDone.store(true, std::memory_order_release);
        }
    });
    pc->onStateChange([implPtr](rtc::PeerConnection::State st) {
        if (st == rtc::PeerConnection::State::Failed || st == rtc::PeerConnection::State::Closed) {
            implPtr->iceFailed.store(true, std::memory_order_release);
            if (st == rtc::PeerConnection::State::Closed) implPtr->closed.store(true, std::memory_order_release);
        }
    });
    pc->onDataChannel([implPtr](std::shared_ptr<rtc::DataChannel> dc) {
        implPtr->dc = dc;
        if (dc->isOpen()) implPtr->open.store(true, std::memory_order_release);
        dc->onOpen([implPtr]() { implPtr->open.store(true, std::memory_order_release); });
        dc->onClosed([implPtr]() {
            implPtr->open.store(false, std::memory_order_release);
            implPtr->closed.store(true, std::memory_order_release);
        });
        std::weak_ptr<rtc::DataChannel> weakDc = dc;
        dc->onMessage([implPtr, weakDc](rtc::message_variant msg) {
            if (auto* bin = std::get_if<rtc::binary>(&msg)) {
                const size_t n = bin->size();
                if (n == 5 && std::to_integer<uint8_t>((*bin)[0]) == 0x50 &&
                    std::to_integer<uint8_t>((*bin)[2]) == 0x4E && std::to_integer<uint8_t>((*bin)[3]) == 0x47) {
                    const uint8_t kind = std::to_integer<uint8_t>((*bin)[1]);
                    if (kind == 0x49) {  // Browser RTT probe PING -> echo PONG
                        if (auto ch = weakDc.lock(); ch && ch->isOpen()) {
                            const std::byte pong[5] = {std::byte{0x50}, std::byte{0x4F}, std::byte{0x4E},
                                                       std::byte{0x47}, (*bin)[4]};
                            try { ch->send(pong, 5); } catch (...) {}
                        }
                        return;
                    }
                    if (kind == 0x4F) return;  // PONG
                }
                if (n == 6 && std::to_integer<uint8_t>((*bin)[0]) == 0x53 &&
                    std::to_integer<uint8_t>((*bin)[1]) == 0x54 && std::to_integer<uint8_t>((*bin)[2]) == 0x41 &&
                    std::to_integer<uint8_t>((*bin)[3]) == 0x54) {
                    return;  // Browser peer status sideband ("STAT")
                }
                std::vector<uint8_t> pkt(n);
                for (size_t i = 0; i < n; ++i) pkt[i] = std::to_integer<uint8_t>((*bin)[i]);
                std::lock_guard<std::mutex> lk(implPtr->rxMutex);
                if (implPtr->rxQueue.size() < 2048) implPtr->rxQueue.push_back(std::move(pkt));
            }
        });
    });

    pc->setRemoteDescription(rtc::Description(offerSdp, rtc::Description::Type::Offer));

    const auto gatherDeadline = Clock::now() + std::chrono::seconds(4);
    while (!m_impl->gatheringDone.load(std::memory_order_acquire) && Clock::now() < gatherDeadline) {
        if (pumpFn) pumpFn();
        if (abortFn && abortFn()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::string answerSdp;
    {
        std::lock_guard<std::mutex> lk(m_impl->sdpMutex);
        answerSdp = m_impl->localSdp;
    }
    if (answerSdp.empty()) {
        if (auto desc = pc->localDescription()) answerSdp = desc->generateSdp();
    }
    if (answerSdp.empty()) {
        DOTD_LOG("coop/webrtc: ERROR: failed to generate SDP answer");
        return false;
    }

    int st = 0;
    std::string ansResp;
    const std::string ansBody = "{\"answer\":\"" + JsonEscape(answerSdp) + "\"}";
    if (!HttpJsonRequest("POST", base + "/room/" + code + "/answer", ansBody, &st, &ansResp) || st != 200) {
        DOTD_LOG("coop/webrtc: ERROR: POST answer failed (HTTP %d: %s)", st, ansResp.c_str());
        return false;
    }

    DOTD_LOG("coop/webrtc: sent answer for room %s; punching P2P UDP tunnel...", code.c_str());
    const auto openDeadline = Clock::now() + std::chrono::seconds(15);
    while (!m_impl->open.load(std::memory_order_acquire) && !m_impl->iceFailed.load(std::memory_order_acquire) &&
           Clock::now() < openDeadline) {
        if (pumpFn) pumpFn();
        if (abortFn && abortFn()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!m_impl->open.load(std::memory_order_acquire)) {
        DOTD_LOG("coop/webrtc: ERROR: P2P DataChannel failed to open for room %s", code.c_str());
        return false;
    }
    DOTD_LOG("coop/webrtc: P2P DataChannel OPEN for room %s!", code.c_str());
    return true;
#else
    (void)signalUrl;
    (void)roomCode;
    (void)timeoutSec;
    (void)pumpFn;
    (void)abortFn;
    DOTD_LOG("%s", kWebRtcUnavailable);
    return false;
#endif
}

bool WebRtcTransport::Send(const void* data, size_t len) {
    if (!IsOpen() || data == nullptr || len == 0) return false;
#ifdef __EMSCRIPTEN__
    return DotdWebRtc_Send(static_cast<const uint8_t*>(data), static_cast<int>(len)) != 0;
#elif defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC
    auto dc = m_impl->dc;
    if (!dc || !dc->isOpen()) return false;
    const auto* bytes = static_cast<const std::byte*>(data);
    try {
        return dc->send(bytes, len);
    } catch (...) {
        return false;
    }
#else
    return false;
#endif
}

int WebRtcTransport::Recv(void* buf, size_t cap, Endpoint* from) {
    if (from) *from = kWebRtcPeerEndpoint;
#ifdef __EMSCRIPTEN__
    if (!IsOpen()) return -1;
    return DotdWebRtc_Recv(static_cast<uint8_t*>(buf), static_cast<int>(cap));
#else
    std::lock_guard<std::mutex> lk(m_impl->rxMutex);
    if (m_impl->rxQueue.empty()) {
        return m_impl->closed.load(std::memory_order_acquire) ? -1 : 0;
    }
    std::vector<uint8_t> pkt = std::move(m_impl->rxQueue.front());
    m_impl->rxQueue.pop_front();
    const size_t n = std::min(cap, pkt.size());
    std::memcpy(buf, pkt.data(), n);
    return static_cast<int>(n);
#endif
}

bool WebRtcTransport::IsOpen() const {
#ifdef __EMSCRIPTEN__
    return DotdWebRtc_IsOpen() != 0;
#else
    return m_impl->open.load(std::memory_order_acquire) && !m_impl->closed.load(std::memory_order_acquire);
#endif
}

std::string WebRtcTransport::PeerLabel() const { return "WebRTC(" + m_impl->roomCode + ")"; }

void WebRtcTransport::Close() {
    m_impl->open.store(false, std::memory_order_release);
    m_impl->closed.store(true, std::memory_order_release);
#ifdef __EMSCRIPTEN__
    DotdWebRtc_Close();
#elif defined(DOTD_HAVE_WEBRTC) && DOTD_HAVE_WEBRTC
    if (m_impl->dc) {
        try { m_impl->dc->close(); } catch (...) {}
        m_impl->dc.reset();
    }
    if (m_impl->pc) {
        try { m_impl->pc->close(); } catch (...) {}
        m_impl->pc.reset();
    }
#endif
    std::lock_guard<std::mutex> lk(m_impl->rxMutex);
    m_impl->rxQueue.clear();
}

}  // namespace dotd::platform::net
