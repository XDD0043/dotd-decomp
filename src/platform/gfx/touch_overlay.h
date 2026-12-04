// touch_overlay.h - In-game OpenGL ES touch controls overlay (Android).
// Renders baked PlayStation button & virtual stick sprites directly on FBO 0 right before SwapWindow(),
// running at native display refresh (120 fps) with zero Android View invalidations / RenderThread overhead.
#pragma once

#include <cstdint>

namespace dotd::gfx::touch_overlay {

struct ButtonDesc {
    float x0, y0, x1, y1;              // normalized [0..1] top-down screen rect
    float idleU0, idleV0, idleU1, idleV1;
    float pressU0, pressV0, pressU1, pressV1;
    uint8_t word;                      // 1 = digital1, 2 = digital2
    uint16_t bit;
};

struct StickAtlas {
    float ringIdleUv[4];
    float ringActiveUv[4];
    float knobIdleUv[4];
    float knobActiveUv[4];
    float leftHintX, leftHintY;
    float leftRingRx, leftRingRy;
    float leftKnobRx, leftKnobRy;
    float rightRingRx, rightRingRy;
    float rightKnobRx, rightKnobRy;
};

// Called from Android UI thread via JNI when DotdTouchView bakes its sprite atlas on layout/resize.
void UploadAtlas(int atlasW, int atlasH, const uint8_t* rgba, int buttonCount, const ButtonDesc* buttons,
                 const StickAtlas& stick);

// Called from Android UI thread via JNI on every touch event (240 Hz, lock-light, zero allocations).
void SetState(uint16_t d1, uint16_t d2, bool leftActive, float leftBx, float leftBy, float leftKx, float leftKy,
              bool rightActive, float rightBx, float rightBy, float rightKx, float rightKy);

// Called from Android UI thread via JNI when touch pad visibility toggles (Auto/On/Off or gamepad connect).
void SetVisible(bool visible);

// Called on the GL thread inside EndFrame() right before SwapWindow() with FBO 0 bound.
void Draw(int viewportW, int viewportH);

// Called on the GL thread inside gfx::Shutdown().
void Shutdown();

}  // namespace dotd::gfx::touch_overlay
