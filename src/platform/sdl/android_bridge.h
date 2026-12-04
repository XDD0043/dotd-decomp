// android_bridge.h - JNI bridge between DotdActivity (touch controls, 3-bar settings menu, co-op UI) and native SDL/GL.
#pragma once

namespace dotd::platform::android_bridge {

#ifdef __ANDROID__
// Drains queued UI setting changes (resolution, fps cap, vsync, AA, show-fps) on the main/GL thread.
void ApplyPendingSettings();
// Notifies DotdActivity when a physical Bluetooth/USB gamepad is connected or disconnected.
void NotifyGamepadCount(int count);
// Co-op UI callbacks (safe from any thread; DotdActivity posts to UI thread).
void NotifyCoopStatus(const char* status);
void NotifyCoopRoomCode(const char* code);
// state: 0 = off, 1 = waiting/connecting, 2 = live, 3 = failed
void NotifyCoopState(int state, const char* detail);
void NotifyCoopMetrics(int p1Fps, int p2Fps, int hz, int rttMs);
#else
inline void ApplyPendingSettings() {}
inline void NotifyGamepadCount(int) {}
inline void NotifyCoopStatus(const char*) {}
inline void NotifyCoopRoomCode(const char*) {}
inline void NotifyCoopState(int, const char*) {}
inline void NotifyCoopMetrics(int, int, int, int) {}
#endif

}  // namespace dotd::platform::android_bridge
