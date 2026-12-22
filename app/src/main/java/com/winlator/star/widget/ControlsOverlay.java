package com.winlator.star.widget;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.PorterDuff;
import android.graphics.Rect;
import android.os.SystemClock;
import android.util.Log;
import android.view.View;

import com.winlator.star.inputcontrols.ControlElement;

import java.util.IdentityHashMap;
import java.util.Map;

/**
 * The on-screen controls drawn into the game's own picture instead of as a view over it.
 *
 * <p>As a view, every stick move makes Android draw and compose a frame of its own on the GPU the game is
 * using. Here the CPU draws the controls into a bitmap, at most 60 times a second and only the part that
 * changed; the renderer keeps it as a texture and blends it, only where a control is, over the frame it is
 * writing anyway. {@link InputControlsView} still takes the touches and decides what is shown.
 *
 * <p>Only a renderer that writes a full-screen frame can do that. While the game's buffers go straight to
 * the display (zero-copy, native rendering) or the frame is HDR, {@link Target#capableMs()} says so and the
 * view draws itself as before.
 *
 * <p>The method is from Orion by Guna Charan Teja (widget/ControlsOverlay.java, GPL-3.0).
 */
public final class ControlsOverlay {
    public static final String PREF_MODE = "osc_in_frame";
    /** The view draws the controls. */
    public static final int MODE_OFF = 0;
    /** In the game's picture whenever the renderer writes one anyway. */
    public static final int MODE_AUTO = 1;
    /** Always: zero-copy pauses while the controls are on screen (Wayland, Rust engine). */
    public static final int MODE_ALWAYS = 2;

    /** The renderer's side. All calls come from the UI thread. */
    public interface Target {
        /** {@code l,t,r,b} = the part of the bitmap that changed; the view sits at x,y on a surfW x surfH surface. */
        boolean update(Bitmap bitmap, int l, int t, int r, int b, int x, int y, int surfW, int surfH);
        void show(boolean on);
        void force(boolean on);
        /** Draws the last change now if no game frame has taken it along. */
        void nudge();
        /** How long every frame has been able to carry the controls, -1 = the last one could not. */
        int capableMs();
    }

    private static final String TAG = "ControlsOverlay";
    private static final long MIN_INTERVAL_MS = 15;
    private static final long NUDGE_MS = 50;
    private static final long SETTLE_MS = 300;
    private static final long POLL_MS = 100;
    // Auto waits for a steady renderer path, so a menu or a pop-up does not flip the controls back and forth.
    private static final int STEADY_AUTO_MS = 1000;
    private static final int STEADY_ALWAYS_MS = 100;

    private final InputControlsView controls;
    private final View surface;
    private final Target target;
    private final Rect dirty = new Rect();
    private final Map<ControlElement, Rect> thumbs = new IdentityHashMap<>();
    private final int[] viewAt = new int[2], surfaceAt = new int[2];
    private int mode = MODE_OFF;
    private boolean wanted, active, dirtyAll, hasDirty, scheduled, partial;
    private long lastDraw;
    private Bitmap bitmap;
    private Canvas canvas;

    private final Runnable drawNow = this::drawNow;
    private final Runnable settle = () -> request(null);
    private final Runnable nudge;
    private final Runnable poll = this::poll;

    public ControlsOverlay(InputControlsView controls, View surface, Target target) {
        this.controls = controls;
        this.surface = surface;
        this.target = target;
        this.nudge = target::nudge;
    }

    /** True while the renderer shows the controls and the view must not. */
    public boolean isActive() {
        return active;
    }

    public void setMode(int mode) {
        if (this.mode == mode) return;
        this.mode = mode;
        controls.updateOverlay();
        if (wanted) target.force(mode == MODE_ALWAYS);
    }

    /** Whether there are controls on screen that the renderer could draw. */
    void setWanted(boolean on) {
        on = on && mode != MODE_OFF;
        if (wanted == on) return;
        wanted = on;
        controls.removeCallbacks(poll);
        target.force(on && mode == MODE_ALWAYS);
        if (on) controls.postDelayed(poll, POLL_MS);
        else {
            setActive(false);
            bitmap = null;
            canvas = null;
        }
    }

    void release() {
        setWanted(false);
        controls.removeCallbacks(drawNow);
        controls.removeCallbacks(settle);
        controls.removeCallbacks(nudge);
        scheduled = false;
    }

    private void poll() {
        if (!wanted) return;
        int ms = target.capableMs();
        if (active) {
            if (ms < 0) setActive(false);
        } else if (ms >= (mode == MODE_ALWAYS ? STEADY_ALWAYS_MS : STEADY_AUTO_MS)) {
            setActive(true);
        }
        controls.postDelayed(poll, POLL_MS);
    }

    private void setActive(boolean on) {
        if (active == on) return;
        if (on) {
            if (!controls.isReadyToDraw()) return;
            // The renderer has the picture before the view stops drawing.
            dirtyAll = true;
            if (!draw()) return;
        }
        active = on;
        thumbs.clear();
        target.show(on);
        controls.invalidateView();
        Log.i(TAG, on ? "controls drawn by the renderer" : "controls drawn by the view");
    }

    /** Redraw this much at the next display frame; null = all of it. */
    void request(Rect area) {
        if (area == null) dirtyAll = true;
        else if (!dirtyAll) {
            if (hasDirty) dirty.union(area);
            else dirty.set(area);
            hasDirty = true;
        }
        if (!active || scheduled) return;
        scheduled = true;
        controls.postOnAnimation(drawNow);
    }

    /** One control changed. */
    void requestElement(ControlElement element, int thumbExtent) {
        thumbs.remove(element);
        request(elementArea(element, thumbExtent));
    }

    /** A held stick's thumb moved: only its old and new place, nothing when it stayed. */
    void requestThumb(ControlElement element, float x, float y, int thumbExtent) {
        int cx = Math.round(x), cy = Math.round(y);
        Rect now = new Rect(cx - thumbExtent, cy - thumbExtent, cx + thumbExtent, cy + thumbExtent);
        Rect last = thumbs.put(element, now);
        if (last == null) request(elementArea(element, thumbExtent));   // the ring lights up as well
        else if (!last.equals(now)) {
            last.union(now);
            request(last);
        }
    }

    private static Rect elementArea(ControlElement element, int thumbExtent) {
        Rect r = new Rect(element.getBoundingBox());
        int pad = Math.max(thumbExtent, (int) (Math.max(r.width(), r.height()) * 0.35f) + 8);
        r.inset(-pad, -pad);
        return r;
    }

    private void drawNow() {
        scheduled = false;
        if (!active) return;
        long now = SystemClock.uptimeMillis();
        if (now - lastDraw < MIN_INTERVAL_MS) {
            scheduled = true;
            controls.postOnAnimation(drawNow);
            return;
        }
        if (!draw()) {
            setActive(false);
            return;
        }
        // Partial redraws end in one full one, so nothing a control drew outside its area stays behind.
        controls.removeCallbacks(settle);
        if (partial) controls.postDelayed(settle, SETTLE_MS);
        controls.removeCallbacks(nudge);
        controls.postDelayed(nudge, NUDGE_MS);
    }

    private boolean draw() {
        int width = controls.getWidth(), height = controls.getHeight();
        if (width <= 0 || height <= 0) return true;
        lastDraw = SystemClock.uptimeMillis();
        if (bitmap == null || bitmap.getWidth() != width || bitmap.getHeight() != height) {
            try {
                bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            } catch (OutOfMemoryError e) {
                Log.w(TAG, "no memory for the controls' picture");
                bitmap = null;
                return false;
            }
            bitmap.setDensity(Bitmap.DENSITY_NONE);
            canvas = new Canvas(bitmap);
            dirtyAll = true;
        }
        Rect area = new Rect(0, 0, width, height);
        partial = !dirtyAll;
        if (partial && (!hasDirty || !area.intersect(dirty))) area.setEmpty();
        // Cleared first: a control that animates asks for its next redraw while it is being drawn.
        dirtyAll = false;
        hasDirty = false;
        if (area.isEmpty()) return true;
        canvas.save();
        canvas.clipRect(area);
        canvas.drawColor(0, PorterDuff.Mode.CLEAR);
        controls.drawControls(canvas);
        canvas.restore();
        controls.getLocationInWindow(viewAt);
        surface.getLocationInWindow(surfaceAt);
        return target.update(bitmap, area.left, area.top, area.right, area.bottom,
                viewAt[0] - surfaceAt[0], viewAt[1] - surfaceAt[1], surface.getWidth(), surface.getHeight());
    }
}
