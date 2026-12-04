package com.dotd.game;

import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.system.Os;
import android.text.InputFilter;
import android.text.InputType;
import android.util.DisplayMetrics;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.List;
import java.util.Locale;

public class DotdActivity extends SDLActivity {
    private static final String TAG = "DotD";
    private static final String PREFS_NAME = "dotd_android_prefs";
    private static final String DEFAULT_SIGNAL_URL = "https://spyro-dotd.pages.dev/api/coop";
    private static final String DEFAULT_PACK_URL = "https://spyro-dotd.pages.dev";

    // Native JNI bridge (platform/sdl/android_bridge.cpp)
    private static native void nativeSetTouchPad(int d1, int d2, int lx, int ly, int rx, int ry);
    private static native void nativeUploadTouchAtlas(int atlasW, int atlasH, byte[] rgba, int buttonCount,
                                                      float[] btnFloats, int[] btnInts, float[] stickData);
    private static native void nativeSetTouchVisual(int d1, int d2, boolean leftActive, float leftBx, float leftBy,
                                                    float leftKx, float leftKy, boolean rightActive, float rightBx,
                                                    float rightBy, float rightKx, float rightKy);
    private static native void nativeSetTouchVisible(boolean visible);
    private static native void nativeInitPackBridge(String baseUrl);
    private static native void nativePackStartDownloadAll();
    private static native void nativePackPauseDownloadAll();
    private static native boolean nativePackClearCache();
    private static native void nativePackSetBaseUrl(String url);
    private static native String nativePackGetStats();
    private static native void nativeSetResolution(int w, int h);
    private static native void nativeSetFps(int fps);
    private static native void nativeSetAntialiasing(int msaa, boolean fxaa);
    private static native void nativeSetShowFps(boolean show);
    private static native void nativeSetVsync(boolean vsync);
    private static native int nativeGetPhysicalGamepadCount();
    private static native int nativeGetMaxMsaaSamples();
    private static native void nativeCancelCoop();

    private static final class ResOption {
        final int w, h;
        final String label;
        ResOption(int w, int h, String label) {
            this.w = w;
            this.h = h;
            this.label = label;
        }
    }

    private static final class AaOption {
        final int msaa;
        final boolean fxaa;
        final String label;
        AaOption(int msaa, boolean fxaa, String label) {
            this.msaa = msaa;
            this.fxaa = fxaa;
            this.label = label;
        }
    }

    // Palette matching dotd/web/index.html (dark charcoal, antique bronze borders, parchment & gold)
    private static final int COL_PANEL_BG     = Color.argb(245, 18, 14, 12);   // rgba(18, 14, 12, 0.96)
    private static final int COL_PANEL_BORDER = Color.rgb(92, 70, 44);        // #5c462c
    private static final int COL_COOP_BORDER  = Color.rgb(99, 76, 48);        // #634c30
    private static final int COL_BTN_TOP      = Color.rgb(39, 32, 26);        // #27201a
    private static final int COL_BTN_BOT      = Color.rgb(23, 19, 16);        // #171310
    private static final int COL_BTN_BORDER   = Color.rgb(78, 61, 43);        // #4e3d2b
    private static final int COL_GOLD_TOP     = Color.rgb(194, 146, 56);      // #c29238
    private static final int COL_GOLD_BOT     = Color.rgb(141, 99, 28);       // #8d631c
    private static final int COL_GOLD_BORDER  = Color.rgb(221, 184, 104);     // #ddb868
    private static final int COL_INPUT_BG     = Color.rgb(10, 8, 7);          // #0a0807
    private static final int COL_TEXT         = Color.rgb(223, 214, 200);     // #dfd6c8
    private static final int COL_MUTED        = Color.rgb(156, 145, 132);     // #9c9184
    private static final int COL_GOLD         = Color.rgb(226, 190, 116);     // #e2be74
    private static final int COL_CODE_TEXT    = Color.rgb(237, 211, 156);     // #edd39c
    private static final int COL_CHECK_ON     = Color.rgb(194, 146, 56);      // #c29238
    private static final int COL_WARN_TEXT    = Color.rgb(240, 156, 142);     // #f09c8e

    private SharedPreferences prefs;
    private int screenW = 1920, screenH = 1080;
    private int activeGameW = 1280;
    private float maxDisplayHz = 60f;
    private boolean surfaceFrameRateHooked = false;

    private final List<ResOption> resOptions = new ArrayList<>();
    private final List<AaOption> aaOptions = new ArrayList<>();
    private int resIndex = 2;       // default 720p tier
    private boolean cap60 = false;  // default unlocked (120 Hz on 120 Hz displays)
    private boolean vsync = true;
    private int aaIndex = 0;
    private int maxMsaa = 4;        // updated from GL_MAX_SAMPLES once GL context initializes
    private boolean showFps = true;
    private int touchMode = 0;      // 0=Auto, 1=Always On, 2=Off
    private int physicalGamepads = 0;

    // One-shot co-op launch state for this process
    private String coopLaunchMode = "";   // "", "host_room", "join_room", "host_udp", "join_udp"
    private String coopLaunchTarget = ""; // room code or IP:port
    private String coopSignalUrl = DEFAULT_SIGNAL_URL;
    private String activeRoomCode = "";
    private boolean coopActive = false;
    private int coopDelay = 3; // 2..8 frames (host sets session input delay)
    private int coopMaxFps = 60; // 60 (auto60, default) or 120 (auto120)

    private DotdTouchView touchView;
    private TextView menuButton;
    private FrameLayout menuBackdrop;
    private TextView resValueText;
    private TextView fpsValueText;
    private TextView vsyncValueText;
    private TextView aaValueText;
    private TextView showFpsValueText;
    private TextView touchValueText;
    private TextView coopMenuBtn;

    // Co-op modal, waiting screen, and live status pill
    private FrameLayout coopBackdrop;
    private EditText coopCodeInput;
    private EditText coopSignalInput;
    private EditText coopLanInput;
    private LinearLayout coopAdvBox;
    private TextView coopAdvToggle;
    private TextView coopMaxFpsValueText;
    private TextView coopDelayValueText;

    private FrameLayout waitBackdrop;
    private TextView waitTitleText;
    private TextView waitCodeText;
    private TextView waitCopyBtn;
    private TextView waitStatusText;
    private TextView waitCancelBtn;
    private TextView coopPillText;

    // Native site/ pack asset cache & offline downloader UI
    private String packBaseUrl = DEFAULT_PACK_URL;
    private FrameLayout packBootBackdrop;
    private TextView packBootTitle;
    private TextView packBootDetail;
    private ProgressBar packBootBar;
    private LinearLayout packBootBtnRow;
    private TextView packPillText;
    private TextView packMenuStatusText;
    private LinearLayout packActionRow;
    private TextView packDownloadAllBtn;
    private TextView packClearCacheBtn;
    private TextView packServerBtn;
    private boolean packDownloadingAll = false;
    private boolean packRemoteActive = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        applyIntentEnv(getIntent());
        prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        measureDisplay();
        loadSavedSettings();

        // Request full display refresh rate (e.g. 120 Hz on POCO F5 Pro) & keep screen awake.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        requestMaxRefreshRate();

        super.onCreate(savedInstanceState);

        try {
            nativeInitPackBridge(packBaseUrl);
        } catch (UnsatisfiedLinkError ignored) {}

        applyImmersiveMode();
        installOverlayUi();
        applySurfaceFrameRate();

        // If this launch is starting a Co-op session, show the waiting/room-code card immediately.
        if (!coopLaunchMode.isEmpty()) {
            showCoopWaitOverlay();
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
            requestMaxRefreshRate();
        }
    }

    private void measureDisplay() {
        DisplayMetrics dm = new DisplayMetrics();
        Display display = getWindowManager().getDefaultDisplay();
        if (display != null) {
            display.getRealMetrics(dm);
        }
        int a = Math.max(dm.widthPixels, 1280);
        int b = Math.max(dm.heightPixels, 720);
        screenW = Math.max(a, b);
        screenH = Math.min(a, b);
    }

    private void requestMaxRefreshRate() {
        try {
            Display display = getWindowManager().getDefaultDisplay();
            if (display == null) return;
            Display.Mode current = display.getMode();
            Display.Mode best = current;
            for (Display.Mode m : display.getSupportedModes()) {
                if (m.getPhysicalWidth() == current.getPhysicalWidth() &&
                    m.getPhysicalHeight() == current.getPhysicalHeight() &&
                    m.getRefreshRate() > best.getRefreshRate()) {
                    best = m;
                }
            }
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.preferredDisplayModeId = best.getModeId();
            lp.preferredRefreshRate = best.getRefreshRate();
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            }
            getWindow().setAttributes(lp);
            maxDisplayHz = best.getRefreshRate();
            applySurfaceFrameRate();
            Log.i(TAG, "display mode: " + best.getPhysicalWidth() + "x" + best.getPhysicalHeight() +
                    " @ " + best.getRefreshRate() + " Hz");
        } catch (Exception e) {
            Log.w(TAG, "requestMaxRefreshRate failed: " + e);
        }
    }

    private float targetSurfaceHz() {
        if (cap60) return Math.min(60f, maxDisplayHz);
        return maxDisplayHz;
    }

    private void setSurfaceFrameRateApi(Surface surface, float hz) {
        if (surface == null || !surface.isValid() || hz <= 0f) return;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                surface.setFrameRate(hz, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                        Surface.CHANGE_FRAME_RATE_ALWAYS);
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                surface.setFrameRate(hz, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
            }
        } catch (Exception e) {
            Log.w(TAG, "Surface.setFrameRate(" + hz + ") failed: " + e);
        }
    }

    private void applySurfaceFrameRate() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R || mLayout == null) return;
        final float hz = targetSurfaceHz();
        for (int i = 0; i < mLayout.getChildCount(); ++i) {
            View child = mLayout.getChildAt(i);
            if (!(child instanceof SurfaceView)) continue;
            SurfaceHolder holder = ((SurfaceView) child).getHolder();
            Surface surface = holder.getSurface();
            if (surface != null && surface.isValid()) {
                setSurfaceFrameRateApi(surface, hz);
            }
            if (!surfaceFrameRateHooked) {
                surfaceFrameRateHooked = true;
                holder.addCallback(new SurfaceHolder.Callback() {
                    @Override public void surfaceCreated(SurfaceHolder h) {
                        setSurfaceFrameRateApi(h.getSurface(), targetSurfaceHz());
                    }
                    @Override public void surfaceChanged(SurfaceHolder h, int format, int width, int height) {
                        setSurfaceFrameRateApi(h.getSurface(), targetSurfaceHz());
                    }
                    @Override public void surfaceDestroyed(SurfaceHolder h) {}
                });
            }
        }
    }

    private void applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController ctrl = getWindow().getInsetsController();
            if (ctrl != null) {
                ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                ctrl.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    | View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
        }
    }

    private void loadSavedSettings() {
        cap60 = prefs.getBoolean("cap60", false);
        vsync = prefs.getBoolean("vsync", true);
        showFps = prefs.getBoolean("showFps", true);
        touchMode = Math.max(0, Math.min(2, prefs.getInt("touchMode", 0)));
        coopSignalUrl = prefs.getString("coopSignalUrl", DEFAULT_SIGNAL_URL);
        if (coopSignalUrl == null || coopSignalUrl.trim().isEmpty()) coopSignalUrl = DEFAULT_SIGNAL_URL;
        packBaseUrl = prefs.getString("packBaseUrl", DEFAULT_PACK_URL);
        if (packBaseUrl == null || packBaseUrl.trim().isEmpty()) packBaseUrl = DEFAULT_PACK_URL;
        coopDelay = Math.max(2, Math.min(8, prefs.getInt("coopDelay", 3)));
        coopMaxFps = (prefs.getInt("coopMaxFps", 60) >= 120) ? 120 : 60;

        // Consume any one-shot co-op launch request written by relaunchWithCoop().
        coopLaunchMode = prefs.getString("pendingCoopMode", "");
        coopLaunchTarget = prefs.getString("pendingCoopTarget", "");
        if (!coopLaunchMode.isEmpty()) {
            prefs.edit().remove("pendingCoopMode").remove("pendingCoopTarget").commit();
        }

        rebuildAaOptions(prefs.getInt("aaMsaa", 0), prefs.getBoolean("aaFxaa", false));

        // Always fill native widescreen aspect in Solo (16:9..12:5); co-op uses 16:9 (1280x720) for cross-platform frustum parity.
        double aspect = (double) screenW / (double) screenH;
        if (!coopLaunchMode.isEmpty() || Math.abs(aspect / (16.0 / 9.0) - 1.0) <= 0.005) {
            activeGameW = 1280;
        } else {
            double clamped = Math.max(16.0 / 9.0, Math.min(12.0 / 5.0, aspect));
            activeGameW = (int) Math.round(720.0 * clamped);
        }

        buildResolutionOptions();
        int savedH = prefs.getInt("resHeight", 720);
        resIndex = 0;
        int bestDiff = Integer.MAX_VALUE;
        for (int i = 0; i < resOptions.size(); ++i) {
            int diff = Math.abs(resOptions.get(i).h - savedH);
            if (diff < bestDiff) {
                bestDiff = diff;
                resIndex = i;
            }
        }
    }

    private void buildResolutionOptions() {
        resOptions.clear();
        int[] heights = new int[] { 360, 540, 720, 900, 1080, 1440 };
        for (int h : heights) {
            if (h > screenH && h > 720) continue;
            addAspectRes(h, h + "p");
        }
        boolean hasNative = false;
        for (ResOption o : resOptions) {
            if (o.h == screenH) { hasNative = true; break; }
        }
        if (!hasNative && screenH > 720) {
            addAspectRes(screenH, "Native");
        }
    }

    private void addAspectRes(int h, String tag) {
        int w = (int) Math.round((double) activeGameW * h / 720.0);
        if (activeGameW != 1280) {
            for (int delta = 0; delta <= 2; ++delta) {
                int cand = w + delta;
                if ((int) Math.round(720.0 * cand / h) == activeGameW) { w = cand; break; }
                cand = w - delta;
                if (cand > 64 && (int) Math.round(720.0 * cand / h) == activeGameW) { w = cand; break; }
            }
        }
        resOptions.add(new ResOption(w, h, w + "x" + h + " (" + tag + ")"));
    }

    private void rebuildAaOptions(int wantMsaa, boolean wantFxaa) {
        aaOptions.clear();
        aaOptions.add(new AaOption(0, false, "Off"));
        aaOptions.add(new AaOption(0, true, "FXAA"));
        int topMsaa = 0;
        for (int s : new int[] { 2, 4, 8, 16 }) {
            if (s <= maxMsaa) {
                aaOptions.add(new AaOption(s, false, "MSAA " + s + "x"));
                topMsaa = s;
            }
        }
        if (topMsaa >= 2) {
            aaOptions.add(new AaOption(topMsaa, true, "MSAA " + topMsaa + "x + FXAA"));
        }
        aaIndex = 0;
        for (int i = 0; i < aaOptions.size(); ++i) {
            AaOption o = aaOptions.get(i);
            if (o.msaa == wantMsaa && o.fxaa == wantFxaa) {
                aaIndex = i;
                break;
            }
        }
    }

    // ---- Native -> Android UI callbacks (android_bridge.cpp) --------------------------------------------

    public void onNativeGamepadCountChanged(final int count) {
        runOnUiThread(() -> {
            physicalGamepads = count;
            updateTouchVisibility();
        });
    }

    public void onNativeCoopRoomCode(final String code) {
        runOnUiThread(() -> {
            activeRoomCode = code != null ? code : "";
            if (waitCodeText != null && !activeRoomCode.isEmpty()) {
                waitCodeText.setText(activeRoomCode);
                waitCodeText.setVisibility(View.VISIBLE);
            }
            if (waitCopyBtn != null && !activeRoomCode.isEmpty()) {
                waitCopyBtn.setText("Copy Code");
                waitCopyBtn.setVisibility(View.VISIBLE);
            }
            if (waitStatusText != null) {
                waitStatusText.setText("Waiting for partner...");
            }
        });
    }

    public void onNativeCoopStatus(final String status) {
        runOnUiThread(() -> {
            if (status == null || status.isEmpty()) return;
            String clean = status.replace("Dawn of the Dragon - ", "");
            if (waitBackdrop != null && waitBackdrop.getVisibility() == View.VISIBLE && waitStatusText != null) {
                waitStatusText.setText(clean);
            } else if (coopPillText != null && !coopLaunchMode.isEmpty()) {
                if (clean.contains("waiting for Partner")) {
                    coopPillText.setText("Waiting for Partner to load...");
                    coopPillText.setVisibility(View.VISIBLE);
                }
            }
        });
    }

    public void onNativeCoopState(final int state, final String detail) {
        runOnUiThread(() -> {
            if (state == 2) {
                // Live 2P Co-op started! Replace the internal single FPS readout with the co-op pill.
                coopActive = true;
                try { nativeSetShowFps(false); } catch (UnsatisfiedLinkError ignored) {}
                if (waitBackdrop != null) waitBackdrop.setVisibility(View.GONE);
                if (coopPillText != null) {
                    coopPillText.setText("Co-op Connected");
                    coopPillText.setVisibility(showFps ? View.VISIBLE : View.GONE);
                }
                applyImmersiveMode();
            } else if (state == 3) {
                // Handshake failed / timed out
                coopActive = false;
                if (waitBackdrop != null) waitBackdrop.setVisibility(View.VISIBLE);
                if (waitTitleText != null) waitTitleText.setText("CO-OP DISCONNECTED");
                if (waitStatusText != null) {
                    waitStatusText.setTextColor(COL_WARN_TEXT);
                    waitStatusText.setText(detail != null && !detail.isEmpty() ? detail : "Could not connect to partner.");
                }
                if (waitCodeText != null) waitCodeText.setVisibility(View.GONE);
                if (waitCopyBtn != null) waitCopyBtn.setVisibility(View.GONE);
                if (waitCancelBtn != null) waitCancelBtn.setText("Back to Solo");
            }
        });
    }

    public void onNativeCoopMetrics(final int p1Fps, final int p2Fps, final int hz, final int rttMs) {
        runOnUiThread(() -> {
            coopActive = true;
            if (coopPillText == null) return;
            coopPillText.setText("P1 " + p1Fps + " | P2 " + p2Fps + " | " + rttMs + "ms");
            coopPillText.setVisibility(showFps ? View.VISIBLE : View.GONE);
        });
    }

    private static String formatBytes(long bytes) {
        if (bytes < 1024L * 1024L) {
            return String.format(Locale.US, "%d KB", Math.max(0L, bytes / 1024L));
        }
        double mb = bytes / (1024.0 * 1024.0);
        if (mb >= 1024.0) {
            return String.format(Locale.US, "%.2f GB", mb / 1024.0);
        }
        return String.format(Locale.US, "%.1f MB", mb);
    }

    private static String shortPackLabel(String detail) {
        if (detail == null) return "";
        String s = detail.trim();
        int slash = s.lastIndexOf('/');
        if (slash >= 0 && slash + 1 < s.length()) {
            String dir = s.substring(0, slash);
            int prevSlash = dir.lastIndexOf('/');
            if (prevSlash >= 0) dir = dir.substring(prevSlash + 1);
            if (dir.startsWith("LVL") || dir.startsWith("MOVIE") || dir.startsWith("MUSIC")) {
                return dir + "/" + s.substring(slash + 1);
            }
            return s.substring(slash + 1);
        }
        return s;
    }

    public void onNativePackProgress(final String phase, final String detail, final long doneBytes,
                                     final long totalBytes, final int cachedFiles, final int totalFiles,
                                     final boolean downloadingAll) {
        runOnUiThread(() -> {
            final String p = (phase != null) ? phase : "";
            packDownloadingAll = downloadingAll;
            if ("local".equals(p)) {
                packRemoteActive = false;
                if (packBootBackdrop != null) packBootBackdrop.setVisibility(View.GONE);
                if (packPillText != null) packPillText.setVisibility(View.GONE);
                refreshPackMenuUi();
                return;
            }
            packRemoteActive = true;
            if ("boot".equals(p)) {
                if (packBootBackdrop != null) packBootBackdrop.setVisibility(View.VISIBLE);
                if (packBootTitle != null) packBootTitle.setText("DOWNLOADING GAME DATA");
                if (packBootBtnRow != null) packBootBtnRow.setVisibility(View.GONE);
                if (packBootBar != null) {
                    if (totalBytes > 0) {
                        packBootBar.setIndeterminate(false);
                        int permille = (int) Math.max(0L, Math.min(1000L, (doneBytes * 1000L) / totalBytes));
                        packBootBar.setProgress(permille);
                    } else {
                        packBootBar.setIndeterminate(true);
                    }
                }
                if (packBootDetail != null) {
                    packBootDetail.setTextColor(COL_TEXT);
                    String line1 = (detail != null && !detail.isEmpty()) ? detail : "Preparing assets...";
                    if (totalBytes > 0) {
                        packBootDetail.setText(line1 + "\n" + formatBytes(doneBytes) + " / " + formatBytes(totalBytes));
                    } else {
                        packBootDetail.setText(line1);
                    }
                }
                if (packPillText != null) packPillText.setVisibility(View.GONE);
            } else if ("boot-done".equals(p)) {
                if (packBootBackdrop != null) packBootBackdrop.setVisibility(View.GONE);
                if (packPillText != null) packPillText.setVisibility(View.GONE);
                refreshPackMenuUi();
                applyImmersiveMode();
            } else if ("error".equals(p)) {
                if (packBootBackdrop != null) packBootBackdrop.setVisibility(View.VISIBLE);
                if (packBootTitle != null) packBootTitle.setText("GAME DATA UNAVAILABLE");
                if (packBootBar != null) {
                    packBootBar.setIndeterminate(false);
                    packBootBar.setProgress(0);
                }
                if (packBootDetail != null) {
                    packBootDetail.setTextColor(COL_WARN_TEXT);
                    packBootDetail.setText((detail != null && !detail.isEmpty())
                            ? detail : "Could not download game data from server.");
                }
                if (packBootBtnRow != null) packBootBtnRow.setVisibility(View.VISIBLE);
                if (packPillText != null) packPillText.setVisibility(View.GONE);
            } else if ("progress".equals(p)) {
                if (packPillText != null) {
                    boolean bootShowing = (packBootBackdrop != null && packBootBackdrop.getVisibility() == View.VISIBLE);
                    if (!bootShowing) {
                        String msg;
                        if (downloadingAll && totalBytes > 0) {
                            int pct = (int) Math.max(0L, Math.min(100L, (doneBytes * 100L) / totalBytes));
                            msg = "Offline " + pct + "% (" + formatBytes(doneBytes) + " / " + formatBytes(totalBytes) + ")";
                        } else if (detail != null && !detail.isEmpty()) {
                            msg = "Caching " + shortPackLabel(detail);
                        } else {
                            msg = "Caching assets...";
                        }
                        packPillText.setText(msg);
                        packPillText.setVisibility(View.VISIBLE);
                    }
                }
                if (menuBackdrop != null && menuBackdrop.getVisibility() == View.VISIBLE) {
                    refreshPackMenuUi();
                }
            } else if ("idle".equals(p)) {
                if (packPillText != null) packPillText.setVisibility(View.GONE);
                if (menuBackdrop != null && menuBackdrop.getVisibility() == View.VISIBLE) {
                    refreshPackMenuUi();
                }
            }
        });
    }

    // ---- Overlay UI construction ------------------------------------------------------------------------

    private void updateTouchVisibility() {
        if (touchView == null) return;
        boolean visible = (touchMode == 1) || (touchMode == 0 && physicalGamepads == 0);
        if (!visible) touchView.resetInput();
        touchView.setVisibility(visible ? View.VISIBLE : View.GONE);
        try {
            nativeSetTouchVisible(visible);
        } catch (UnsatisfiedLinkError ignored) {}
    }

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private GradientDrawable boxBg(int fillColor, int strokeColor, float radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fillColor);
        d.setCornerRadius(dp(radiusDp));
        if (strokeColor != 0) d.setStroke(Math.max(1, dp(1f)), strokeColor);
        return d;
    }

    private GradientDrawable webButtonBg() {
        GradientDrawable d = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM, new int[] { COL_BTN_TOP, COL_BTN_BOT });
        d.setCornerRadius(dp(2f));
        d.setStroke(Math.max(1, dp(1f)), COL_BTN_BORDER);
        return d;
    }

    private GradientDrawable goldButtonBg() {
        GradientDrawable d = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM, new int[] { COL_GOLD_TOP, COL_GOLD_BOT });
        d.setCornerRadius(dp(2f));
        d.setStroke(Math.max(1, dp(1f)), COL_GOLD_BORDER);
        return d;
    }

    private void installOverlayUi() {
        if (mLayout == null) return;

        // 1. Custom Spyro touch controls overlay covering the full game surface (input in Java, 120fps render in GLES).
        touchView = new DotdTouchView(this, new DotdTouchView.Listener() {
            @Override
            public void onPadState(int d1, int d2, int lx, int ly, int rx, int ry) {
                try {
                    nativeSetTouchPad(d1, d2, lx, ly, rx, ry);
                } catch (UnsatisfiedLinkError ignored) {}
            }

            @Override
            public boolean onUploadAtlas(int atlasW, int atlasH, byte[] rgba, int buttonCount,
                                         float[] btnFloats, int[] btnInts, float[] stickData) {
                try {
                    nativeUploadTouchAtlas(atlasW, atlasH, rgba, buttonCount, btnFloats, btnInts, stickData);
                    boolean visible = (touchMode == 1) || (touchMode == 0 && physicalGamepads == 0);
                    nativeSetTouchVisible(visible);
                    return true;
                } catch (UnsatisfiedLinkError ignored) {
                    return false;
                }
            }

            @Override
            public void onVisualState(int d1, int d2, boolean leftActive, float leftBx, float leftBy,
                                      float leftKx, float leftKy, boolean rightActive, float rightBx,
                                      float rightBy, float rightKx, float rightKy) {
                try {
                    nativeSetTouchVisual(d1, d2, leftActive, leftBx, leftBy, leftKx, leftKy,
                            rightActive, rightBx, rightBy, rightKx, rightKy);
                } catch (UnsatisfiedLinkError ignored) {}
            }
        });
        mLayout.addView(touchView, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // 2. HUD overlay layer (3-bar button, live co-op pill, settings menu, co-op modal, waiting card).
        FrameLayout hudLayer = new FrameLayout(this);
        mLayout.addView(hudLayer, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        menuButton = new TextView(this);
        menuButton.setText("\u2630");
        menuButton.setTextColor(Color.argb(200, 255, 255, 255));
        menuButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        menuButton.setGravity(Gravity.CENTER);
        menuButton.setBackground(boxBg(Color.argb(96, 36, 34, 42), Color.argb(105, 255, 255, 255), 6));
        menuButton.setOnClickListener(v -> toggleMenu(true));

        FrameLayout.LayoutParams menuBtnLp = new FrameLayout.LayoutParams(dp(44), dp(28));
        menuBtnLp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        menuBtnLp.topMargin = dp(10);
        hudLayer.addView(menuButton, menuBtnLp);

        // Live co-op metrics pill (top-right, replacing the internal single FPS counter in co-op)
        coopPillText = new TextView(this);
        coopPillText.setTextColor(COL_GOLD);
        coopPillText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        coopPillText.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        coopPillText.setPadding(dp(8), dp(3), dp(8), dp(3));
        coopPillText.setBackground(boxBg(Color.argb(215, 16, 12, 10), Color.rgb(140, 107, 57), 2));
        coopPillText.setVisibility(View.GONE);
        FrameLayout.LayoutParams pillLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        pillLp.gravity = Gravity.TOP | Gravity.END;
        pillLp.topMargin = dp(10);
        pillLp.rightMargin = dp(12);
        hudLayer.addView(coopPillText, pillLp);

        // Live background asset download / prefetch pill (top-left, auto-hidden when idle)
        packPillText = new TextView(this);
        packPillText.setTextColor(COL_GOLD);
        packPillText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        packPillText.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        packPillText.setPadding(dp(8), dp(3), dp(8), dp(3));
        packPillText.setBackground(boxBg(Color.argb(205, 16, 12, 10), Color.rgb(140, 107, 57), 2));
        packPillText.setVisibility(View.GONE);
        FrameLayout.LayoutParams packPillLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        packPillLp.gravity = Gravity.TOP | Gravity.START;
        packPillLp.topMargin = dp(10);
        packPillLp.leftMargin = dp(12);
        hudLayer.addView(packPillText, packPillLp);

        buildSettingsMenu(hudLayer);
        buildCoopModal(hudLayer);
        buildCoopWaitOverlay(hudLayer);
        buildPackBootOverlay(hudLayer);

        refreshMenuLabels();
        updateTouchVisibility();
    }

    private void buildSettingsMenu(FrameLayout hudLayer) {
        menuBackdrop = new FrameLayout(this);
        menuBackdrop.setBackgroundColor(Color.argb(150, 7, 5, 4));
        menuBackdrop.setVisibility(View.GONE);
        menuBackdrop.setClickable(true);
        menuBackdrop.setOnClickListener(v -> toggleMenu(false));
        hudLayer.addView(menuBackdrop, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setBackground(boxBg(COL_PANEL_BG, COL_PANEL_BORDER, 2));
        panel.setPadding(dp(16), dp(12), dp(16), dp(12));
        panel.setClickable(true);

        resValueText = addStepperRow(panel, "Resolution", COL_GOLD,
                () -> stepResolution(-1), () -> stepResolution(+1));
        aaValueText = addStepperRow(panel, "Anti-aliasing", COL_TEXT,
                () -> stepAa(-1), () -> stepAa(+1));
        touchValueText = addStepperRow(panel, "Touch pad", COL_TEXT,
                () -> stepTouchMode(-1), () -> stepTouchMode(+1));

        addDivider(panel, 6, 6);

        LinearLayout checkRow = new LinearLayout(this);
        checkRow.setOrientation(LinearLayout.HORIZONTAL);
        checkRow.setGravity(Gravity.CENTER_VERTICAL);
        fpsValueText = addCheckItem(checkRow, "60 fps cap", this::toggleCap60);
        vsyncValueText = addCheckItem(checkRow, "Vsync", this::toggleVsync);
        showFpsValueText = addCheckItem(checkRow, "Show FPS", this::toggleShowFps);
        panel.addView(checkRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        addDivider(panel, 6, 6);

        // Game Data / Offline Cache status & actions
        LinearLayout packHeadRow = new LinearLayout(this);
        packHeadRow.setOrientation(LinearLayout.HORIZONTAL);
        packHeadRow.setGravity(Gravity.CENTER_VERTICAL);
        packMenuStatusText = new TextView(this);
        packMenuStatusText.setText("Game Data: Local");
        packMenuStatusText.setTextColor(COL_MUTED);
        packMenuStatusText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        packMenuStatusText.setSingleLine(true);
        packHeadRow.addView(packMenuStatusText, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        packServerBtn = new TextView(this);
        packServerBtn.setText("Server");
        packServerBtn.setTextColor(COL_TEXT);
        packServerBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        packServerBtn.setPadding(dp(10), dp(4), dp(10), dp(4));
        packServerBtn.setBackground(webButtonBg());
        packServerBtn.setOnClickListener(v -> showPackServerDialog());
        packHeadRow.addView(packServerBtn);
        panel.addView(packHeadRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        packActionRow = new LinearLayout(this);
        packActionRow.setOrientation(LinearLayout.HORIZONTAL);
        packActionRow.setVisibility(View.GONE);
        LinearLayout.LayoutParams packActLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        packActLp.topMargin = dp(6);

        packDownloadAllBtn = new TextView(this);
        packDownloadAllBtn.setText("Download All (Offline)");
        packDownloadAllBtn.setTextColor(COL_GOLD);
        packDownloadAllBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        packDownloadAllBtn.setGravity(Gravity.CENTER);
        packDownloadAllBtn.setPadding(dp(10), dp(7), dp(10), dp(7));
        GradientDrawable dlBg = webButtonBg();
        dlBg.setStroke(Math.max(1, dp(1f)), Color.rgb(140, 107, 57));
        packDownloadAllBtn.setBackground(dlBg);
        packDownloadAllBtn.setOnClickListener(v -> {
            try {
                if (packDownloadingAll) {
                    nativePackPauseDownloadAll();
                    packDownloadingAll = false;
                } else {
                    nativePackStartDownloadAll();
                    packDownloadingAll = true;
                }
            } catch (UnsatisfiedLinkError ignored) {}
            refreshPackMenuUi();
        });
        LinearLayout.LayoutParams dlLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        dlLp.rightMargin = dp(6);
        packActionRow.addView(packDownloadAllBtn, dlLp);

        packClearCacheBtn = new TextView(this);
        packClearCacheBtn.setText("Clear Cache");
        packClearCacheBtn.setTextColor(COL_TEXT);
        packClearCacheBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        packClearCacheBtn.setGravity(Gravity.CENTER);
        packClearCacheBtn.setPadding(dp(10), dp(7), dp(10), dp(7));
        packClearCacheBtn.setBackground(webButtonBg());
        packClearCacheBtn.setOnClickListener(v -> showPackClearConfirm());
        packActionRow.addView(packClearCacheBtn);
        panel.addView(packActionRow, packActLp);

        // Online Co-op button (matches web's #coopButton)
        coopMenuBtn = new TextView(this);
        coopMenuBtn.setText(coopLaunchMode.isEmpty() ? "Online Co-op" : "Leave Co-op (Back to Solo)");
        coopMenuBtn.setTextColor(COL_GOLD);
        coopMenuBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        coopMenuBtn.setGravity(Gravity.CENTER);
        coopMenuBtn.setPadding(dp(14), dp(8), dp(14), dp(8));
        GradientDrawable coopBtnBg = webButtonBg();
        coopBtnBg.setStroke(Math.max(1, dp(1f)), Color.rgb(140, 107, 57));
        coopMenuBtn.setBackground(coopBtnBg);
        coopMenuBtn.setOnClickListener(v -> {
            if (coopLaunchMode.isEmpty()) {
                toggleMenu(false);
                openCoopModal();
            } else {
                relaunchWithCoop("", "");
            }
        });
        LinearLayout.LayoutParams coopLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        coopLp.topMargin = dp(10);
        panel.addView(coopMenuBtn, coopLp);

        TextView closeBtn = new TextView(this);
        closeBtn.setText("Close");
        closeBtn.setTextColor(COL_TEXT);
        closeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        closeBtn.setGravity(Gravity.CENTER);
        closeBtn.setPadding(dp(14), dp(8), dp(14), dp(8));
        closeBtn.setBackground(webButtonBg());
        closeBtn.setOnClickListener(v -> toggleMenu(false));
        LinearLayout.LayoutParams closeLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        closeLp.topMargin = dp(6);
        panel.addView(closeBtn, closeLp);

        ScrollView scroller = new ScrollView(this);
        scroller.addView(panel);
        FrameLayout.LayoutParams panelLp = new FrameLayout.LayoutParams(dp(380), ViewGroup.LayoutParams.WRAP_CONTENT);
        panelLp.gravity = Gravity.CENTER;
        menuBackdrop.addView(scroller, panelLp);
    }

    private void buildCoopModal(FrameLayout hudLayer) {
        coopBackdrop = new FrameLayout(this);
        coopBackdrop.setBackgroundColor(Color.argb(195, 7, 5, 4));
        coopBackdrop.setVisibility(View.GONE);
        coopBackdrop.setClickable(true);
        coopBackdrop.setOnClickListener(v -> closeCoopModal());
        hudLayer.addView(coopBackdrop, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable cardBg = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[] { Color.rgb(27, 22, 19), Color.rgb(17, 14, 12) });
        cardBg.setCornerRadius(dp(2f));
        cardBg.setStroke(Math.max(1, dp(1f)), COL_COOP_BORDER);
        card.setBackground(cardBg);
        card.setPadding(dp(16), dp(14), dp(16), dp(14));
        card.setClickable(true);

        // Header row: ONLINE CO-OP  |  Close
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView title = new TextView(this);
        title.setText("ONLINE CO-OP");
        title.setTextColor(COL_GOLD);
        title.setTypeface(Typeface.SERIF, Typeface.BOLD);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        title.setLetterSpacing(0.08f);
        head.addView(title, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView closeX = new TextView(this);
        closeX.setText("Close");
        closeX.setTextColor(COL_TEXT);
        closeX.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        closeX.setPadding(dp(10), dp(5), dp(10), dp(5));
        closeX.setBackground(webButtonBg());
        closeX.setOnClickListener(v -> closeCoopModal());
        head.addView(closeX);
        card.addView(head);

        addDivider(card, 8, 10);

        // Host Room primary gold button
        TextView hostBtn = new TextView(this);
        hostBtn.setText("Host Room");
        hostBtn.setTextColor(Color.rgb(20, 14, 8));
        hostBtn.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        hostBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        hostBtn.setGravity(Gravity.CENTER);
        hostBtn.setPadding(dp(14), dp(9), dp(14), dp(9));
        hostBtn.setBackground(goldButtonBg());
        hostBtn.setOnClickListener(v -> {
            saveSignalInput();
            relaunchWithCoop("host_room", "");
        });
        card.addView(hostBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // Join Room row: [ ROOM CODE ] [ Join ]
        LinearLayout joinRow = new LinearLayout(this);
        joinRow.setOrientation(LinearLayout.HORIZONTAL);
        joinRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams joinRowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        joinRowLp.topMargin = dp(8);

        coopCodeInput = new EditText(this);
        coopCodeInput.setHint("ROOM CODE");
        coopCodeInput.setHintTextColor(Color.rgb(106, 96, 86));
        coopCodeInput.setTextColor(Color.rgb(242, 234, 220));
        coopCodeInput.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        coopCodeInput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        coopCodeInput.setGravity(Gravity.CENTER);
        coopCodeInput.setLetterSpacing(0.14f);
        coopCodeInput.setSingleLine(true);
        coopCodeInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        coopCodeInput.setFilters(new InputFilter[] { new InputFilter.AllCaps(), new InputFilter.LengthFilter(12) });
        coopCodeInput.setPadding(dp(10), dp(8), dp(10), dp(8));
        coopCodeInput.setBackground(boxBg(COL_INPUT_BG, Color.rgb(74, 57, 38), 2));
        LinearLayout.LayoutParams codeLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        codeLp.rightMargin = dp(8);
        joinRow.addView(coopCodeInput, codeLp);

        TextView joinBtn = new TextView(this);
        joinBtn.setText("Join");
        joinBtn.setTextColor(COL_TEXT);
        joinBtn.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        joinBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        joinBtn.setPadding(dp(18), dp(9), dp(18), dp(9));
        joinBtn.setBackground(webButtonBg());
        joinBtn.setOnClickListener(v -> {
            String code = coopCodeInput.getText().toString().trim().toUpperCase(Locale.US);
            if (code.length() < 3) {
                coopCodeInput.setError("Enter code");
                return;
            }
            saveSignalInput();
            relaunchWithCoop("join_room", code);
        });
        joinRow.addView(joinBtn);
        card.addView(joinRow, joinRowLp);

        // Collapsible Advanced
        addDivider(card, 10, 6);
        coopAdvToggle = new TextView(this);
        coopAdvToggle.setText("\u25B6  Advanced");
        coopAdvToggle.setTextColor(COL_MUTED);
        coopAdvToggle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        coopAdvToggle.setPadding(0, dp(2), 0, dp(2));
        coopAdvToggle.setOnClickListener(v -> {
            boolean show = coopAdvBox.getVisibility() != View.VISIBLE;
            coopAdvBox.setVisibility(show ? View.VISIBLE : View.GONE);
            coopAdvToggle.setText((show ? "\u25BC  " : "\u25B6  ") + "Advanced");
        });
        card.addView(coopAdvToggle);

        coopAdvBox = new LinearLayout(this);
        coopAdvBox.setOrientation(LinearLayout.VERTICAL);
        coopAdvBox.setVisibility(View.GONE);
        coopAdvBox.setPadding(0, dp(6), 0, 0);

        coopMaxFpsValueText = addStepperRow(coopAdvBox, "Max FPS", COL_GOLD,
                this::toggleCoopMaxFps, this::toggleCoopMaxFps);
        coopDelayValueText = addStepperRow(coopAdvBox, "Input delay", COL_GOLD,
                () -> stepCoopDelay(-1), () -> stepCoopDelay(+1));
        refreshCoopAdvLabels();

        TextView sigLbl = new TextView(this);
        sigLbl.setText("Server");
        sigLbl.setTextColor(COL_MUTED);
        sigLbl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        LinearLayout.LayoutParams sigLblLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        sigLblLp.topMargin = dp(6);
        coopAdvBox.addView(sigLbl, sigLblLp);

        coopSignalInput = new EditText(this);
        coopSignalInput.setText(coopSignalUrl);
        coopSignalInput.setTextColor(COL_TEXT);
        coopSignalInput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        coopSignalInput.setSingleLine(true);
        coopSignalInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        coopSignalInput.setPadding(dp(8), dp(6), dp(8), dp(6));
        coopSignalInput.setBackground(boxBg(COL_INPUT_BG, Color.rgb(74, 57, 38), 2));
        LinearLayout.LayoutParams sigLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        sigLp.topMargin = dp(3);
        coopAdvBox.addView(coopSignalInput, sigLp);

        TextView lanLbl = new TextView(this);
        lanLbl.setText("LAN \u00B7 " + getLocalIpAddress() + ":7777");
        lanLbl.setTextColor(COL_MUTED);
        lanLbl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        LinearLayout.LayoutParams lanLblLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lanLblLp.topMargin = dp(8);
        coopAdvBox.addView(lanLbl, lanLblLp);

        LinearLayout lanRow = new LinearLayout(this);
        lanRow.setOrientation(LinearLayout.HORIZONTAL);
        lanRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams lanRowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lanRowLp.topMargin = dp(3);

        TextView lanHostBtn = new TextView(this);
        lanHostBtn.setText("Host");
        lanHostBtn.setTextColor(COL_TEXT);
        lanHostBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        lanHostBtn.setPadding(dp(12), dp(7), dp(12), dp(7));
        lanHostBtn.setBackground(webButtonBg());
        lanHostBtn.setOnClickListener(v -> relaunchWithCoop("host_udp", "7777"));
        LinearLayout.LayoutParams lhLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lhLp.rightMargin = dp(6);
        lanRow.addView(lanHostBtn, lhLp);

        coopLanInput = new EditText(this);
        coopLanInput.setHint("192.168.1.x:7777");
        coopLanInput.setHintTextColor(Color.rgb(106, 96, 86));
        coopLanInput.setText(prefs.getString("coopLanAddr", ""));
        coopLanInput.setTextColor(COL_TEXT);
        coopLanInput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        coopLanInput.setSingleLine(true);
        coopLanInput.setPadding(dp(8), dp(6), dp(8), dp(6));
        coopLanInput.setBackground(boxBg(COL_INPUT_BG, Color.rgb(74, 57, 38), 2));
        LinearLayout.LayoutParams liLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        liLp.rightMargin = dp(6);
        lanRow.addView(coopLanInput, liLp);

        TextView lanJoinBtn = new TextView(this);
        lanJoinBtn.setText("Join");
        lanJoinBtn.setTextColor(COL_TEXT);
        lanJoinBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        lanJoinBtn.setPadding(dp(10), dp(7), dp(10), dp(7));
        lanJoinBtn.setBackground(webButtonBg());
        lanJoinBtn.setOnClickListener(v -> {
            String addr = coopLanInput.getText().toString().trim();
            if (addr.isEmpty()) return;
            prefs.edit().putString("coopLanAddr", addr).apply();
            relaunchWithCoop("join_udp", addr);
        });
        lanRow.addView(lanJoinBtn);
        coopAdvBox.addView(lanRow, lanRowLp);

        card.addView(coopAdvBox);

        ScrollView scroller = new ScrollView(this);
        scroller.addView(card);
        FrameLayout.LayoutParams cardLp = new FrameLayout.LayoutParams(dp(400), ViewGroup.LayoutParams.WRAP_CONTENT);
        cardLp.gravity = Gravity.CENTER;
        coopBackdrop.addView(scroller, cardLp);
    }

    private void buildCoopWaitOverlay(FrameLayout hudLayer) {
        waitBackdrop = new FrameLayout(this);
        waitBackdrop.setBackgroundColor(Color.argb(225, 11, 9, 8));
        waitBackdrop.setVisibility(View.GONE);
        waitBackdrop.setClickable(true);
        hudLayer.addView(waitBackdrop, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable cardBg = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[] { Color.rgb(27, 22, 19), Color.rgb(17, 14, 12) });
        cardBg.setCornerRadius(dp(2f));
        cardBg.setStroke(Math.max(1, dp(1f)), COL_COOP_BORDER);
        card.setBackground(cardBg);
        card.setPadding(dp(18), dp(16), dp(18), dp(16));

        waitTitleText = new TextView(this);
        waitTitleText.setText("ONLINE CO-OP");
        waitTitleText.setTextColor(COL_GOLD);
        waitTitleText.setTypeface(Typeface.SERIF, Typeface.BOLD);
        waitTitleText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        waitTitleText.setLetterSpacing(0.08f);
        card.addView(waitTitleText);

        addDivider(card, 8, 10);

        waitCodeText = new TextView(this);
        waitCodeText.setText("------");
        waitCodeText.setTextColor(COL_CODE_TEXT);
        waitCodeText.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        waitCodeText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 28);
        waitCodeText.setLetterSpacing(0.20f);
        waitCodeText.setGravity(Gravity.CENTER);
        waitCodeText.setPadding(dp(12), dp(10), dp(12), dp(10));
        waitCodeText.setBackground(boxBg(Color.rgb(9, 7, 6), Color.rgb(89, 68, 42), 2));
        waitCodeText.setVisibility(View.GONE);
        card.addView(waitCodeText, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        waitStatusText = new TextView(this);
        waitStatusText.setText("Connecting...");
        waitStatusText.setTextColor(COL_TEXT);
        waitStatusText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        waitStatusText.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        stLp.topMargin = dp(10);
        card.addView(waitStatusText, stLp);

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams btnRowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btnRowLp.topMargin = dp(14);

        waitCopyBtn = new TextView(this);
        waitCopyBtn.setText("Copy Code");
        waitCopyBtn.setTextColor(Color.rgb(20, 14, 8));
        waitCopyBtn.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        waitCopyBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        waitCopyBtn.setGravity(Gravity.CENTER);
        waitCopyBtn.setPadding(dp(14), dp(9), dp(14), dp(9));
        waitCopyBtn.setBackground(goldButtonBg());
        waitCopyBtn.setVisibility(View.GONE);
        waitCopyBtn.setOnClickListener(v -> {
            if (activeRoomCode.isEmpty()) return;
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm != null) {
                cm.setPrimaryClip(ClipData.newPlainText("DotD Room Code", activeRoomCode));
                waitCopyBtn.setText("Copied!");
            }
        });
        LinearLayout.LayoutParams cpLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        cpLp.rightMargin = dp(8);
        btnRow.addView(waitCopyBtn, cpLp);

        waitCancelBtn = new TextView(this);
        waitCancelBtn.setText("Cancel");
        waitCancelBtn.setTextColor(COL_TEXT);
        waitCancelBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        waitCancelBtn.setGravity(Gravity.CENTER);
        waitCancelBtn.setPadding(dp(14), dp(9), dp(14), dp(9));
        waitCancelBtn.setBackground(webButtonBg());
        waitCancelBtn.setOnClickListener(v -> {
            try { nativeCancelCoop(); } catch (UnsatisfiedLinkError ignored) {}
            relaunchWithCoop("", "");
        });
        btnRow.addView(waitCancelBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        card.addView(btnRow, btnRowLp);

        FrameLayout.LayoutParams cardLp = new FrameLayout.LayoutParams(dp(370), ViewGroup.LayoutParams.WRAP_CONTENT);
        cardLp.gravity = Gravity.CENTER;
        waitBackdrop.addView(card, cardLp);
    }

    private void buildPackBootOverlay(FrameLayout hudLayer) {
        packBootBackdrop = new FrameLayout(this);
        packBootBackdrop.setBackgroundColor(Color.argb(236, 10, 8, 7));
        packBootBackdrop.setVisibility(View.GONE);
        packBootBackdrop.setClickable(true);
        hudLayer.addView(packBootBackdrop, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable cardBg = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[] { Color.rgb(27, 22, 19), Color.rgb(17, 14, 12) });
        cardBg.setCornerRadius(dp(2f));
        cardBg.setStroke(Math.max(1, dp(1f)), COL_COOP_BORDER);
        card.setBackground(cardBg);
        card.setPadding(dp(18), dp(16), dp(18), dp(16));

        packBootTitle = new TextView(this);
        packBootTitle.setText("DOWNLOADING GAME DATA");
        packBootTitle.setTextColor(COL_GOLD);
        packBootTitle.setTypeface(Typeface.SERIF, Typeface.BOLD);
        packBootTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        packBootTitle.setLetterSpacing(0.08f);
        card.addView(packBootTitle);

        addDivider(card, 8, 12);

        packBootBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        packBootBar.setMax(1000);
        packBootBar.setIndeterminate(true);
        packBootBar.setProgressTintList(ColorStateList.valueOf(COL_GOLD));
        packBootBar.setIndeterminateTintList(ColorStateList.valueOf(COL_GOLD));
        card.addView(packBootBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(12)));

        packBootDetail = new TextView(this);
        packBootDetail.setText("Connecting to asset server...");
        packBootDetail.setTextColor(COL_TEXT);
        packBootDetail.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        packBootDetail.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams detLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        detLp.topMargin = dp(10);
        card.addView(packBootDetail, detLp);

        packBootBtnRow = new LinearLayout(this);
        packBootBtnRow.setOrientation(LinearLayout.HORIZONTAL);
        packBootBtnRow.setVisibility(View.GONE);
        LinearLayout.LayoutParams btnRowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btnRowLp.topMargin = dp(14);

        TextView retryBtn = new TextView(this);
        retryBtn.setText("Retry");
        retryBtn.setTextColor(Color.rgb(20, 14, 8));
        retryBtn.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        retryBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        retryBtn.setGravity(Gravity.CENTER);
        retryBtn.setPadding(dp(14), dp(9), dp(14), dp(9));
        retryBtn.setBackground(goldButtonBg());
        retryBtn.setOnClickListener(v -> relaunchWithCoop("", ""));
        LinearLayout.LayoutParams rLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        rLp.rightMargin = dp(8);
        packBootBtnRow.addView(retryBtn, rLp);

        TextView srvBtn = new TextView(this);
        srvBtn.setText("Server URL");
        srvBtn.setTextColor(COL_TEXT);
        srvBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        srvBtn.setGravity(Gravity.CENTER);
        srvBtn.setPadding(dp(14), dp(9), dp(14), dp(9));
        srvBtn.setBackground(webButtonBg());
        srvBtn.setOnClickListener(v -> showPackServerDialog());
        packBootBtnRow.addView(srvBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        card.addView(packBootBtnRow, btnRowLp);

        FrameLayout.LayoutParams cardLp = new FrameLayout.LayoutParams(dp(390), ViewGroup.LayoutParams.WRAP_CONTENT);
        cardLp.gravity = Gravity.CENTER;
        packBootBackdrop.addView(card, cardLp);
    }

    private void showPackClearConfirm() {
        new AlertDialog.Builder(this)
                .setTitle("Clear Downloaded Cache?")
                .setMessage("This removes cached game files in pack-cache/ so they can be re-downloaded.\n\n"
                        + "Your save files and any local USRDIR folder are never touched.")
                .setPositiveButton("Clear Cache", (d, which) -> {
                    try {
                        nativePackClearCache();
                        packDownloadingAll = false;
                    } catch (UnsatisfiedLinkError ignored) {}
                    refreshPackMenuUi();
                    applyImmersiveMode();
                })
                .setNegativeButton("Cancel", (d, which) -> applyImmersiveMode())
                .show();
    }

    private void showPackServerDialog() {
        final EditText input = new EditText(this);
        input.setText(packBaseUrl);
        input.setSingleLine(true);
        input.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        int pad = dp(14);
        input.setPadding(pad, dp(10), pad, dp(10));
        new AlertDialog.Builder(this)
                .setTitle("Asset Server URL")
                .setMessage("Base URL hosting pack/manifest.json (e.g. https://spyro-dotd.pages.dev)")
                .setView(input)
                .setPositiveButton("Save", (d, which) -> {
                    String u = input.getText().toString().trim();
                    while (u.endsWith("/")) u = u.substring(0, u.length() - 1);
                    if (u.isEmpty()) u = DEFAULT_PACK_URL;
                    packBaseUrl = u;
                    prefs.edit().putString("packBaseUrl", u).apply();
                    try { nativePackSetBaseUrl(u); } catch (UnsatisfiedLinkError ignored) {}
                    refreshPackMenuUi();
                    applyImmersiveMode();
                })
                .setNeutralButton("Default", (d, which) -> {
                    packBaseUrl = DEFAULT_PACK_URL;
                    prefs.edit().putString("packBaseUrl", DEFAULT_PACK_URL).apply();
                    try { nativePackSetBaseUrl(DEFAULT_PACK_URL); } catch (UnsatisfiedLinkError ignored) {}
                    refreshPackMenuUi();
                    applyImmersiveMode();
                })
                .setNegativeButton("Cancel", (d, which) -> applyImmersiveMode())
                .show();
    }

    private void refreshPackMenuUi() {
        if (packMenuStatusText == null) return;
        String raw = "";
        try {
            raw = nativePackGetStats();
        } catch (UnsatisfiedLinkError ignored) {}
        if (raw == null || raw.isEmpty()) {
            packMenuStatusText.setText("Game Data: Local USRDIR");
            if (packActionRow != null) packActionRow.setVisibility(View.GONE);
            return;
        }
        String[] parts = raw.split("\\|", -1);
        if (parts.length < 8) return;
        try {
            boolean active = "1".equals(parts[0]);
            boolean offline = "1".equals(parts[1]);
            boolean dlAll = "1".equals(parts[2]);
            int cachedFiles = Integer.parseInt(parts[4]);
            int totalFiles = Integer.parseInt(parts[5]);
            long cachedBytes = Long.parseLong(parts[6]);
            long totalBytes = Long.parseLong(parts[7]);
            packRemoteActive = active;
            packDownloadingAll = dlAll;
            if (!active) {
                packMenuStatusText.setText("Game Data: Local USRDIR");
                if (packActionRow != null) packActionRow.setVisibility(View.GONE);
            } else {
                String tag = offline ? "Offline cache: " : "Cached: ";
                if (totalFiles > 0) {
                    packMenuStatusText.setText(tag + cachedFiles + "/" + totalFiles
                            + " (" + formatBytes(cachedBytes) + " / " + formatBytes(totalBytes) + ")");
                } else {
                    packMenuStatusText.setText(tag + formatBytes(cachedBytes));
                }
                if (packActionRow != null) packActionRow.setVisibility(View.VISIBLE);
                if (packDownloadAllBtn != null) {
                    if (totalFiles > 0 && cachedFiles >= totalFiles) {
                        packDownloadAllBtn.setText("All Cached (Offline Ready)");
                    } else if (dlAll) {
                        packDownloadAllBtn.setText("Pause Download");
                    } else {
                        packDownloadAllBtn.setText("Download All (Offline)");
                    }
                }
            }
        } catch (NumberFormatException ignored) {}
    }

    private void showCoopWaitOverlay() {
        if (waitBackdrop == null) return;
        waitStatusText.setTextColor(COL_TEXT);
        waitCancelBtn.setText("Cancel");
        if ("host_room".equals(coopLaunchMode)) {
            waitTitleText.setText("HOSTING CO-OP ROOM");
            waitCodeText.setText("......");
            waitCodeText.setVisibility(View.VISIBLE);
            waitCopyBtn.setVisibility(View.GONE);
            waitStatusText.setText("Creating room code...");
        } else if ("join_room".equals(coopLaunchMode)) {
            waitTitleText.setText("JOINING CO-OP ROOM");
            waitCodeText.setText(coopLaunchTarget);
            waitCodeText.setVisibility(View.VISIBLE);
            waitCopyBtn.setVisibility(View.GONE);
            waitStatusText.setText("Connecting to room " + coopLaunchTarget + "...");
        } else if ("host_udp".equals(coopLaunchMode)) {
            waitTitleText.setText("HOSTING LAN CO-OP");
            waitCodeText.setText(getLocalIpAddress() + ":" + coopLaunchTarget);
            waitCodeText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
            waitCodeText.setVisibility(View.VISIBLE);
            waitCopyBtn.setVisibility(View.GONE);
            waitStatusText.setText("Waiting for partner on LAN...");
        } else {
            waitTitleText.setText("JOINING LAN CO-OP");
            waitCodeText.setVisibility(View.GONE);
            waitCopyBtn.setVisibility(View.GONE);
            waitStatusText.setText("Connecting to " + coopLaunchTarget + "...");
        }
        waitBackdrop.setVisibility(View.VISIBLE);
    }

    private void openCoopModal() {
        if (touchView != null) touchView.resetInput();
        if (coopBackdrop != null) coopBackdrop.setVisibility(View.VISIBLE);
    }

    private void closeCoopModal() {
        if (coopBackdrop != null) coopBackdrop.setVisibility(View.GONE);
        applyImmersiveMode();
    }

    private void saveSignalInput() {
        if (coopSignalInput == null) return;
        String url = coopSignalInput.getText().toString().trim();
        if (url.isEmpty()) url = DEFAULT_SIGNAL_URL;
        coopSignalUrl = url;
        prefs.edit().putString("coopSignalUrl", url).apply();
    }

    private void relaunchWithCoop(String mode, String target) {
        SharedPreferences.Editor ed = prefs.edit();
        if (mode == null || mode.isEmpty()) {
            ed.remove("pendingCoopMode").remove("pendingCoopTarget");
        } else {
            ed.putString("pendingCoopMode", mode).putString("pendingCoopTarget", target != null ? target : "");
        }
        ed.commit();
        Intent i = new Intent(this, DotdActivity.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        startActivity(i);
        Process.killProcess(Process.myPid());
    }

    private static String getLocalIpAddress() {
        try {
            Enumeration<NetworkInterface> ifaces = NetworkInterface.getNetworkInterfaces();
            while (ifaces != null && ifaces.hasMoreElements()) {
                NetworkInterface nif = ifaces.nextElement();
                if (!nif.isUp() || nif.isLoopback()) continue;
                Enumeration<InetAddress> addrs = nif.getInetAddresses();
                while (addrs.hasMoreElements()) {
                    InetAddress addr = addrs.nextElement();
                    if (addr instanceof Inet4Address && !addr.isLoopbackAddress()) {
                        return addr.getHostAddress();
                    }
                }
            }
        } catch (Exception ignored) {}
        return "127.0.0.1";
    }

    private void addDivider(LinearLayout parent, int topDp, int botDp) {
        View divider = new View(this);
        divider.setBackgroundColor(Color.rgb(58, 45, 31));
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
        divLp.topMargin = dp(topDp);
        divLp.bottomMargin = dp(botDp);
        parent.addView(divider, divLp);
    }

    private TextView addCheckItem(LinearLayout parent, String label, Runnable onToggle) {
        LinearLayout item = new LinearLayout(this);
        item.setOrientation(LinearLayout.HORIZONTAL);
        item.setGravity(Gravity.CENTER);
        item.setPadding(dp(2), dp(5), dp(2), dp(5));
        item.setOnClickListener(v -> onToggle.run());

        TextView box = new TextView(this);
        box.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        box.setTypeface(Typeface.SANS_SERIF, Typeface.BOLD);
        box.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams boxLp = new LinearLayout.LayoutParams(dp(18), dp(18));
        boxLp.rightMargin = dp(6);
        item.addView(box, boxLp);

        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setTextColor(COL_TEXT);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        tv.setSingleLine(true);
        item.addView(tv);

        parent.addView(item, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        return box;
    }

    private TextView addStepperRow(LinearLayout parent, String label, int valueColor, Runnable onPrev, Runnable onNext) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(0, dp(4), 0, dp(4));

        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setTextColor(COL_TEXT);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        row.addView(tv, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        row.addView(makeStepBtn("<", onPrev));
        TextView val = new TextView(this);
        val.setTextColor(valueColor);
        val.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        val.setGravity(Gravity.CENTER);
        val.setWidth(dp(146));
        val.setSingleLine(true);
        row.addView(val);
        row.addView(makeStepBtn(">", onNext));

        parent.addView(row, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return val;
    }

    private TextView makeStepBtn(String text, Runnable action) {
        TextView b = new TextView(this);
        b.setText(text);
        b.setTextColor(COL_TEXT);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        b.setGravity(Gravity.CENTER);
        b.setBackground(webButtonBg());
        b.setOnClickListener(v -> action.run());
        b.setLayoutParams(new LinearLayout.LayoutParams(dp(32), dp(28)));
        return b;
    }

    private void styleCheck(TextView box, boolean checked) {
        if (box == null) return;
        box.setText(checked ? "\u2713" : "");
        box.setTextColor(Color.rgb(20, 14, 8));
        box.setBackground(boxBg(checked ? COL_CHECK_ON : COL_BTN_BOT, checked ? COL_GOLD : COL_BTN_BORDER, 2));
    }

    private void toggleMenu(boolean open) {
        if (menuBackdrop == null) return;
        if (open) {
            if (touchView != null) touchView.resetInput();
            try { physicalGamepads = nativeGetPhysicalGamepadCount(); } catch (UnsatisfiedLinkError ignored) {}
            try {
                int gpuMax = nativeGetMaxMsaaSamples();
                if (gpuMax > 0 && gpuMax != maxMsaa) {
                    AaOption cur = aaOptions.isEmpty() ? new AaOption(0, false, "Off") : aaOptions.get(aaIndex);
                    maxMsaa = gpuMax;
                    rebuildAaOptions(cur.msaa, cur.fxaa);
                }
            } catch (UnsatisfiedLinkError ignored) {}
            refreshMenuLabels();
            menuBackdrop.setVisibility(View.VISIBLE);
        } else {
            menuBackdrop.setVisibility(View.GONE);
            applyImmersiveMode();
        }
    }

    private void stepResolution(int delta) {
        if (resOptions.isEmpty()) return;
        resIndex = (resIndex + delta + resOptions.size()) % resOptions.size();
        ResOption opt = resOptions.get(resIndex);
        prefs.edit().putInt("resHeight", opt.h).apply();
        try { nativeSetResolution(opt.w, opt.h); } catch (UnsatisfiedLinkError ignored) {}
        refreshMenuLabels();
    }

    private void toggleCap60() {
        cap60 = !cap60;
        prefs.edit().putBoolean("cap60", cap60).apply();
        try { nativeSetFps(cap60 ? 60 : 0); } catch (UnsatisfiedLinkError ignored) {}
        applySurfaceFrameRate();
        refreshMenuLabels();
    }

    private void stepAa(int delta) {
        if (aaOptions.isEmpty()) return;
        aaIndex = (aaIndex + delta + aaOptions.size()) % aaOptions.size();
        AaOption opt = aaOptions.get(aaIndex);
        prefs.edit().putInt("aaMsaa", opt.msaa).putBoolean("aaFxaa", opt.fxaa).apply();
        try { nativeSetAntialiasing(opt.msaa, opt.fxaa); } catch (UnsatisfiedLinkError ignored) {}
        refreshMenuLabels();
    }

    private void toggleVsync() {
        vsync = !vsync;
        prefs.edit().putBoolean("vsync", vsync).apply();
        try { nativeSetVsync(vsync); } catch (UnsatisfiedLinkError ignored) {}
        refreshMenuLabels();
    }

    private void toggleShowFps() {
        showFps = !showFps;
        prefs.edit().putBoolean("showFps", showFps).apply();
        if (!coopLaunchMode.isEmpty() || coopActive) {
            try { nativeSetShowFps(false); } catch (UnsatisfiedLinkError ignored) {}
            if (coopPillText != null && coopActive) {
                coopPillText.setVisibility(showFps ? View.VISIBLE : View.GONE);
            }
        } else {
            try { nativeSetShowFps(showFps); } catch (UnsatisfiedLinkError ignored) {}
        }
        refreshMenuLabels();
    }

    private void toggleCoopMaxFps() {
        coopMaxFps = (coopMaxFps == 60) ? 120 : 60;
        prefs.edit().putInt("coopMaxFps", coopMaxFps).apply();
        refreshCoopAdvLabels();
    }

    private void stepCoopDelay(int delta) {
        coopDelay = Math.max(2, Math.min(8, coopDelay + delta));
        prefs.edit().putInt("coopDelay", coopDelay).apply();
        refreshCoopAdvLabels();
    }

    private void refreshCoopAdvLabels() {
        if (coopMaxFpsValueText != null) {
            coopMaxFpsValueText.setText(coopMaxFps + " fps");
        }
        if (coopDelayValueText != null) {
            coopDelayValueText.setText(coopDelay + " frames");
        }
    }

    private void stepTouchMode(int delta) {
        touchMode = (touchMode + delta + 3) % 3;
        prefs.edit().putInt("touchMode", touchMode).apply();
        updateTouchVisibility();
        refreshMenuLabels();
    }

    private void refreshMenuLabels() {
        if (resValueText != null && !resOptions.isEmpty()) {
            resValueText.setText(resOptions.get(resIndex).label);
        }
        styleCheck(fpsValueText, cap60);
        styleCheck(vsyncValueText, vsync);
        if (aaValueText != null && !aaOptions.isEmpty()) {
            aaValueText.setText(aaOptions.get(aaIndex).label);
        }
        styleCheck(showFpsValueText, showFps);
        if (touchValueText != null) {
            String[] modes = new String[] { "Auto", "On", "Off" };
            touchValueText.setText(modes[touchMode]);
        }
        refreshPackMenuUi();
    }

    // Allows passing DOTD_* switches from adb:
    //   adb shell am start -n com.dotd.game/.DotdActivity --es env "DOTD_GPU_PROF=20;DOTD_GFX_STATS=600"
    private static void applyIntentEnv(Intent intent) {
        if (intent == null) return;
        String env = intent.getStringExtra("env");
        if (env == null || env.isEmpty()) return;
        for (String pair : env.split(";")) {
            int eq = pair.indexOf('=');
            if (eq <= 0) continue;
            String k = pair.substring(0, eq).trim();
            String v = pair.substring(eq + 1).trim();
            if (k.isEmpty()) continue;
            try {
                Os.setenv(k, v, true);
                Log.i(TAG, "intent env: " + k + "=" + v);
            } catch (Exception e) {
                Log.w(TAG, "failed to set env " + k + ": " + e);
            }
        }
    }

    @Override
    protected String[] getArguments() {
        List<String> out = new ArrayList<>();
        if (!resOptions.isEmpty()) {
            ResOption opt = resOptions.get(resIndex);
            out.add("--resolution");
            out.add(opt.w + "x" + opt.h);
        }
        out.add("--fps");
        out.add(cap60 ? "60" : "0");
        if (!vsync) out.add("--novsync");
        out.add("--show-fps");
        // In co-op, the top-right co-op pill (P1 | P2 | ms) replaces the single internal FPS readout.
        out.add((showFps && coopLaunchMode.isEmpty()) ? "1" : "0");
        if (!aaOptions.isEmpty()) {
            AaOption opt = aaOptions.get(aaIndex);
            if (opt.msaa > 0) {
                out.add("--msaa");
                out.add(String.valueOf(opt.msaa));
            }
            if (opt.fxaa) {
                out.add("--fxaa");
                out.add("1");
            }
        }

        // Co-op session launch flags (one-shot, consumed on startup)
        final String hostFpsArg = (coopMaxFps >= 120) ? "auto120" : "auto60";
        if ("host_room".equals(coopLaunchMode)) {
            out.add("--coop-host-room");
            out.add("--coop-signal");
            out.add(coopSignalUrl);
            out.add("--coop-fps");
            out.add(hostFpsArg);
            out.add("--coop-delay");
            out.add(String.valueOf(coopDelay));
        } else if ("join_room".equals(coopLaunchMode) && !coopLaunchTarget.isEmpty()) {
            out.add("--coop-join-room");
            out.add(coopLaunchTarget);
            out.add("--coop-signal");
            out.add(coopSignalUrl);
        } else if ("host_udp".equals(coopLaunchMode)) {
            out.add("--coop-host");
            out.add(coopLaunchTarget.isEmpty() ? "7777" : coopLaunchTarget);
            out.add("--coop-fps");
            out.add(hostFpsArg);
            out.add("--coop-delay");
            out.add(String.valueOf(coopDelay));
        } else if ("join_udp".equals(coopLaunchMode) && !coopLaunchTarget.isEmpty()) {
            out.add("--coop-join");
            out.add(coopLaunchTarget);
        }

        Intent intent = getIntent();
        if (intent != null) {
            String raw = intent.getStringExtra("args");
            if (raw != null && !raw.trim().isEmpty()) {
                StringBuilder cur = new StringBuilder();
                boolean inQuotes = false;
                for (int i = 0; i < raw.length(); ++i) {
                    char c = raw.charAt(i);
                    if (c == '"') {
                        inQuotes = !inQuotes;
                    } else if (!inQuotes && Character.isWhitespace(c)) {
                        if (cur.length() > 0) {
                            out.add(cur.toString());
                            cur.setLength(0);
                        }
                    } else {
                        cur.append(c);
                    }
                }
                if (cur.length() > 0) out.add(cur.toString());
            }
        }
        return out.toArray(new String[0]);
    }

    // Called via JNI from platform/net/webrtc_transport.cpp for Room Code HTTPS signaling.
    // Returns "<httpStatus>\n<body>", or null on transport error.
    public static String httpJsonRequest(String method, String fullUrl, String reqBody) {
        HttpURLConnection conn = null;
        try {
            URL url = new URL(fullUrl);
            conn = (HttpURLConnection) url.openConnection();
            conn.setRequestMethod(method);
            conn.setConnectTimeout(5000);
            conn.setReadTimeout(5000);
            conn.setRequestProperty("User-Agent", "DotD-Coop/1.0");
            if (reqBody != null && !reqBody.isEmpty()) {
                conn.setDoOutput(true);
                conn.setRequestProperty("Content-Type", "application/json");
                byte[] bytes = reqBody.getBytes(StandardCharsets.UTF_8);
                conn.setFixedLengthStreamingMode(bytes.length);
                try (OutputStream os = conn.getOutputStream()) {
                    os.write(bytes);
                }
            }
            int status = conn.getResponseCode();
            InputStream is = (status >= 200 && status < 400) ? conn.getInputStream() : conn.getErrorStream();
            String body = "";
            if (is != null) {
                ByteArrayOutputStream baos = new ByteArrayOutputStream();
                byte[] buf = new byte[4096];
                int n;
                int total = 0;
                while ((n = is.read(buf)) > 0 && total < 65536) {
                    int take = Math.min(n, 65536 - total);
                    baos.write(buf, 0, take);
                    total += take;
                }
                is.close();
                body = baos.toString("UTF-8");
            }
            return status + "\n" + body;
        } catch (Exception e) {
            Log.w(TAG, "httpJsonRequest failed: " + e);
            return null;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
