package com.dotd.game;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * Custom Spyro: Dawn of the Dragon multi-touch overlay:
 *   - 4 large PlayStation face buttons (using btn_*.png images, no words)
 *   - BLOCK (L1), BREATH (R2), SWAP (L2) and FURY (R1) circular medallions
 *   - Clean D-Pad + floating Move stick on the left; floating Camera stick on open right space
 *
 * Rendering architecture:
 *   - setWillNotDraw(true): Android View/HWUI/RenderThread NEVER draws or invalidates this View.
 *   - On layout/resize, all idle/pressed button sprites + stick ring/knob sprites are baked once into a
 *     single premultiplied RGBA8 texture atlas and uploaded to native GLES (platform/gfx/touch_overlay.cpp).
 *   - Every touch event streams pad inputs and normalized stick positions directly to C++ at full touch rate
 *     so the game renders the overlay in 1 batched draw call on FBO 0 at native 120 fps.
 */
public class DotdTouchView extends View {
    public interface Listener {
        void onPadState(int d1, int d2, int lx, int ly, int rx, int ry);
        boolean onUploadAtlas(int atlasW, int atlasH, byte[] rgba, int buttonCount,
                              float[] btnFloats, int[] btnInts, float[] stickData);
        void onVisualState(int d1, int d2, boolean leftActive, float leftBx, float leftBy,
                           float leftKx, float leftKy, boolean rightActive, float rightBx,
                           float rightBy, float rightKx, float rightKy);
    }

    // PS3 CellPadData digital1 (word 2) & digital2 (word 3) bits (platform/sdl/app.cpp)
    private static final int K_SELECT   = 0x0001;
    private static final int K_START    = 0x0008;
    private static final int K_UP       = 0x0010;
    private static final int K_RIGHT    = 0x0020;
    private static final int K_DOWN     = 0x0040;
    private static final int K_LEFT     = 0x0080;

    private static final int K_L2       = 0x0001;
    private static final int K_R2       = 0x0002;
    private static final int K_L1       = 0x0004;
    private static final int K_R1       = 0x0008;
    private static final int K_TRIANGLE = 0x0010;
    private static final int K_CIRCLE   = 0x0020;
    private static final int K_CROSS    = 0x0040;
    private static final int K_SQUARE   = 0x0080;

    private static final int COL_FILL_IDLE   = Color.argb(104, 28, 24, 22);
    private static final int COL_STROKE_IDLE = Color.argb(115, 255, 255, 255);
    private static final int COL_TEXT_IDLE   = Color.argb(210, 240, 236, 228);
    private static final int COL_SUB_IDLE    = Color.argb(150, 214, 206, 194);

    private static final int COL_FILL_ON     = Color.argb(145, 230, 180, 34);
    private static final int COL_STROKE_ON   = Color.rgb(255, 230, 128);
    private static final int COL_TEXT_ON     = Color.WHITE;

    private static final class Button {
        final String label;
        final String sub;
        final int word;  // 1 = digital1, 2 = digital2
        final int bit;
        final boolean round;
        final Bitmap icon;
        final RectF rect = new RectF();
        final RectF drawRect = new RectF();
        float cx, cy, r;
        int pointerId = -1;

        Button(String label, String sub, int word, int bit, boolean round, Bitmap icon) {
            this.label = label;
            this.sub = sub;
            this.word = word;
            this.bit = bit;
            this.round = round;
            this.icon = icon;
        }

        boolean hit(float x, float y) {
            if (round) {
                float dx = x - cx, dy = y - cy;
                float hitR = r * 1.12f;
                return dx * dx + dy * dy <= hitR * hitR;
            }
            float pad = Math.min(rect.width(), rect.height()) * 0.12f;
            return x >= rect.left - pad && x <= rect.right + pad &&
                   y >= rect.top - pad && y <= rect.bottom + pad;
        }
    }

    private final Listener listener;
    private final List<Button> buttons = new ArrayList<>();

    // Floating sticks
    private int leftStickPtr = -1;
    private float leftBaseX, leftBaseY, leftCurX, leftCurY;
    private int rightStickPtr = -1;
    private float rightBaseX, rightBaseY, rightCurX, rightCurY;

    // Last sent pad state to avoid redundant JNI calls
    private int lastD1 = 0, lastD2 = 0, lastLx = 128, lastLy = 128, lastRx = 128, lastRy = 128;

    // Pending baked atlas (re-tried automatically if libmain.so wasn't loaded yet during first layout)
    private boolean atlasUploaded = false;
    private int pendingAtlasW = 0, pendingAtlasH = 0;
    private byte[] pendingAtlasRgba = null;
    private float[] pendingBtnFloats = null;
    private int[] pendingBtnInts = null;
    private float[] pendingStickData = null;

    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint subPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint bmpPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);

    public DotdTouchView(Context context, Listener listener) {
        super(context);
        this.listener = listener;
        setWillNotDraw(true);  // Rendered directly inside the game's GLES FBO 0 pass at 120 fps!
        setFocusable(false);
        setFocusableInTouchMode(false);
        setHapticFeedbackEnabled(true);

        Bitmap icCross    = BitmapFactory.decodeResource(getResources(), R.drawable.btn_cross);
        Bitmap icSquare   = BitmapFactory.decodeResource(getResources(), R.drawable.btn_square);
        Bitmap icTriangle = BitmapFactory.decodeResource(getResources(), R.drawable.btn_triangle);
        Bitmap icCircle   = BitmapFactory.decodeResource(getResources(), R.drawable.btn_circle);

        // 0..3: Face button diamond (images only, no words)
        buttons.add(new Button("", "", 2, K_CROSS,    true, icCross));
        buttons.add(new Button("", "", 2, K_SQUARE,   true, icSquare));
        buttons.add(new Button("", "", 2, K_TRIANGLE, true, icTriangle));
        buttons.add(new Button("", "", 2, K_CIRCLE,   true, icCircle));

        // 4..7: Radial thumb-arc circular medallions (BREATH, FURY, BLOCK, SWAP)
        buttons.add(new Button("BREATH", "R2", 2, K_R2, true, null));
        buttons.add(new Button("FURY",   "R1", 2, K_R1, true, null));
        buttons.add(new Button("BLOCK",  "L1", 2, K_L1, true, null));
        buttons.add(new Button("SWAP",   "L2", 2, K_L2, true, null));

        // 8..11: Compact 4-way D-Pad (Element / menu navigation)
        buttons.add(new Button("\u25B2", "", 1, K_UP,    false, null));
        buttons.add(new Button("\u25BC", "", 1, K_DOWN,  false, null));
        buttons.add(new Button("\u25C0", "", 1, K_LEFT,  false, null));
        buttons.add(new Button("\u25B6", "", 1, K_RIGHT, false, null));

        // 12..13: Top center (flanking ☰)
        buttons.add(new Button("SELECT", "", 1, K_SELECT, false, null));
        buttons.add(new Button("START",  "", 1, K_START,  false, null));

        strokePaint.setStyle(Paint.Style.STROKE);
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        subPaint.setTextAlign(Paint.Align.CENTER);
        subPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
    }

    public void resetInput() {
        leftStickPtr = -1;
        rightStickPtr = -1;
        for (Button b : buttons) b.pointerId = -1;
        emitState(true);
        emitVisual();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        layoutControls(w, h);
        bakeAtlas(w, h);
        tryUploadPendingAtlas();
        emitVisual();
    }

    private void layoutControls(int w, int h) {
        if (w <= 0 || h <= 0) return;
        float s = Math.min(w, h);
        float edgeX = Math.max(s * 0.055f, w * 0.028f);
        float edgeY = s * 0.045f;

        // Larger PlayStation face button diamond (no words)
        float btnR = s * 0.088f;
        float spread = s * 0.175f;
        float clusterX = w - edgeX - spread - btnR * 1.05f;
        float clusterY = h - edgeY - spread - btnR * 1.05f;

        setRound(buttons.get(0), clusterX,          clusterY + spread, btnR); // Cross (bottom)
        setRound(buttons.get(1), clusterX - spread, clusterY,          btnR); // Square (left)
        setRound(buttons.get(2), clusterX,          clusterY - spread, btnR); // Triangle (top)
        setRound(buttons.get(3), clusterX + spread, clusterY,          btnR); // Circle (right)

        // Tuck BREATH (R2), BLOCK (L1), and FURY (R1) snugly around the face diamond, with FURY & SWAP lifted
        // slightly higher for clean thumb clearance above Circle and Triangle.
        float medR  = s * 0.068f;
        float leftPocketX  = clusterX - spread * 1.08f;
        float rightPocketX = clusterX + spread * 1.08f;
        setRound(buttons.get(4), leftPocketX,                 clusterY - spread * 1.00f, medR); // BREATH (R2) - upper-left pocket
        setRound(buttons.get(6), leftPocketX - spread * 0.32f, clusterY + spread * 1.00f, medR); // BLOCK (L1)  - shifted left by 0.32*spread (matches FURY lift)
        setRound(buttons.get(5), rightPocketX,                clusterY - spread * 1.32f, medR); // FURY (R1)   - upper-right pocket (lifted)
        setRound(buttons.get(7), clusterX + spread * 0.36f,   clusterY - spread * 2.22f, medR); // SWAP (L2)   - above Triangle/Fury (lifted)

        // Compact 4-way D-Pad (Element / menu navigation) on mid-left
        float dSize = s * 0.084f;
        float dGap = s * 0.012f;
        float dCx = edgeX + dSize * 1.50f;
        float dCy = h * 0.36f;
        setRect(buttons.get(8),  dCx - dSize * 0.5f, dCy - dSize * 1.5f - dGap, dSize, dSize);
        setRect(buttons.get(9),  dCx - dSize * 0.5f, dCy + dSize * 0.5f + dGap, dSize, dSize);
        setRect(buttons.get(10), dCx - dSize * 1.5f - dGap, dCy - dSize * 0.5f, dSize, dSize);
        setRect(buttons.get(11), dCx + dSize * 0.5f + dGap, dCy - dSize * 0.5f, dSize, dSize);

        // SELECT & START aligned cleanly with top-center ☰
        float dp = getResources().getDisplayMetrics().density;
        float topY = 10f * dp;
        float topH = 28f * dp;
        float topW = 68f * dp;
        float menuHalf = 22f * dp + 10f * dp;
        setRect(buttons.get(12), w * 0.5f - menuHalf - topW, topY, topW, topH);
        setRect(buttons.get(13), w * 0.5f + menuHalf,        topY, topW, topH);
    }

    private static void setRound(Button b, float cx, float cy, float r) {
        b.cx = cx;
        b.cy = cy;
        b.r = r;
        b.rect.set(cx - r, cy - r, cx + r, cy + r);
    }

    private static void setRect(Button b, float left, float top, float w, float h) {
        b.rect.set(left, top, left + w, top + h);
        b.cx = left + w * 0.5f;
        b.cy = top + h * 0.5f;
        b.r = Math.min(w, h) * 0.5f;
    }

    // ---- One-shot sprite atlas baking for 120 fps GLES rendering ------------------------------------

    private static final class AtlasCell {
        int x, y, w, h;
    }

    private static final class ShelfPacker {
        final int atlasW;
        final int gutter = 4;
        int curX = 4;
        int curY = 4;
        int rowH = 0;

        ShelfPacker(int atlasW) { this.atlasW = atlasW; }

        AtlasCell alloc(int w, int h) {
            if (curX + w + gutter > atlasW) {
                curX = gutter;
                curY += rowH + gutter;
                rowH = 0;
            }
            AtlasCell c = new AtlasCell();
            c.x = curX;
            c.y = curY;
            c.w = w;
            c.h = h;
            curX += w + gutter;
            if (h > rowH) rowH = h;
            return c;
        }

        int totalHeight() {
            int h = curY + rowH + gutter;
            return ((h + 15) / 16) * 16;
        }
    }

    private void bakeAtlas(int w, int h) {
        if (w <= 0 || h <= 0) return;
        float s = Math.min(w, h);
        float strokeW = Math.max(1.5f, s * 0.0028f);
        int btnPad = Math.max(4, (int) Math.ceil(strokeW + 2.0f));

        final int atlasW = 2048;
        ShelfPacker packer = new ShelfPacker(atlasW);

        int nBtn = buttons.size();
        AtlasCell[] idleCells = new AtlasCell[nBtn];
        AtlasCell[] pressCells = new AtlasCell[nBtn];
        for (int i = 0; i < nBtn; ++i) {
            Button b = buttons.get(i);
            int cw = Math.max(4, (int) Math.ceil(b.rect.width()) + btnPad * 2);
            int ch = Math.max(4, (int) Math.ceil(b.rect.height()) + btnPad * 2);
            idleCells[i] = packer.alloc(cw, ch);
            pressCells[i] = packer.alloc(cw, ch);
        }

        // Bake circular stick sprites at high resolution (right-stick radius) so scaling down is crisp.
        float bakeRingR = Math.max(32f, Math.min(256f, s * 0.16f));
        float ringStrokeW = Math.max(1.5f, bakeRingR * 0.025f);
        int ringPad = Math.max(4, (int) Math.ceil(ringStrokeW + 2.0f));
        int ringCellSize = (int) Math.ceil(bakeRingR * 2f) + ringPad * 2;
        AtlasCell cellRingIdle   = packer.alloc(ringCellSize, ringCellSize);
        AtlasCell cellRingActive = packer.alloc(ringCellSize, ringCellSize);

        float bakeKnobR = Math.max(16f, bakeRingR * 0.40f);
        int knobPad = 4;
        int knobCellSize = (int) Math.ceil(bakeKnobR * 2f) + knobPad * 2;
        AtlasCell cellKnobIdle   = packer.alloc(knobCellSize, knobCellSize);
        AtlasCell cellKnobActive = packer.alloc(knobCellSize, knobCellSize);

        int atlasH = packer.totalHeight();
        Bitmap bmp = Bitmap.createBitmap(atlasW, atlasH, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bmp);

        // Draw every button (idle & pressed) with exact Canvas/Paint styling.
        strokePaint.setStrokeWidth(strokeW);
        float[] btnFloats = new float[nBtn * 12];
        int[] btnInts = new int[nBtn * 2];
        for (int i = 0; i < nBtn; ++i) {
            Button b = buttons.get(i);
            float originX = b.rect.left - btnPad;
            float originY = b.rect.top - btnPad;
            drawButtonSprite(canvas, b, false, idleCells[i].x - originX, idleCells[i].y - originY);
            drawButtonSprite(canvas, b, true,  pressCells[i].x - originX, pressCells[i].y - originY);

            int f = i * 12;
            btnFloats[f + 0] = originX / (float) w;
            btnFloats[f + 1] = originY / (float) h;
            btnFloats[f + 2] = (originX + idleCells[i].w) / (float) w;
            btnFloats[f + 3] = (originY + idleCells[i].h) / (float) h;
            btnFloats[f + 4] = idleCells[i].x / (float) atlasW;
            btnFloats[f + 5] = idleCells[i].y / (float) atlasH;
            btnFloats[f + 6] = (idleCells[i].x + idleCells[i].w) / (float) atlasW;
            btnFloats[f + 7] = (idleCells[i].y + idleCells[i].h) / (float) atlasH;
            btnFloats[f + 8] = pressCells[i].x / (float) atlasW;
            btnFloats[f + 9] = pressCells[i].y / (float) atlasH;
            btnFloats[f + 10] = (pressCells[i].x + pressCells[i].w) / (float) atlasW;
            btnFloats[f + 11] = (pressCells[i].y + pressCells[i].h) / (float) atlasH;
            btnInts[i * 2 + 0] = b.word;
            btnInts[i * 2 + 1] = b.bit;
        }

        // Draw stick ring & knob sprites.
        drawStickRingSprite(canvas, cellRingIdle, bakeRingR, ringStrokeW, false);
        drawStickRingSprite(canvas, cellRingActive, bakeRingR, ringStrokeW, true);
        drawStickKnobSprite(canvas, cellKnobIdle, bakeKnobR, false);
        drawStickKnobSprite(canvas, cellKnobActive, bakeKnobR, true);

        float[] stickData = new float[26];
        putUv(stickData, 0,  cellRingIdle, atlasW, atlasH);
        putUv(stickData, 4,  cellRingActive, atlasW, atlasH);
        putUv(stickData, 8,  cellKnobIdle, atlasW, atlasH);
        putUv(stickData, 12, cellKnobActive, atlasW, atlasH);

        float hintX = Math.max(s * 0.22f, w * 0.13f);
        float hintY = h - s * 0.22f;
        float ringScale = (ringCellSize * 0.5f) / bakeRingR;
        float knobScale = (knobCellSize * 0.5f) / bakeKnobR;
        float leftMaxR = s * 0.13f;
        float rightMaxR = s * 0.16f;

        stickData[16] = hintX / (float) w;
        stickData[17] = hintY / (float) h;
        stickData[18] = (leftMaxR * ringScale) / (float) w;
        stickData[19] = (leftMaxR * ringScale) / (float) h;
        stickData[20] = (leftMaxR * 0.40f * knobScale) / (float) w;
        stickData[21] = (leftMaxR * 0.40f * knobScale) / (float) h;
        stickData[22] = (rightMaxR * ringScale) / (float) w;
        stickData[23] = (rightMaxR * ringScale) / (float) h;
        stickData[24] = (rightMaxR * 0.40f * knobScale) / (float) w;
        stickData[25] = (rightMaxR * 0.40f * knobScale) / (float) h;

        byte[] rgba = new byte[atlasW * atlasH * 4];
        bmp.copyPixelsToBuffer(ByteBuffer.wrap(rgba));
        bmp.recycle();

        pendingAtlasW = atlasW;
        pendingAtlasH = atlasH;
        pendingAtlasRgba = rgba;
        pendingBtnFloats = btnFloats;
        pendingBtnInts = btnInts;
        pendingStickData = stickData;
        atlasUploaded = false;
    }

    private static void putUv(float[] out, int off, AtlasCell c, int atlasW, int atlasH) {
        out[off + 0] = c.x / (float) atlasW;
        out[off + 1] = c.y / (float) atlasH;
        out[off + 2] = (c.x + c.w) / (float) atlasW;
        out[off + 3] = (c.y + c.h) / (float) atlasH;
    }

    private void drawButtonSprite(Canvas canvas, Button b, boolean down, float tx, float ty) {
        canvas.save();
        canvas.translate(tx, ty);
        if (b.icon != null) {
            float scale = down ? 0.92f : 1.0f;
            float r = b.r * scale;
            b.drawRect.set(b.cx - r, b.cy - r, b.cx + r, b.cy + r);
            bmpPaint.setAlpha(down ? 245 : 155);
            canvas.drawBitmap(b.icon, null, b.drawRect, bmpPaint);
            if (down) {
                strokePaint.setColor(COL_STROKE_ON);
                canvas.drawCircle(b.cx, b.cy, r, strokePaint);
            }
            canvas.restore();
            return;
        }

        fillPaint.setColor(down ? COL_FILL_ON : COL_FILL_IDLE);
        strokePaint.setColor(down ? COL_STROKE_ON : COL_STROKE_IDLE);
        if (b.round) {
            float r = down ? b.r * 0.94f : b.r;
            canvas.drawCircle(b.cx, b.cy, r, fillPaint);
            canvas.drawCircle(b.cx, b.cy, r, strokePaint);
        } else {
            float corner = b.r * 0.42f;
            canvas.drawRoundRect(b.rect, corner, corner, fillPaint);
            canvas.drawRoundRect(b.rect, corner, corner, strokePaint);
        }

        boolean hasSub = !b.sub.isEmpty();
        textPaint.setColor(down ? COL_TEXT_ON : COL_TEXT_IDLE);
        float textSize = b.round ? b.r * 0.36f : Math.min(b.rect.height() * 0.38f, b.rect.width() * 0.22f);
        if (!hasSub && b.label.length() == 1) textSize = b.rect.height() * 0.46f;
        textPaint.setTextSize(textSize);

        if (hasSub) {
            float labelY = b.cy - textSize * 0.06f;
            canvas.drawText(b.label, b.cx, labelY, textPaint);
            subPaint.setColor(down ? COL_TEXT_ON : COL_SUB_IDLE);
            subPaint.setTextSize(textSize * 0.80f);
            canvas.drawText(b.sub, b.cx, b.cy + textSize * 0.92f, subPaint);
        } else {
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            float baseline = b.cy - (fm.ascent + fm.descent) * 0.5f;
            canvas.drawText(b.label, b.cx, baseline, textPaint);
        }
        canvas.restore();
    }

    private void drawStickRingSprite(Canvas canvas, AtlasCell c, float radius, float strokeW, boolean active) {
        float cx = c.x + c.w * 0.5f;
        float cy = c.y + c.h * 0.5f;
        strokePaint.setStrokeWidth(strokeW);
        strokePaint.setColor(active ? Color.argb(190, 255, 255, 255) : Color.argb(85, 255, 255, 255));
        fillPaint.setColor(active ? Color.argb(65, 40, 40, 52) : Color.argb(40, 40, 40, 52));
        canvas.drawCircle(cx, cy, radius, fillPaint);
        canvas.drawCircle(cx, cy, radius, strokePaint);
    }

    private void drawStickKnobSprite(Canvas canvas, AtlasCell c, float radius, boolean active) {
        float cx = c.x + c.w * 0.5f;
        float cy = c.y + c.h * 0.5f;
        fillPaint.setColor(active ? Color.argb(145, 255, 255, 255) : Color.argb(75, 255, 255, 255));
        canvas.drawCircle(cx, cy, radius, fillPaint);
    }

    private void tryUploadPendingAtlas() {
        if (atlasUploaded || pendingAtlasRgba == null || listener == null) return;
        boolean ok = listener.onUploadAtlas(pendingAtlasW, pendingAtlasH, pendingAtlasRgba,
                buttons.size(), pendingBtnFloats, pendingBtnInts, pendingStickData);
        if (ok) {
            atlasUploaded = true;
            pendingAtlasRgba = null;
            pendingBtnFloats = null;
            pendingBtnInts = null;
            pendingStickData = null;
        } else {
            postDelayed(this::tryUploadPendingAtlas, 150);
        }
    }

    // ---- Multi-touch input (full 240 Hz, zero View invalidations) -----------------------------------

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (!atlasUploaded && pendingAtlasRgba != null) tryUploadPendingAtlas();

        int action = event.getActionMasked();
        int idx = event.getActionIndex();
        float s = Math.min(getWidth(), getHeight());
        float camMax = s * 0.16f;

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int pid = event.getPointerId(idx);
                float x = event.getX(idx);
                float y = event.getY(idx);
                Button hit = null;
                for (Button b : buttons) {
                    if (b.pointerId == -1 && b.hit(x, y)) {
                        hit = b;
                        break;
                    }
                }
                if (hit != null) {
                    hit.pointerId = pid;
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                } else if (x < getWidth() * 0.48f && leftStickPtr == -1) {
                    leftStickPtr = pid;
                    leftBaseX = leftCurX = x;
                    leftBaseY = leftCurY = y;
                } else if (x >= getWidth() * 0.48f && rightStickPtr == -1) {
                    rightStickPtr = pid;
                    rightBaseX = rightCurX = x;
                    rightBaseY = rightCurY = y;
                }
                break;
            }
            case MotionEvent.ACTION_MOVE: {
                int count = event.getPointerCount();
                for (int i = 0; i < count; ++i) {
                    int pid = event.getPointerId(i);
                    float x = event.getX(i);
                    float y = event.getY(i);
                    if (pid == leftStickPtr) {
                        leftCurX = x;
                        leftCurY = y;
                    } else if (pid == rightStickPtr) {
                        rightCurX = x;
                        rightCurY = y;
                        float dx = rightCurX - rightBaseX;
                        float dy = rightCurY - rightBaseY;
                        float dist = (float) Math.hypot(dx, dy);
                        if (dist > camMax && camMax > 1f) {
                            float pull = (dist - camMax) / dist;
                            rightBaseX += dx * pull;
                            rightBaseY += dy * pull;
                        }
                    }
                }
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                releasePointer(event.getPointerId(idx));
                break;
            }
            case MotionEvent.ACTION_CANCEL: {
                resetInput();
                return true;
            }
            default:
                break;
        }
        emitState(false);
        emitVisual();
        return true;
    }

    private void releasePointer(int pid) {
        if (pid == leftStickPtr) leftStickPtr = -1;
        if (pid == rightStickPtr) rightStickPtr = -1;
        for (Button b : buttons) {
            if (b.pointerId == pid) b.pointerId = -1;
        }
    }

    private int stickAxis(float delta, float maxDist) {
        if (maxDist <= 1f) return 128;
        float norm = delta / maxDist;
        float dead = 0.08f;
        float mag = Math.abs(norm);
        if (mag < dead) return 128;
        float scaled = Math.min(1f, (mag - dead) / (1f - dead));
        if (norm < 0f) scaled = -scaled;
        int v = Math.round(128f + scaled * 127f);
        return Math.max(0, Math.min(255, v));
    }

    private void emitState(boolean force) {
        int d1 = 0, d2 = 0;
        for (Button b : buttons) {
            if (b.pointerId != -1) {
                if (b.word == 1) d1 |= b.bit;
                else d2 |= b.bit;
            }
        }
        float s = Math.min(getWidth(), getHeight());
        int lx = 128, ly = 128, rx = 128, ry = 128;
        if (leftStickPtr != -1) {
            float max = s * 0.13f;
            float dx = leftCurX - leftBaseX, dy = leftCurY - leftBaseY;
            float dist = (float) Math.hypot(dx, dy);
            if (dist > max && dist > 1f) {
                dx = dx * max / dist;
                dy = dy * max / dist;
            }
            lx = stickAxis(dx, max);
            ly = stickAxis(dy, max);
        }
        if (rightStickPtr != -1) {
            float max = s * 0.16f;
            rx = stickAxis(rightCurX - rightBaseX, max);
            ry = stickAxis(rightCurY - rightBaseY, max);
        }
        if (force || d1 != lastD1 || d2 != lastD2 || lx != lastLx || ly != lastLy || rx != lastRx || ry != lastRy) {
            lastD1 = d1; lastD2 = d2; lastLx = lx; lastLy = ly; lastRx = rx; lastRy = ry;
            if (listener != null) listener.onPadState(d1, d2, lx, ly, rx, ry);
        }
    }

    private void emitVisual() {
        if (listener == null) return;
        int w = getWidth(), h = getHeight();
        if (w <= 0 || h <= 0) return;
        float invW = 1.0f / (float) w;
        float invH = 1.0f / (float) h;
        float s = Math.min(w, h);

        boolean lAct = leftStickPtr != -1;
        float lBx = 0f, lBy = 0f, lKx = 0f, lKy = 0f;
        if (lAct) {
            float maxR = s * 0.13f;
            float dx = leftCurX - leftBaseX, dy = leftCurY - leftBaseY;
            float dist = (float) Math.hypot(dx, dy);
            if (dist > maxR && dist > 1f) {
                dx = dx * maxR / dist;
                dy = dy * maxR / dist;
            }
            lBx = leftBaseX * invW;
            lBy = leftBaseY * invH;
            lKx = (leftBaseX + dx) * invW;
            lKy = (leftBaseY + dy) * invH;
        }

        boolean rAct = rightStickPtr != -1;
        float rBx = 0f, rBy = 0f, rKx = 0f, rKy = 0f;
        if (rAct) {
            float maxR = s * 0.16f;
            float dx = rightCurX - rightBaseX, dy = rightCurY - rightBaseY;
            float dist = (float) Math.hypot(dx, dy);
            if (dist > maxR && dist > 1f) {
                dx = dx * maxR / dist;
                dy = dy * maxR / dist;
            }
            rBx = rightBaseX * invW;
            rBy = rightBaseY * invH;
            rKx = (rightBaseX + dx) * invW;
            rKy = (rightBaseY + dy) * invH;
        }

        listener.onVisualState(lastD1, lastD2, lAct, lBx, lBy, lKx, lKy, rAct, rBx, rBy, rKx, rKy);
    }
}
