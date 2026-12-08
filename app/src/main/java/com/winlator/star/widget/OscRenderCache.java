package com.winlator.star.widget;

import android.graphics.Canvas;
import android.graphics.RecordingCanvas;
import android.graphics.RenderNode;

import androidx.annotation.RequiresApi;

import com.winlator.star.core.OscPerfLog;
import com.winlator.star.inputcontrols.ControlElement;

import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * The "Fast" drawing of the on-screen controls: each control keeps its own recorded drawing (a
 * {@link RenderNode}), and a frame only re-runs the drawing code of the controls that changed (a
 * stick that moved, a button pressed or released). Every other control replays its saved drawing.
 * The output is the same picture as the Classic loop in {@link InputControlsView#onDraw}: the same
 * {@link ControlElement#draw} code, the same order, the same paint; only when it runs differs.
 *
 * <p>Android 10+ (public RenderNode API) and a hardware-accelerated canvas only; kept in its own
 * class so older Android never loads it.
 */
@RequiresApi(29)
final class OscRenderCache {
    private final Map<ControlElement, RenderNode> nodes = new IdentityHashMap<>();
    // Controls whose node holds only the base (a held stick whose knob is its own view).
    private final Set<ControlElement> recordedBase = Collections.newSetFromMap(new IdentityHashMap<>());

    interface Hidden {
        boolean isHidden(ControlElement element);
    }

    /**
     * Draws {@code elements} in order onto the view's {@code canvas}. Controls in {@code dirty} (or
     * all when {@code all}) are recorded again first; the rest replay their last recording. Controls in
     * {@code baseOnly} are recorded without their knob ({@link ControlElement#DRAW_BASE}).
     */
    void draw(Canvas canvas, List<ControlElement> elements, Hidden hidden, boolean all,
              Set<ControlElement> dirty, Set<ControlElement> baseOnly, int width, int height) {
        long t0 = System.nanoTime();
        int recorded = 0, reused = 0;
        for (ControlElement element : elements) {
            if (hidden.isHidden(element)) continue;
            RenderNode node = nodes.get(element);
            boolean base = baseOnly.contains(element);
            boolean record = all || node == null || dirty.contains(element)
                    || base != recordedBase.contains(element)
                    || node.getWidth() != width || node.getHeight() != height;
            if (node == null) {
                node = new RenderNode("osc-control");
                nodes.put(element, node);
            }
            if (record) {
                node.setPosition(0, 0, width, height);
                RecordingCanvas rc = node.beginRecording(width, height);
                try {
                    element.draw(rc, base ? ControlElement.DRAW_BASE : ControlElement.DRAW_ALL);
                } finally {
                    node.endRecording();
                }
                if (base) recordedBase.add(element);
                else recordedBase.remove(element);
                recorded++;
            } else {
                reused++;
            }
            canvas.drawRenderNode(node);
        }
        if (all) prune(elements);
        OscPerfLog.cacheDraw(recorded, reused, System.nanoTime() - t0);
    }

    /** Drops the recordings of controls that are no longer in the profile (a new or reloaded profile). */
    private void prune(List<ControlElement> elements) {
        Set<ControlElement> present = Collections.newSetFromMap(new IdentityHashMap<>());
        present.addAll(elements);
        nodes.entrySet().removeIf(entry -> {
            if (present.contains(entry.getKey())) return false;
            entry.getValue().discardDisplayList();
            recordedBase.remove(entry.getKey());
            return true;
        });
    }

    void clear() {
        for (RenderNode node : nodes.values()) node.discardDisplayList();
        nodes.clear();
        recordedBase.clear();
    }
}
