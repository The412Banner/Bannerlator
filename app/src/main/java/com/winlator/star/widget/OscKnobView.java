package com.winlator.star.widget;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Rect;
import android.view.View;

import com.winlator.star.inputcontrols.ControlElement;

/**
 * Fast drawing: the knob of an on-screen stick while a finger holds it. A small child view of
 * {@link InputControlsView} that records the knob once (at rest, {@link ControlElement#DRAW_KNOB}) and is
 * moved with setTranslationX/Y. A move only changes this view's position on the render thread: the
 * overlay's drawing is not recorded again and only the knob's old and new area is repainted. The stick's
 * base stays in the overlay's cached drawing ({@link ControlElement#DRAW_BASE}).
 *
 * <p>Laid out at 0,0 with a size of 2 * extent; the translation puts it over the knob.
 */
final class OscKnobView extends View {
    private ControlElement element;
    private int extent; // knob radius incl. stroke and anti-aliasing
    private int restX;  // stick centre in the overlay's pixels
    private int restY;

    OscKnobView(Context context) {
        super(context);
        setClickable(false);
        setLongClickable(false);
        setFocusable(false);
        setFocusableInTouchMode(false);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        setVisibility(INVISIBLE);
    }

    boolean isBound() {
        return element != null;
    }

    int getSize() {
        return extent * 2;
    }

    /** Shows the knob of {@code element} where it is now. */
    void bind(ControlElement element) {
        this.element = element;
        Rect box = element.getBoundingBox();
        restX = box.centerX();
        restY = box.centerY();
        int newExtent = element.getKnobExtent();
        if (newExtent != extent || getWidth() != newExtent * 2 || getHeight() != newExtent * 2) {
            extent = newExtent;
            int size = extent * 2;
            int spec = MeasureSpec.makeMeasureSpec(size, MeasureSpec.EXACTLY);
            measure(spec, spec);
            layout(0, 0, size, size);
        }
        moveTo(element.getKnobX(), element.getKnobY());
        setVisibility(VISIBLE);
        invalidate();
    }

    /** Puts the knob's centre at (x, y) in the overlay's pixels. */
    void moveTo(float x, float y) {
        setTranslationX(x - extent);
        setTranslationY(y - extent);
    }

    void unbind() {
        element = null;
        setVisibility(INVISIBLE);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        ControlElement e = element;
        if (e == null) return;
        // The knob is drawn at the stick's centre; at rest that point lands on this view's centre.
        canvas.translate(extent - restX, extent - restY);
        e.draw(canvas, ControlElement.DRAW_KNOB);
    }
}
