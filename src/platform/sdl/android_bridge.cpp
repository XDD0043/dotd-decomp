// android_bridge.cpp - JNI exports called by DotdActivity for touch pad input and live 3-bar menu settings.
#include "platform/sdl/android_bridge.h"

#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <jni.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "platform/android/pack_cache.h"
#include "platform/cell/sysutil.h"
#include "platform/config.h"
#include "platform/frame_loop.h"
#include "platform/gfx/device.h"
#include "platform/gfx/touch_overlay.h"
#include "platform/log.h"
#include "platform/sdl/app.h"

namespace dotd::platform::android_bridge {
namespace {

std::mutex g_pendingMutex;
bool g_hasRes = false;
int g_resW = 0;
int g_resH = 0;

bool g_hasFps = false;
int g_fps = 0;

bool g_hasAa = false;
int g_msaa = 0;
bool g_fxaa = false;

bool g_hasShowFps = false;
bool g_showFps = true;

bool g_hasVsync = false;
bool g_vsync = true;

// Cached JNI handles for DotdPackHttp so background C++ worker threads can invoke app classes safely.
jclass g_packHttpClass = nullptr;
jmethodID g_packFetchBytesMid = nullptr;
jmethodID g_packStreamUrlMid = nullptr;

bool AndroidPackHttpFetch(const std::string& url, std::vector<uint8_t>* out, int* httpStatus) {
    if (httpStatus) *httpStatus = 0;
    if (!g_packHttpClass || !g_packFetchBytesMid) return false;
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env) return false;
    jstring jUrl = env->NewStringUTF(url.c_str());
    jintArray jStatusArr = env->NewIntArray(1);
    jbyteArray jData = static_cast<jbyteArray>(
        env->CallStaticObjectMethod(g_packHttpClass, g_packFetchBytesMid, jUrl, jStatusArr));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        jData = nullptr;
    }
    jint st = 0;
    if (jStatusArr) {
        env->GetIntArrayRegion(jStatusArr, 0, 1, &st);
        env->DeleteLocalRef(jStatusArr);
    }
    if (jUrl) env->DeleteLocalRef(jUrl);
    if (httpStatus) *httpStatus = static_cast<int>(st);
    if (!jData) return false;
    const jsize len = env->GetArrayLength(jData);
    out->resize(static_cast<size_t>(len));
    if (len > 0) env->GetByteArrayRegion(jData, 0, len, reinterpret_cast<jbyte*>(out->data()));
    env->DeleteLocalRef(jData);
    return true;
}

bool AndroidPackHttpStream(const std::string& url, intptr_t ctxPtr, int* httpStatus) {
    if (httpStatus) *httpStatus = 0;
    if (!g_packHttpClass || !g_packStreamUrlMid) return false;
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env) return false;
    jstring jUrl = env->NewStringUTF(url.c_str());
    jintArray jStatusArr = env->NewIntArray(1);
    const jboolean ok = env->CallStaticBooleanMethod(
        g_packHttpClass, g_packStreamUrlMid, jUrl, static_cast<jlong>(ctxPtr), jStatusArr);
    bool hadExc = false;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        hadExc = true;
    }
    jint st = 0;
    if (jStatusArr) {
        env->GetIntArrayRegion(jStatusArr, 0, 1, &st);
        env->DeleteLocalRef(jStatusArr);
    }
    if (jUrl) env->DeleteLocalRef(jUrl);
    if (httpStatus) *httpStatus = static_cast<int>(st);
    return !hadExc && (ok != JNI_FALSE);
}

void AndroidPackProgress(const char* phase, const char* detail, uint64_t doneBytes, uint64_t totalBytes,
                         int cachedFiles, int totalFiles, bool downloadingAll) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    if (cls) {
        jmethodID mid = env->GetMethodID(cls, "onNativePackProgress",
                                         "(Ljava/lang/String;Ljava/lang/String;JJIIZ)V");
        if (mid) {
            jstring jPhase = env->NewStringUTF(phase ? phase : "");
            jstring jDetail = env->NewStringUTF(detail ? detail : "");
            env->CallVoidMethod(activity, mid, jPhase, jDetail, static_cast<jlong>(doneBytes),
                                static_cast<jlong>(totalBytes), static_cast<jint>(cachedFiles),
                                static_cast<jint>(totalFiles), downloadingAll ? JNI_TRUE : JNI_FALSE);
            env->DeleteLocalRef(jPhase);
            env->DeleteLocalRef(jDetail);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
    env->DeleteLocalRef(activity);
}

}  // namespace

void ApplyPendingSettings() {
    bool doRes = false, doFps = false, doAa = false, doShowFps = false, doVsync = false;
    int resW = 0, resH = 0, fps = 0, msaa = 0;
    bool fxaa = false, showFps = true, vsync = true;
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        if (g_hasRes) {
            doRes = true;
            resW = g_resW;
            resH = g_resH;
            g_hasRes = false;
        }
        if (g_hasFps) {
            doFps = true;
            fps = g_fps;
            g_hasFps = false;
        }
        if (g_hasAa) {
            doAa = true;
            msaa = g_msaa;
            fxaa = g_fxaa;
            g_hasAa = false;
        }
        if (g_hasShowFps) {
            doShowFps = true;
            showFps = g_showFps;
            g_hasShowFps = false;
        }
        if (g_hasVsync) {
            doVsync = true;
            vsync = g_vsync;
            g_hasVsync = false;
        }
    }
    if (doRes && dotd::gfx::IsReady()) {
        if (dotd::gfx::SetPixelSize(resW, resH)) {
            DOTD_LOG("android: resolution -> %dx%d", resW, resH);
        } else {
            DOTD_LOG("android: SetPixelSize(%d, %d) refused (aspect differs from active %dx%d)", resW, resH,
                     dotd::gfx::InternalWidth(), dotd::gfx::InternalHeight());
        }
    }
    if (doFps) {
        dotd::platform::SetFps(fps);
    }
    if (doVsync) {
        dotd::platform::MutableConfig().vsync = vsync;
        dotd::platform::sdl::SetVsync(vsync);
    }
    if (doAa && dotd::gfx::IsReady()) {
        dotd::gfx::SetAntialiasing(msaa, fxaa);
        DOTD_LOG("android: antialiasing -> %s", dotd::gfx::AntialiasingName());
    }
    if (doShowFps) {
        dotd::platform::MutableConfig().showFps = showFps;
    }
}

void NotifyGamepadCount(int count) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    if (cls) {
        jmethodID mid = env->GetMethodID(cls, "onNativeGamepadCountChanged", "(I)V");
        if (mid) {
            env->CallVoidMethod(activity, mid, static_cast<jint>(count));
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
    env->DeleteLocalRef(activity);
}

void CallVoidStringMethod(const char* methodName, const char* text) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    if (cls) {
        jmethodID mid = env->GetMethodID(cls, methodName, "(Ljava/lang/String;)V");
        if (mid) {
            jstring jStr = env->NewStringUTF(text ? text : "");
            env->CallVoidMethod(activity, mid, jStr);
            env->DeleteLocalRef(jStr);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
    env->DeleteLocalRef(activity);
}

void NotifyCoopStatus(const char* status) { CallVoidStringMethod("onNativeCoopStatus", status); }
void NotifyCoopRoomCode(const char* code) { CallVoidStringMethod("onNativeCoopRoomCode", code); }

void NotifyCoopState(int state, const char* detail) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    if (cls) {
        jmethodID mid = env->GetMethodID(cls, "onNativeCoopState", "(ILjava/lang/String;)V");
        if (mid) {
            jstring jDetail = env->NewStringUTF(detail ? detail : "");
            env->CallVoidMethod(activity, mid, static_cast<jint>(state), jDetail);
            env->DeleteLocalRef(jDetail);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
    env->DeleteLocalRef(activity);
}

void NotifyCoopMetrics(int p1Fps, int p2Fps, int hz, int rttMs) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    if (cls) {
        jmethodID mid = env->GetMethodID(cls, "onNativeCoopMetrics", "(IIII)V");
        if (mid) {
            env->CallVoidMethod(activity, mid, static_cast<jint>(p1Fps), static_cast<jint>(p2Fps),
                                static_cast<jint>(hz), static_cast<jint>(rttMs));
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
    env->DeleteLocalRef(activity);
}

}  // namespace dotd::platform::android_bridge

extern "C" {

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetTouchPad(JNIEnv*, jclass, jint d1, jint d2, jint lx,
                                                                         jint ly, jint rx, jint ry) {
    dotd::platform::sdl::SetTouchPad(static_cast<uint16_t>(d1 & 0xffff), static_cast<uint16_t>(d2 & 0xffff),
                                     static_cast<uint8_t>(lx & 0xff), static_cast<uint8_t>(ly & 0xff),
                                     static_cast<uint8_t>(rx & 0xff), static_cast<uint8_t>(ry & 0xff));
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeUploadTouchAtlas(
    JNIEnv* env, jclass, jint atlasW, jint atlasH, jbyteArray rgbaArr, jint buttonCount, jfloatArray btnFloatsArr,
    jintArray btnIntsArr, jfloatArray stickDataArr) {
    if (!rgbaArr || !stickDataArr || atlasW <= 0 || atlasH <= 0) return;
    const jsize rgbaLen = env->GetArrayLength(rgbaArr);
    const jsize needBytes = atlasW * atlasH * 4;
    if (rgbaLen < needBytes) return;
    if (env->GetArrayLength(stickDataArr) < 26) return;

    jbyte* rgbaPtr = env->GetByteArrayElements(rgbaArr, nullptr);
    jfloat* stickPtr = env->GetFloatArrayElements(stickDataArr, nullptr);

    dotd::gfx::touch_overlay::StickAtlas stick{};
    for (int i = 0; i < 4; ++i) {
        stick.ringIdleUv[i] = stickPtr[i];
        stick.ringActiveUv[i] = stickPtr[4 + i];
        stick.knobIdleUv[i] = stickPtr[8 + i];
        stick.knobActiveUv[i] = stickPtr[12 + i];
    }
    stick.leftHintX = stickPtr[16];
    stick.leftHintY = stickPtr[17];
    stick.leftRingRx = stickPtr[18];
    stick.leftRingRy = stickPtr[19];
    stick.leftKnobRx = stickPtr[20];
    stick.leftKnobRy = stickPtr[21];
    stick.rightRingRx = stickPtr[22];
    stick.rightRingRy = stickPtr[23];
    stick.rightKnobRx = stickPtr[24];
    stick.rightKnobRy = stickPtr[25];

    std::vector<dotd::gfx::touch_overlay::ButtonDesc> buttons;
    if (buttonCount > 0 && btnFloatsArr && btnIntsArr &&
        env->GetArrayLength(btnFloatsArr) >= buttonCount * 12 &&
        env->GetArrayLength(btnIntsArr) >= buttonCount * 2) {
        jfloat* fPtr = env->GetFloatArrayElements(btnFloatsArr, nullptr);
        jint* iPtr = env->GetIntArrayElements(btnIntsArr, nullptr);
        buttons.resize(static_cast<size_t>(buttonCount));
        for (int i = 0; i < buttonCount; ++i) {
            auto& b = buttons[static_cast<size_t>(i)];
            const jfloat* f = fPtr + i * 12;
            b.x0 = f[0]; b.y0 = f[1]; b.x1 = f[2]; b.y1 = f[3];
            b.idleU0 = f[4]; b.idleV0 = f[5]; b.idleU1 = f[6]; b.idleV1 = f[7];
            b.pressU0 = f[8]; b.pressV0 = f[9]; b.pressU1 = f[10]; b.pressV1 = f[11];
            b.word = static_cast<uint8_t>(iPtr[i * 2 + 0]);
            b.bit = static_cast<uint16_t>(iPtr[i * 2 + 1]);
        }
        env->ReleaseFloatArrayElements(btnFloatsArr, fPtr, JNI_ABORT);
        env->ReleaseIntArrayElements(btnIntsArr, iPtr, JNI_ABORT);
    }

    dotd::gfx::touch_overlay::UploadAtlas(static_cast<int>(atlasW), static_cast<int>(atlasH),
                                          reinterpret_cast<const uint8_t*>(rgbaPtr),
                                          static_cast<int>(buttons.size()),
                                          buttons.empty() ? nullptr : buttons.data(), stick);

    env->ReleaseByteArrayElements(rgbaArr, rgbaPtr, JNI_ABORT);
    env->ReleaseFloatArrayElements(stickDataArr, stickPtr, JNI_ABORT);
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetTouchVisual(
    JNIEnv*, jclass, jint d1, jint d2, jboolean leftActive, jfloat leftBx, jfloat leftBy, jfloat leftKx, jfloat leftKy,
    jboolean rightActive, jfloat rightBx, jfloat rightBy, jfloat rightKx, jfloat rightKy) {
    dotd::gfx::touch_overlay::SetState(
        static_cast<uint16_t>(d1 & 0xffff), static_cast<uint16_t>(d2 & 0xffff),
        leftActive != JNI_FALSE, leftBx, leftBy, leftKx, leftKy,
        rightActive != JNI_FALSE, rightBx, rightBy, rightKx, rightKy);
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetTouchVisible(JNIEnv*, jclass, jboolean visible) {
    dotd::gfx::touch_overlay::SetVisible(visible != JNI_FALSE);
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetResolution(JNIEnv*, jclass, jint w, jint h) {
    std::lock_guard<std::mutex> lock(dotd::platform::android_bridge::g_pendingMutex);
    dotd::platform::android_bridge::g_resW = static_cast<int>(w);
    dotd::platform::android_bridge::g_resH = static_cast<int>(h);
    dotd::platform::android_bridge::g_hasRes = true;
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetFps(JNIEnv*, jclass, jint fps) {
    std::lock_guard<std::mutex> lock(dotd::platform::android_bridge::g_pendingMutex);
    dotd::platform::android_bridge::g_fps = static_cast<int>(fps);
    dotd::platform::android_bridge::g_hasFps = true;
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetAntialiasing(JNIEnv*, jclass, jint msaa,
                                                                             jboolean fxaa) {
    std::lock_guard<std::mutex> lock(dotd::platform::android_bridge::g_pendingMutex);
    dotd::platform::android_bridge::g_msaa = static_cast<int>(msaa);
    dotd::platform::android_bridge::g_fxaa = (fxaa != JNI_FALSE);
    dotd::platform::android_bridge::g_hasAa = true;
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetShowFps(JNIEnv*, jclass, jboolean show) {
    std::lock_guard<std::mutex> lock(dotd::platform::android_bridge::g_pendingMutex);
    dotd::platform::android_bridge::g_showFps = (show != JNI_FALSE);
    dotd::platform::android_bridge::g_hasShowFps = true;
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeSetVsync(JNIEnv*, jclass, jboolean vsync) {
    std::lock_guard<std::mutex> lock(dotd::platform::android_bridge::g_pendingMutex);
    dotd::platform::android_bridge::g_vsync = (vsync != JNI_FALSE);
    dotd::platform::android_bridge::g_hasVsync = true;
}

JNIEXPORT jint JNICALL Java_com_dotd_game_DotdActivity_nativeGetPhysicalGamepadCount(JNIEnv*, jclass) {
    return static_cast<jint>(dotd::platform::sdl::PhysicalGamepadCount());
}

JNIEXPORT jint JNICALL Java_com_dotd_game_DotdActivity_nativeGetMaxMsaaSamples(JNIEnv*, jclass) {
    return static_cast<jint>(dotd::gfx::MaxMsaaSamples());
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeCancelCoop(JNIEnv*, jclass) {
    dotd::platform::PostSysutilEvent(CELL_SYSUTIL_REQUEST_EXITGAME, 0);
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativeInitPackBridge(JNIEnv* env, jclass, jstring jBaseUrl) {
    using namespace dotd::platform::android_bridge;
    if (g_packHttpClass == nullptr) {
        jclass local = env->FindClass("com/dotd/game/DotdPackHttp");
        if (local) {
            g_packHttpClass = static_cast<jclass>(env->NewGlobalRef(local));
            g_packFetchBytesMid = env->GetStaticMethodID(g_packHttpClass, "fetchBytes", "(Ljava/lang/String;[I)[B");
            g_packStreamUrlMid = env->GetStaticMethodID(g_packHttpClass, "streamToNative", "(Ljava/lang/String;J[I)Z");
            env->DeleteLocalRef(local);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (jBaseUrl) {
        const char* s = env->GetStringUTFChars(jBaseUrl, nullptr);
        if (s && *s) dotd::platform::pack_cache::SetBaseUrl(s);
        if (s) env->ReleaseStringUTFChars(jBaseUrl, s);
    }
    dotd::platform::pack_cache::SetTransportHooks(AndroidPackHttpFetch, AndroidPackHttpStream, AndroidPackProgress);
}

JNIEXPORT jboolean JNICALL Java_com_dotd_game_DotdPackHttp_nativeOnChunk(JNIEnv* env, jclass, jlong ctxPtr,
                                                                         jbyteArray buf, jint len) {
    if (!buf || len <= 0) return JNI_TRUE;
    jbyte* ptr = env->GetByteArrayElements(buf, nullptr);
    if (!ptr) return JNI_FALSE;
    const bool keepGoing = dotd::platform::pack_cache::OnHttpChunk(
        static_cast<intptr_t>(ctxPtr), reinterpret_cast<const uint8_t*>(ptr), static_cast<size_t>(len));
    env->ReleaseByteArrayElements(buf, ptr, JNI_ABORT);
    return keepGoing ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativePackStartDownloadAll(JNIEnv*, jclass) {
    dotd::platform::pack_cache::StartDownloadAll();
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativePackPauseDownloadAll(JNIEnv*, jclass) {
    dotd::platform::pack_cache::PauseDownloadAll();
}

JNIEXPORT jboolean JNICALL Java_com_dotd_game_DotdActivity_nativePackClearCache(JNIEnv*, jclass) {
    return dotd::platform::pack_cache::ClearCache() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_dotd_game_DotdActivity_nativePackSetBaseUrl(JNIEnv* env, jclass, jstring jUrl) {
    if (!jUrl) return;
    const char* s = env->GetStringUTFChars(jUrl, nullptr);
    if (s && *s) dotd::platform::pack_cache::SetBaseUrl(s);
    if (s) env->ReleaseStringUTFChars(jUrl, s);
}

JNIEXPORT jstring JNICALL Java_com_dotd_game_DotdActivity_nativePackGetStats(JNIEnv* env, jclass) {
    const auto st = dotd::platform::pack_cache::GetStats();
    char buf[512];
    std::snprintf(buf, sizeof buf, "%d|%d|%d|%d|%d|%d|%llu|%llu|%s",
                  st.active ? 1 : 0, st.offlineMode ? 1 : 0, st.downloadingAll ? 1 : 0, st.busy ? 1 : 0,
                  st.cachedFiles, st.totalFiles,
                  static_cast<unsigned long long>(st.cachedBytes),
                  static_cast<unsigned long long>(st.totalBytes),
                  st.activePath.c_str());
    return env->NewStringUTF(buf);
}

}  // extern "C"
#endif
