package husk;

import android.graphics.*;
import android.os.Handler;
import android.os.Looper;
import android.view.*;
import java.util.ArrayList;

/**
 * A window's root, as ViewRootImpl: it lays out its view tree to the window's size, and with the other windows draws it into the
 * screen's one bitmap, which the render thread puts over the app's GL (husk.Gfx.present). Touches go to the topmost window that takes
 * them, keys to the topmost focusable one. Everything here runs on the main thread.
 */
public final class ViewRoot implements ViewParent {
    private static final ArrayList<ViewRoot> sRoots = new ArrayList<>();
    private static Bitmap sScreen;
    private static Canvas sCanvas;
    private static boolean sScheduled, sPresentedAny;
    private static Handler sMain;
    private static int sNextViewId = 0x00100000;
    private static int[] sInsets = { 0, 0, 0, 0 };     /* left, top, right, bottom: the notch / status bar and home indicator areas */
    private static int sImeBottom;
    private static ViewRoot sTouchTarget;

    final View mView;
    WindowManager.LayoutParams mLp;
    private int mX, mY, mW, mH;
    private boolean mDumpTimer;
    private boolean mLayoutRequested = true, mFirst = true, mRemoved, mHasFocus = true, mInLayout, mInsetsDirty = true;
    private View mFocused;
    private final ViewTreeObserver mObserver = new ViewTreeObserver();
    private final android.os.IBinder mToken = new android.os.Binder();
    private WindowInsets mWindowInsets;
    private int mSystemUi;
    private final KeyEvent.DispatcherState mKeyState = new KeyEvent.DispatcherState();
    private WindowInsetsController mInsetsController;

    private ViewRoot(View v, WindowManager.LayoutParams lp) { mView = v; mLp = new WindowManager.LayoutParams(); mLp.copyFrom(lp); }

    public static Handler mainHandler() { if (sMain == null) sMain = new Handler(Looper.getMainLooper()); return sMain; }
    public static synchronized int nextViewId() { return sNextViewId++; }
    public static ViewRoot of(View v) { for (ViewRoot r : sRoots) if (r.mView == v) return r; return null; }
    public static ArrayList<ViewRoot> roots() { return sRoots; }
    public View getView() { return mView; }

    /** A new window on top of the others. */
    public static ViewRoot add(View v, WindowManager.LayoutParams lp) {
        ViewRoot r = new ViewRoot(v, lp);
        // An activity's own window goes under the windows it already opened (a dialog shown from onCreate is added before the
        // activity's window, which comes after onResume): on Android a dialog stays above the activity it belongs to.
        int at = sRoots.size();
        android.app.Activity owner = lp != null && lp.type == WindowManager.LayoutParams.TYPE_BASE_APPLICATION ? activityOf(v.getContext()) : null;
        if (owner != null) for (int i = 0; i < sRoots.size(); i++) if (activityOf(sRoots.get(i).mView.getContext()) == owner) { at = i; break; }
        boolean under = at < sRoots.size();
        sRoots.add(at, r);
        if (under) for (int i = at + 1; i < sRoots.size(); i++) if (sRoots.get(i).focusable()) { r.mHasFocus = false; break; }
        if (v.getLayoutParams() == null) v.setLayoutParams(r.mLp);
        r.attach();
        android.webkit.WebView.huskWindowsChanged();
        if (r.mHasFocus) for (ViewRoot o : sRoots) if (o != r && o.mHasFocus && r.focusable()) { o.mHasFocus = false; o.mView.dispatchWindowFocusChanged(false); o.mObserver.huskWindowFocus(false); }
        scheduleFrame();
        return r;
    }
    /* the app draws with GL: Husk's EGL surface is the whole screen and the renderer's viewport starts at its corner, so the app's
       window has the whole screen too -- inset, its views (and touches) sat off the picture by the notch and the home indicator */
    private static boolean sGLScreen;
    public static void huskGLReset() { sGLScreen = false; }
    public static void huskGLTakesScreen() {
        if (sGLScreen) return;
        sGLScreen = true;
        for (ViewRoot v : sRoots) v.requestApplyInsets();
    }
    private WindowInsets computeInsets() {
        boolean full = mLp.type == WindowManager.LayoutParams.TYPE_BASE_APPLICATION || mLp.type == WindowManager.LayoutParams.TYPE_APPLICATION;
        if (!full) return WindowInsets.huskOf(0, 0, 0, 0, Math.max(0, sImeBottom - (screenH() - mY - mH)), null);
        if (sGLScreen) return WindowInsets.huskOf(0, 0, 0, 0, sImeBottom, cutout());
        if (!barsHidden()) {
            // bars showing: the top is the status bar, the bottom the home indicator, the sides only the notch and the screen's
            // corners -- a cutout, which a window that lays out into it (short edges, always) covers. A fullscreen window (no status
            // bar) is a game's: on iOS it draws under the home indicator too, so it gets the whole screen from the first layout
            // (games that size themselves once, as PvZ does, otherwise keep the smaller size after hiding the bars)
            WindowManager.LayoutParams wa = windowAttrs();
            int mode = wa.layoutInDisplayCutoutMode;
            boolean into = mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES || mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            boolean fs = (wa.flags & WindowManager.LayoutParams.FLAG_FULLSCREEN) != 0;
            if (!into && !fs) return screenInsets();
            return WindowInsets.huskOf(into ? 0 : sInsets[0], sInsets[1], into ? 0 : sInsets[2], fs ? 0 : sInsets[3], sImeBottom, cutout());
        }
        // bars hidden (immersive): no bar insets; what is left is the cutout, unless the window lays out into it (short edges, always),
        // in which case the app gets the whole screen and keeps its UI clear of the notch itself (getDisplayCutout)
        DisplayCutout c = cutout();
        int mode = windowAttrs().layoutInDisplayCutoutMode;
        boolean into = mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES || mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        if (into || c == null) return WindowInsets.huskOf(0, 0, 0, 0, sImeBottom, c);
        return WindowInsets.huskOf(c.getSafeInsetLeft(), c.getSafeInsetTop(), c.getSafeInsetRight(), 0, sImeBottom, c);
    }
    /** The window's attributes as the app last set them (an activity may change getWindow().getAttributes() in place). */
    private WindowManager.LayoutParams windowAttrs() {
        if (mView instanceof DecorView) return ((DecorView) mView).getWindowHusk().getAttributes();
        return mLp;
    }
    /** The app hid the status and navigation bars (WindowInsetsController.hide, or the old immersive flags). */
    private boolean barsHidden() {
        int ui = mSystemUi | mView.getSystemUiVisibility() | windowAttrs().systemUiVisibility;
        return mBarsHidden || (ui & (View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION)) == (View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION);
    }
    private boolean mBarsHidden;
    private int mSysUiTold = -1;
    /** As ViewRootImpl: the window's views hear the bars' visibility when it is first laid out and whenever it changes
     *  (OnSystemUiVisibilityChangeListener; games re-hide the bars from it). */
    private void tellSystemUi() {
        int v = barsHidden() ? View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION : 0;
        if (v == mSysUiTold || mRemoved) return;
        mSysUiTold = v;
        mainHandler().post(() -> { if (!mRemoved) mView.dispatchSystemUiVisibilityChanged(v); });
    }
    private void attach() {
        // as ViewRootImpl: the window's insets are known by the time its views hear they are attached (getRootWindowInsets)
        if (mWindowInsets == null) mWindowInsets = computeInsets();
        mView.huskAttach(this);
        mObserver.huskAttached(true);
    }
    public void remove() {
        if (mRemoved) return;
        mRemoved = true;
        boolean hadFocus = mHasFocus;
        sRoots.remove(this);
        if (sTouchTarget == this) sTouchTarget = null;
        mView.huskDetach();
        android.webkit.WebView.huskWindowsChanged();
        mObserver.huskAttached(false);
        if (hadFocus) {
            for (int i = sRoots.size() - 1; i >= 0; i--) {
                ViewRoot o = sRoots.get(i);
                if (o.focusable()) { if (!o.mHasFocus) { o.mHasFocus = true; o.mView.dispatchWindowFocusChanged(true); o.mObserver.huskWindowFocus(true); } break; }
            }
        }
        scheduleFrame();
    }
    public void setLayoutParams(WindowManager.LayoutParams lp) { mLp.copyFrom(lp); mView.setLayoutParams(mLp); mLayoutRequested = true; scheduleFrame(); }
    public WindowManager.LayoutParams layoutParams() { return mLp; }
    private boolean focusable() { return (mLp.flags & WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE) == 0; }

    // ---- what views ask of their root
    public ViewTreeObserver observer() { return mObserver; }
    public Handler handler() { return mainHandler(); }
    public android.os.IBinder token() { return mToken; }
    public View focused() { return mFocused; }
    public void setFocused(View v) {
        View old = mFocused;
        mFocused = v;
        if (old != v) InputMethods.focusChanged(old, v);
    }
    public boolean hasWindowFocus() { return mHasFocus; }
    public boolean isInLayout() { return mInLayout; }
    public int width() { return mW; }
    public int height() { return mH; }
    public int windowX() { return mX; }
    public int windowY() { return mY; }
    public KeyEvent.DispatcherState keyDispatcherState() { return mKeyState; }
    public void keepScreenOn(boolean on) {}
    public void invalidate() { scheduleFrame(); }
    public void invalidateFromAnyThread() { if (Looper.myLooper() == Looper.getMainLooper()) scheduleFrame(); else mainHandler().post(ViewRoot::scheduleFrame); }
    public void requestLayout() { mLayoutRequested = true; scheduleFrame(); }
    public void requestApplyInsets() { mInsetsDirty = true; mLayoutRequested = true; scheduleFrame(); }
    public WindowInsets insets() { return mWindowInsets; }
    public int systemUi() { return mSystemUi; }
    public void systemUiChanged(int v) { mSystemUi = v; requestApplyInsets(); if (mSysUiTold >= 0) tellSystemUi(); }
    public void visibleDisplayFrame(Rect r) { r.set(sInsets[0], sInsets[1], screenW() - sInsets[2], screenH() - Math.max(sInsets[3], sImeBottom)); }
    public WindowInsetsController insetsController() {
        if (mInsetsController == null) mInsetsController = new WindowInsetsController() {
            int appearance, behavior;
            public void show(int types) {
                if ((types & WindowInsets.Type.ime()) != 0 && mFocused != null) InputMethods.show(mFocused);
                if ((types & WindowInsets.Type.systemBars()) != 0 && mBarsHidden) { mBarsHidden = false; requestApplyInsets(); }
            }
            public void hide(int types) {
                if ((types & WindowInsets.Type.ime()) != 0) InputMethods.hide();
                if ((types & WindowInsets.Type.systemBars()) != 0 && !mBarsHidden) { mBarsHidden = true; requestApplyInsets(); }
            }
            public void setSystemBarsAppearance(int a, int mask) { appearance = (appearance & ~mask) | (a & mask); }
            public int getSystemBarsAppearance() { return appearance; }
            public void setSystemBarsBehavior(int b) { behavior = b; }
            public int getSystemBarsBehavior() { return behavior; }
        };
        return mInsetsController;
    }

    // ---- insets from the host
    /** The screen's insets in pixels (Husk's host tells them), and the keyboard's height. */
    public static void setInsets(int l, int t, int r, int b) { sInsets = new int[] { l, t, r, b }; for (ViewRoot v : sRoots) v.requestApplyInsets(); }
    public static void setImeHeight(int h) { if (h != sImeBottom) { sImeBottom = h; for (ViewRoot v : sRoots) v.requestApplyInsets(); } }
    public static int imeHeight() { return sImeBottom; }
    public static int[] screenInsetsHusk() { return sInsets; }
    public static WindowInsets screenInsets() { return WindowInsets.huskOf(sInsets[0], sInsets[1], sInsets[2], sInsets[3], sImeBottom, cutout()); }
    /** The notch and the screen's rounded corners: the host's safe area on the sides and top (the bottom is the home indicator, a bar). */
    public static DisplayCutout cutout() {
        return sInsets[0] > 0 || sInsets[1] > 0 || sInsets[2] > 0 ? new DisplayCutout(new Rect(sInsets[0], sInsets[1], sInsets[2], 0), null) : null;
    }
    static int screenW() { return Native.screenWidth(); }
    static int screenH() { return Native.screenHeight(); }

    // ---- the frame
    public static void scheduleFrame() {
        if (sScheduled) return;
        sScheduled = true;
        Choreographer.getMainThreadInstance().postCallback(Choreographer.CALLBACK_TRAVERSAL, ViewRoot::doFrame, null);
    }
    private static void doFrame() {
        sScheduled = false;
        long t0 = System.nanoTime(), g0 = Gfx.frameNanos(0), c0 = Gfx.frameNanos(1);
        ArrayList<ViewRoot> roots = new ArrayList<>(sRoots);
        for (ViewRoot r : roots) if (!r.mRemoved) try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) { r.performLayout(); }
        long t1 = System.nanoTime(), g1 = Gfx.frameNanos(0);
        for (ViewRoot r : roots) if (!r.mRemoved) try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) { if (r.mObserver.dispatchOnPreDraw()) scheduleFrame(); }
        long t2 = System.nanoTime(), g2 = Gfx.frameNanos(0);
        sPresentNs = 0;
        drawAll(roots);
        for (ViewRoot r : roots) if (!r.mRemoved) try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) { r.mObserver.dispatchOnDraw(); }
        long t3 = System.nanoTime(), g3 = Gfx.frameNanos(0), c3 = Gfx.frameNanos(1);
        frameStats(t0, t1 - t0, g1 - g0, t2 - t1, g2 - g1, t3 - t2, g3 - g2, c3 - c0);
    }

    /* ---- the frame-time log: every 2 s, where the main thread's time went per frame (layout, pre-draw listeners, drawing --
       split into the app's Java and Husk's native drawing -- and handing the screen over), what it did between frames, and the
       render thread's upload and swap. Java time is the interpreter running the app's code; native time is Husk's renderer. */
    private static long sPresentNs;
    private static long sWin0, sCpuWin0, sUp0, sSwap0;
    private static long sN, sLay, sLayG, sPre, sPreG, sDraw, sDrawG, sPres, sFrameCpu, sWorst;
    private static void frameStats(long t0, long lay, long layG, long pre, long preG, long draw, long drawG, long cpu) {
        long now = System.nanoTime();
        if (sWin0 == 0) {
            sWin0 = t0; sCpuWin0 = Gfx.frameNanos(1); sUp0 = Gfx.frameNanos(2); sSwap0 = Gfx.frameNanos(3);
            return;
        }
        sN++; sLay += lay; sLayG += layG; sPre += pre; sPreG += preG; sDraw += draw; sDrawG += drawG; sPres += sPresentNs; sFrameCpu += cpu;
        long f = lay + pre + draw; if (f > sWorst) sWorst = f;
        long win = now - sWin0;
        if (win < 2_000_000_000L) return;
        long cpuAll = Gfx.frameNanos(1) - sCpuWin0, up = Gfx.frameNanos(2) - sUp0, sw = Gfx.frameNanos(3) - sSwap0;
        double n = sN, ms = 1e6;
        double secs = win / 1e9;
        long between = cpuAll - sFrameCpu;
        android.util.Log.i("FrameTime", String.format(java.util.Locale.ROOT,
            "%.1f fps | per frame ms: layout %.1f (native %.1f), pre-draw %.1f (native %.1f), draw %.1f (app java %.1f, native drawing %.1f, screen hand-over %.1f), worst frame %.1f"
            + " | main thread between frames %.0f ms/s busy | render thread per frame ms: screen upload %.1f, draw+swap %.1f",
            n / secs, sLay / n / ms, sLayG / n / ms, sPre / n / ms, sPreG / n / ms, sDraw / n / ms, (sDraw - sDrawG) / n / ms, (sDrawG - sPres) / n / ms, sPres / n / ms,
            sWorst / ms, between / secs / ms, up / n / ms, sw / n / ms));
        sWin0 = now; sCpuWin0 = Gfx.frameNanos(1); sUp0 = Gfx.frameNanos(2); sSwap0 = Gfx.frameNanos(3);
        sN = sLay = sLayG = sPre = sPreG = sDraw = sDrawG = sPres = sFrameCpu = sWorst = 0;
    }
    private static Boolean sDump;
    private static int sDialogDumps;
    private long mLastDump;
    /** TL_VIEW_DUMP: the window's views, with their frames, to the log (every 3 s while it lays out). */
    private static void dump(View v, int depth) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < depth; i++) b.append("  ");
        b.append(v.getClass().getName()).append(' ').append(v.getLeft()).append(',').append(v.getTop()).append(' ').append(v.getWidth()).append('x').append(v.getHeight());
        if (v.getVisibility() != View.VISIBLE) b.append(v.getVisibility() == View.GONE ? " GONE" : " INVISIBLE");
        if (v.getAlpha() != 1f) b.append(" a=").append(v.getAlpha());
        if (v.getTranslationY() != 0f || v.getTranslationX() != 0f) b.append(" t=").append(v.getTranslationX()).append(',').append(v.getTranslationY());
        if (v.getScrollY() != 0 || v.getScrollX() != 0) b.append(" scroll=").append(v.getScrollX()).append(',').append(v.getScrollY());
        if (v.getPaddingTop() != 0 || v.getPaddingBottom() != 0) b.append(" pad=").append(v.getPaddingLeft()).append(',').append(v.getPaddingTop()).append(',').append(v.getPaddingRight()).append(',').append(v.getPaddingBottom());
        if (v.getLayerType() != View.LAYER_TYPE_NONE) b.append(" layer=").append(v.getLayerType());
        if (v.getId() != View.NO_ID) b.append(" #").append(Integer.toHexString(v.getId()));
        if (v instanceof android.widget.TextView) {
            CharSequence tx = ((android.widget.TextView) v).getText();
            StringBuilder e = new StringBuilder();
            for (int i = 0; tx != null && i < tx.length(); i++) { char ch = tx.charAt(i); if (ch < 32 || ch > 126) e.append(String.format("\\u%04x", (int) ch)); else e.append(ch); }
            b.append(" \"").append(e).append('"');
            if (tx instanceof android.text.Spanned) for (Object sp : ((android.text.Spanned) tx).getSpans(0, tx.length(), Object.class)) {
                b.append(" span=").append(sp.getClass().getName());
                if (sp instanceof android.text.style.DynamicDrawableSpan) { android.graphics.drawable.Drawable dd = ((android.text.style.DynamicDrawableSpan) sp).getDrawable(); b.append('(').append(dd == null ? "null" : dd.getClass().getName() + " " + dd.getBounds() + " cf=" + dd.getColorFilter()).append(')'); }
            }
            android.text.TextPaint tp = ((android.widget.TextView) v).getPaint();
            b.append(" color=").append(Integer.toHexString(tp.getColor())).append(tp.getShader() != null ? " shader=" + tp.getShader().getClass().getSimpleName() : "")
             .append(tp.getXfermode() != null ? " xfer" : "").append(tp.getColorFilter() != null ? " cf" : "").append(tp.getMaskFilter() != null ? " mask" : "");
        }
        android.graphics.drawable.Drawable bg = v.getBackground();
        if (bg instanceof android.graphics.drawable.InsetDrawable && ((android.graphics.drawable.InsetDrawable) bg).getDrawable() != null) {
            b.append(" bg=Inset(");
            bg = ((android.graphics.drawable.InsetDrawable) bg).getDrawable();
        }
        if (bg != null) {
            b.append(" bg=").append(bg.getClass().getSimpleName());
            if (bg instanceof android.graphics.drawable.ColorDrawable) b.append('#').append(Integer.toHexString(((android.graphics.drawable.ColorDrawable) bg).getColor()));
            if (bg instanceof android.graphics.drawable.GradientDrawable && ((android.graphics.drawable.GradientDrawable) bg).getColor() != null) b.append(((android.graphics.drawable.GradientDrawable) bg).getColor());
            b.append(" alpha=").append(bg.getAlpha());
            if (v.getBackgroundTintList() != null) b.append(" tint=").append(v.getBackgroundTintList());
        }
        android.view.ViewGroup.LayoutParams lp = v.getLayoutParams();
        if (lp != null) {
            b.append(" lp=").append(lp.getClass().getSimpleName()).append('(').append(lp.width).append(',').append(lp.height).append(')');
            for (String f : new String[] { "topToTop", "topToBottom", "bottomToBottom", "leftToLeft", "startToStart", "endToEnd", "rightToRight", "horizontalBias", "dimensionRatio" }) {
                try { java.lang.reflect.Field fl = lp.getClass().getField(f); Object o = fl.get(lp); if (o != null && !"-1".equals(String.valueOf(o)) && !"0.5".equals(String.valueOf(o))) b.append(' ').append(f).append('=').append(o); } catch (Exception e) {}
            }
        }
        android.util.Log.d("ViewDump", b.toString());
        if (v instanceof android.view.ViewGroup) { android.view.ViewGroup g = (android.view.ViewGroup) v; for (int i = 0; i < g.getChildCount(); i++) dump(g.getChildAt(i), depth + 1); }
    }
    private void performLayout() {
        int sw = screenW(), sh = screenH();
        if (mInsetsDirty || mFirst) {
            mInsetsDirty = false;
            mWindowInsets = computeInsets();
            mView.dispatchApplyWindowInsets(mWindowInsets);
            mLayoutRequested = true;
            if (mSysUiTold >= 0) tellSystemUi();
        }
        if (!mLayoutRequested && !mView.isLayoutRequested()) return;
        mLayoutRequested = false;
        mInLayout = true;
        try {
            for (int loop = 0; loop < 3; loop++) {
                int ws, hs;
                int lw = mLp.width, lh = mLp.height;
                int maxW = sw, maxH = sh;
                if (lw == ViewGroup.LayoutParams.MATCH_PARENT) ws = View.MeasureSpec.makeMeasureSpec(maxW, View.MeasureSpec.EXACTLY);
                else if (lw == ViewGroup.LayoutParams.WRAP_CONTENT) ws = View.MeasureSpec.makeMeasureSpec(maxW, View.MeasureSpec.AT_MOST);
                else ws = View.MeasureSpec.makeMeasureSpec(lw, View.MeasureSpec.EXACTLY);
                if (lh == ViewGroup.LayoutParams.MATCH_PARENT) hs = View.MeasureSpec.makeMeasureSpec(maxH, View.MeasureSpec.EXACTLY);
                else if (lh == ViewGroup.LayoutParams.WRAP_CONTENT) hs = View.MeasureSpec.makeMeasureSpec(maxH, View.MeasureSpec.AT_MOST);
                else hs = View.MeasureSpec.makeMeasureSpec(lh, View.MeasureSpec.EXACTLY);
                mView.measure(ws, hs);
                int w = mView.getMeasuredWidth(), h = mView.getMeasuredHeight();
                // where the window goes: gravity and offsets for windows that do not fill the screen (dialogs, popups, toasts)
                int g = mLp.gravity;
                Rect out = new Rect();
                if (g == 0 && (lw != ViewGroup.LayoutParams.MATCH_PARENT || lh != ViewGroup.LayoutParams.MATCH_PARENT)) g = Gravity.TOP | Gravity.LEFT;
                if (g == 0) out.set(0, 0, w, h);
                else {
                    Rect area = new Rect(0, 0, sw, sh);
                    if (mLp.type >= 1000 || (mLp.flags & WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS) == 0 && mLp.type != WindowManager.LayoutParams.TYPE_BASE_APPLICATION)
                        area.set(sInsets[0], sInsets[1], sw - sInsets[2], sh - Math.max(sInsets[3], sImeBottom));
                    Gravity.apply(g, w, h, area, mLp.x, mLp.y, out);
                }
                mX = out.left; mY = out.top; mW = w; mH = h;
                mView.layout(0, 0, w, h);
                if (!mLayoutRequested && !mView.isLayoutRequested()) break;
                mLayoutRequested = false;
            }
        } finally { mInLayout = false; }
        if (mLayoutRequested || mView.isLayoutRequested()) scheduleFrame();
        mObserver.dispatchOnGlobalLayout();
        if (sDump == null) sDump = System.getenv("TL_VIEW_DUMP") != null;
        if (sDump) {
            long now = android.os.SystemClock.uptimeMillis();
            if (now - mLastDump > 3000) { mLastDump = now; dump(mView, 0); }
            if (!mDumpTimer) {                  /* and again every 4 s, laid out again or not: a window that never relayouts shows why */
                mDumpTimer = true;
                final Runnable[] again = new Runnable[1];
                again[0] = () -> { if (mRemoved) return; android.util.Log.d("ViewDump", "---- " + mView.getClass().getName() + " (timer; layout requested " + mView.isLayoutRequested() + ")"); dump(mView, 0); mainHandler().postDelayed(again[0], 4000); };
                mainHandler().postDelayed(again[0], 4000);
            }
        }
        if (mFirst && mLp.type != WindowManager.LayoutParams.TYPE_BASE_APPLICATION && !sDump && sDialogDumps < 6) {
            /* diagnostics: a dialog/sheet window's tree, a moment after it opens, so a blank or runaway dialog shows why */
            sDialogDumps++;
            mainHandler().postDelayed(() -> { if (mRemoved) return; android.util.Log.d("ViewDump", "---- dialog window " + mView.getClass().getName() + " lp=" + mLp.width + "x" + mLp.height + " at " + mX + "," + mY + " " + mW + "x" + mH + " screen " + screenW() + "x" + screenH()); dump(mView, 0); }, 1500);
        }
        if (mFirst) {
            mFirst = false;
            tellSystemUi();
            if (mHasFocus) { mView.dispatchWindowFocusChanged(true); mObserver.huskWindowFocus(true); }
            if (mView.findFocus() == null && mView instanceof ViewGroup) { /* the first focusable view takes focus when it asks; nothing forced */ }
        }
    }
    /* The screen is drawn from a recording of the frame, on every core at once (Gfx.cvFrameBegin/End). Now and then the frame
       is also drawn the plain way into a second bitmap and the two are compared: if the recorded one comes out different twice
       running, the screen goes back to being drawn the plain way, and the log says so. */
    private static boolean sBands = !"0".equals(System.getenv("TL_DRAW_BANDS"));
    private static int sFrameNo, sBadChecks;
    private static Bitmap sCheck;
    private static Canvas sCheckCanvas;
    private static void drawAll(ArrayList<ViewRoot> roots) {
        int sw = screenW(), sh = screenH();
        if (sScreen == null || sScreen.getWidth() != sw || sScreen.getHeight() != sh) {
            if (sCanvas != null) sCanvas.huskRelease();
            sScreen = Bitmap.createBitmap(sw, sh, Bitmap.Config.ARGB_8888);
            sCanvas = new Canvas(sScreen);
            sCanvas.huskSetHardwareAccelerated(true);
        }
        int n = ++sFrameNo;
        boolean check = sBands && (n == 5 || n == 20 || n == 60 || n % 120 == 0);
        if (check) {
            if (sCheck == null || sCheck.getWidth() != sw || sCheck.getHeight() != sh) {
                if (sCheckCanvas != null) sCheckCanvas.huskRelease();
                sCheck = Bitmap.createBitmap(sw, sh, Bitmap.Config.ARGB_8888);
                sCheckCanvas = new Canvas(sCheck);
                sCheckCanvas.huskSetHardwareAccelerated(true);
            }
            sCheck.eraseColor(0);
            drawWindows(roots, sCheckCanvas, sw, sh);
        }
        sScreen.eraseColor(0);
        int gen = sScreen.getGenerationId();
        boolean drew;
        long cv = sCanvas.huskNative();
        if (sBands) Gfx.cvFrameBegin(cv);   // the frame is kept, then drawn on every core (cvFrameEnd)
        try {
            drew = drawWindows(roots, sCanvas, sw, sh);
        } finally {
            if (sBands) Gfx.cvFrameEnd(cv);
        }
        if (check) {
            int diff = Gfx.bmDiff(sScreen.huskNative(), sCheck.huskNative());
            boolean bad = diff > sw * sh / 100;
            sBadChecks = bad ? sBadChecks + 1 : 0;
            android.util.Log.d("DrawCheck", "frame " + n + ": the recorded frame and the plain one differ in " + diff + " of " + (sw * sh) + " pixels" + (bad ? " (too many)" : ""));
            if (bad) {
                /* this frame is shown as the plain drawing had it */
                Gfx.bmCopyPixels(sCheck.huskNative(), sScreen.huskNative());
                if (sBadChecks >= 2) {
                    sBands = false;
                    android.util.Log.w("DrawCheck", "the recorded frame keeps coming out different: the screen is drawn the plain way from now on");
                }
            }
        }
        // a window drawn counts even when its drawing left the generation alone (the screen must lose a closed dialog)
        boolean any = drew || sScreen.getGenerationId() != gen;
        long tp = System.nanoTime();
        if (any || sPresentedAny) Gfx.present(any ? sScreen.huskNative() : 0);
        sPresentNs = System.nanoTime() - tp;
        sPresentedAny = any;
    }
    private static boolean drawWindows(ArrayList<ViewRoot> roots, Canvas c, int sw, int sh) {
        Paint dim = null;
        boolean drew = false;
        for (ViewRoot r : roots) {
            if (r.mRemoved || r.mView.getVisibility() != View.VISIBLE) continue;
            if ((r.mLp.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0 && r.mLp.dimAmount > 0) {
                if (dim == null) dim = new Paint();
                dim.setColor(Color.argb(Math.round(Math.min(1, r.mLp.dimAmount) * 0.6f * 255), 0, 0, 0));
                c.drawRect(0, 0, sw, sh, dim);
            }
            int save = c.save();
            c.translate(r.mX, r.mY);
            c.clipRect(0, 0, r.mW, r.mH);
            if (r.mLp.alpha < 1f) c.saveLayerAlpha(0, 0, r.mW, r.mH, Math.round(r.mLp.alpha * 255));
            drew = true;
<<<<<<< HEAD
            try {
                r.mView.draw(c);
=======
            try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) {
                r.mView.draw(sCanvas);
>>>>>>> 3.5.1
            } catch (RuntimeException e) {
                android.util.Log.e("ViewRoot", "drawing the window threw", e);
            }
            c.restoreToCount(save);
        }
        return drew;
    }

    // ---- input
    /** A touch in screen coordinates, to the window it is for. */
    public static boolean dispatchTouch(MotionEvent e) {
        int am = e.getActionMasked();
        if (am == MotionEvent.ACTION_DOWN || sTouchTarget == null || sTouchTarget.mRemoved) {
            sTouchTarget = null;
            float x = e.getRawX(), y = e.getRawY();
            for (int i = sRoots.size() - 1; i >= 0; i--) {
                ViewRoot r = sRoots.get(i);
                if (r.mView.getVisibility() != View.VISIBLE || (r.mLp.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) != 0) continue;
                boolean inside = x >= r.mX && y >= r.mY && x < r.mX + r.mW && y < r.mY + r.mH;
                boolean modal = (r.mLp.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL) == 0;
                if (inside || modal) {
                    if (!inside && (r.mLp.flags & WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH) != 0) {
                        MotionEvent o = MotionEvent.obtain(e); o.setAction(MotionEvent.ACTION_OUTSIDE); o.offsetLocation(-r.mX, -r.mY);
                        r.mView.dispatchTouchEvent(o);
                    }
                    sTouchTarget = r;
                    break;
                }
                if ((r.mLp.flags & WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH) != 0 && am == MotionEvent.ACTION_DOWN) {
                    MotionEvent o = MotionEvent.obtain(e); o.setAction(MotionEvent.ACTION_OUTSIDE); o.offsetLocation(-r.mX, -r.mY);
                    r.mView.dispatchTouchEvent(o);
                }
            }
            if (am != MotionEvent.ACTION_DOWN && sTouchTarget == null) return false;
        }
        ViewRoot r = sTouchTarget;
        if (r == null) return false;
        MotionEvent l = MotionEvent.obtain(e);
        l.offsetLocation(-r.mX, -r.mY);
        boolean h = r.mView.dispatchTouchEvent(l);
        if (TOUCH_LOG && am != MotionEvent.ACTION_MOVE)
            android.util.Log.d("Touch", MotionEvent.actionToString(am) + " " + l.getX() + "," + l.getY() + " -> window " + r.mView.getClass().getName() + " at " + r.mX + "," + r.mY + " " + r.mW + "x" + r.mH + ": " + (h ? "handled" : "not handled") + ", under it " + deepest(r.mView, l.getX(), l.getY()));
        if (am == MotionEvent.ACTION_UP || am == MotionEvent.ACTION_CANCEL) sTouchTarget = null;
        return h;
    }
    public static boolean dispatchKey(KeyEvent e) {
        ViewRoot r = keyTarget();
        if (r == null) return false;
        if (r.mView.dispatchKeyEventPreIme(e)) return true;
        return r.mView.dispatchKeyEvent(e);
    }
    /** The window keys go to: the top focusable, visible one (its decor hands them to its activity or dialog). */
    public static ViewRoot keyTarget() {
        for (int i = sRoots.size() - 1; i >= 0; i--) {
            ViewRoot r = sRoots.get(i);
            if (r.focusable() && r.mView.getVisibility() == View.VISIBLE) return r;
        }
        return null;
    }
    public static boolean dispatchGeneric(MotionEvent e) {
        for (int i = sRoots.size() - 1; i >= 0; i--) {
            ViewRoot r = sRoots.get(i);
            if (r.mView.getVisibility() != View.VISIBLE) continue;
            MotionEvent l = MotionEvent.obtain(e);
            l.offsetLocation(-r.mX, -r.mY);
            return r.mView.dispatchGenericMotionEvent(l);
        }
        return false;
    }
    private static android.app.Activity activityOf(android.content.Context c) {
        while (c instanceof android.content.ContextWrapper) {
            if (c instanceof android.app.Activity) return (android.app.Activity) c;
            c = ((android.content.ContextWrapper) c).getBaseContext();
        }
        return null;
    }
    private static final boolean TOUCH_LOG = System.getenv("TL_TOUCH_LOG") != null;
    private static String deepest(View v, float x, float y) {
        String path = v.getClass().getSimpleName();
        while (v instanceof android.view.ViewGroup) {
            android.view.ViewGroup g = (android.view.ViewGroup) v;
            View hit = null;
            for (int i = g.getChildCount() - 1; i >= 0; i--) {
                View c = g.getChildAt(i);
                if (c.getVisibility() != View.VISIBLE) continue;
                float cx = x + g.getScrollX() - c.getLeft(), cy = y + g.getScrollY() - c.getTop();
                if (cx >= 0 && cy >= 0 && cx < c.getWidth() && cy < c.getHeight()) { hit = c; x = cx; y = cy; break; }
            }
            if (hit == null) break;
            v = hit;
            path += " > " + v.getClass().getSimpleName() + (v.isClickable() ? "*" : "");
        }
        return path;
    }

    /** The window touches go to: the top one that takes them (a toast does not). */
    public static ViewRoot topTouchable() {
        for (int i = sRoots.size() - 1; i >= 0; i--) if ((sRoots.get(i).mLp.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0) return sRoots.get(i);
        return null;
    }
    public static ViewRoot top() { return sRoots.isEmpty() ? null : sRoots.get(sRoots.size() - 1); }

    // ---- ViewParent (the root of a window has no parent view)
    public boolean isLayoutRequested() { return mLayoutRequested; }
    public void requestTransparentRegion(View child) {}
    public void invalidateChild(View child, Rect r) { scheduleFrame(); }
    public ViewParent invalidateChildInParent(int[] loc, Rect r) { scheduleFrame(); return null; }
    public ViewParent getParent() { return null; }
    public void requestChildFocus(View child, View focused) { setFocused(focused); }
    public void recomputeViewAttributes(View child) {}
    public void clearChildFocus(View child) { setFocused(null); }
    public boolean getChildVisibleRect(View child, Rect r, Point offset) { return r.intersect(0, 0, mW, mH); }
    public View focusSearch(View v, int dir) {
        ArrayList<View> all = new ArrayList<>();
        mView.addFocusables(all, dir);
        if (all.isEmpty()) return null;
        int i = all.indexOf(v);
        if (dir == View.FOCUS_FORWARD || dir == View.FOCUS_DOWN || dir == View.FOCUS_RIGHT) return i + 1 < all.size() ? all.get(i + 1) : null;
        return i > 0 ? all.get(i - 1) : null;
    }
    public void bringChildToFront(View child) {}
    public void focusableViewAvailable(View v) {}
    public boolean showContextMenuForChild(View original) { return false; }
    public void createContextMenu(ContextMenu menu) {}
    public ActionMode startActionModeForChild(View original, ActionMode.Callback cb) { return null; }
    public void childDrawableStateChanged(View child) {}
    public void requestDisallowInterceptTouchEvent(boolean d) {}
    public boolean requestChildRectangleOnScreen(View child, Rect r, boolean immediate) { return false; }
    public boolean requestSendAccessibilityEvent(View child, android.view.accessibility.AccessibilityEvent e) { return false; }
    public void childHasTransientStateChanged(View child, boolean has) {}
    public void requestFitSystemWindows() { requestApplyInsets(); }
    public ViewParent getParentForAccessibility() { return null; }
    public void notifySubtreeAccessibilityStateChanged(View child, View source, int type) {}
    public boolean canResolveLayoutDirection() { return true; }
    public boolean isLayoutDirectionResolved() { return true; }
    public int getLayoutDirection() { return View.LAYOUT_DIRECTION_LTR; }
    public boolean canResolveTextDirection() { return true; }
    public boolean isTextDirectionResolved() { return true; }
    public int getTextDirection() { return View.TEXT_DIRECTION_FIRST_STRONG; }
    public boolean canResolveTextAlignment() { return true; }
    public boolean isTextAlignmentResolved() { return true; }
    public int getTextAlignment() { return View.TEXT_ALIGNMENT_GRAVITY; }
    public boolean onStartNestedScroll(View child, View target, int axes) { return false; }
    public void onNestedScrollAccepted(View child, View target, int axes) {}
    public void onStopNestedScroll(View target) {}
    public void onNestedScroll(View target, int dxc, int dyc, int dxu, int dyu) {}
    public void onNestedPreScroll(View target, int dx, int dy, int[] consumed) {}
    public boolean onNestedFling(View target, float vx, float vy, boolean consumed) { return false; }
    public boolean onNestedPreFling(View target, float vx, float vy) { return false; }
    public boolean onNestedPrePerformAccessibilityAction(View target, int action, android.os.Bundle args) { return false; }
}
