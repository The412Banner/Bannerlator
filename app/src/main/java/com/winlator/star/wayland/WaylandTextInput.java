package com.winlator.star.wayland;

import android.app.Activity;
import android.content.Context;
import android.content.res.Configuration;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.util.Log;
import android.view.KeyEvent;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;

/**
 * The soft keyboard's text for the Wayland guest (zwp_text_input_v3).
 *
 * Keys still travel the wl_keyboard path (the activity's dispatchKeyEvent). What this adds is
 * an {@link InputConnection} on the Wayland surface view — only while a program in the guest
 * accepts IME text — so the keyboard's committed and composing text, word suggestions and
 * non-Latin scripts reach the guest as text instead of being squeezed into key codes.
 *
 * Keyboard policy: winewayland enables text input for every focused window, so "enabled" alone
 * can't mean "a text field wants typing". The keyboard is shown automatically only when the
 * program also reports a caret rectangle (an edit control positioned its IME composition
 * window), and only when no hardware keyboard is attached. It is hidden again when text input
 * is disabled — unless the user opened the keyboard with the app's own toggle, which stays in
 * charge until toggled again.
 *
 * Guest text (yserver sessions): no compositor text input there, the X server's programs never
 * enable one. {@link GuestText} types instead (winhandler.exe in the guest), and the guest says
 * when its focused window shows a text cursor ({@link #onGuestTextFocus}), which counts as a
 * caret: the keyboard comes up by itself as above. A keyboard the user closed comes back when
 * they tap the box ({@link #onUserTap}) or the cursor moves to another box. A keyboard the user
 * opened is in text mode too, so what is typed into a box the guest does not report still
 * arrives as text.
 */
public final class WaylandTextInput implements WaylandCompositor.TextInputListener {
    private static final String TAG = "WaylandTextInput";

    /** The compositor's SurfaceView, able to host the soft keyboard's InputConnection. */
    public static final class SurfaceInputView extends SurfaceView {
        private WaylandTextInput owner;

        public SurfaceInputView(Context context) { super(context); }

        @Override public boolean onCheckIsTextEditor() { return owner != null && owner.textMode(); }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
            if (owner == null || !owner.textMode()) return null; // key-event mode, as on X11
            outAttrs.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            outAttrs.imeOptions = EditorInfo.IME_ACTION_NONE | EditorInfo.IME_FLAG_NO_FULLSCREEN
                    | EditorInfo.IME_FLAG_NO_EXTRACT_UI;
            outAttrs.initialSelStart = 0;
            outAttrs.initialSelEnd = 0;
            return owner.new GuestInputConnection(this);
        }
    }

    private final Activity activity;
    private final SurfaceInputView view;
    private final InputMethodManager imm;
    private final Handler main = new Handler(Looper.getMainLooper());
    private volatile boolean textActive;   // a program accepts IME text
    private volatile boolean caretKnown;   // it reported a caret rectangle
    private volatile GuestText guestText; // types into the guest when the compositor has no text input
    private volatile boolean guestCaret;  // the guest's focused window shows a text cursor
    private boolean autoShown;         // we opened the keyboard ourselves
    private boolean userForced;        // the app's keyboard toggle opened it
    private View focusBefore;          // who had focus before we took it for the IME

    public WaylandTextInput(Activity activity, SurfaceInputView view) {
        this.activity = activity;
        this.view = view;
        this.imm = (InputMethodManager) activity.getSystemService(Context.INPUT_METHOD_SERVICE);
        view.owner = this;
        // Not focusable until we need the IME: a focused SurfaceView would take joystick/D-pad
        // motion away from InputControlsView (the framework focus-routes motion events).
        view.setFocusable(false);
        view.setFocusableInTouchMode(false);
    }

    /** IME text mode: only once a program has both enabled text input AND placed a caret. Without
     *  the caret (winewayland enables for every focused window) the keyboard stays in key mode, so
     *  a game gets key events, not IME strings. */
    boolean textMode() { return compositorTextMode() || guestTextMode(); }

    private boolean compositorTextMode() { return textActive && caretKnown; }

    /** Text goes to the guest by {@link #guestText}: its focused window shows a text cursor, or the
     *  user opened the keyboard. */
    private boolean guestTextMode() {
        return guestText != null && !compositorTextMode() && (guestCaret || userForced);
    }

    /** Types into the guest some way other than the compositor's text input. Called on the UI
     *  thread; returns at once. */
    public interface GuestText {
        /** Finished text (capitals, symbols and other scripts as the keyboard chose them) with
         *  the editing keys in it, in order: {@link #KEY_BACKSPACE} and the others. */
        void type(String text);

        /** Starts (or stops) the guest's reports of a text cursor. */
        void watch(boolean on);

        /** The user tapped the screen: the guest says whether it was on its text box
         *  ({@link #onGuestTextFocus} with {@code reopen}). */
        void tapped();

        // The editing keys in the text: control characters, and the private-use code points macOS
        // gives the arrows and page keys (what winhandler.exe reads them as).
        char KEY_BACKSPACE = 0x08, KEY_TAB = '\t', KEY_ENTER = '\n', KEY_ESCAPE = 0x1b, KEY_DELETE = 0x7f,
                KEY_UP = 0xf700, KEY_DOWN = 0xf701, KEY_LEFT = 0xf702, KEY_RIGHT = 0xf703, KEY_HOME = 0xf729,
                KEY_END = 0xf72b, KEY_PAGE_UP = 0xf72c, KEY_PAGE_DOWN = 0xf72d;
    }

    /** The editing key an Android key code is in the guest's text, or 0. */
    static char guestKey(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_DEL: return GuestText.KEY_BACKSPACE;
            case KeyEvent.KEYCODE_FORWARD_DEL: return GuestText.KEY_DELETE;
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER: return GuestText.KEY_ENTER;
            case KeyEvent.KEYCODE_TAB: return GuestText.KEY_TAB;
            case KeyEvent.KEYCODE_ESCAPE: return GuestText.KEY_ESCAPE;
            case KeyEvent.KEYCODE_DPAD_UP: return GuestText.KEY_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return GuestText.KEY_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return GuestText.KEY_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return GuestText.KEY_RIGHT;
            case KeyEvent.KEYCODE_MOVE_HOME: return GuestText.KEY_HOME;
            case KeyEvent.KEYCODE_MOVE_END: return GuestText.KEY_END;
            case KeyEvent.KEYCODE_PAGE_UP: return GuestText.KEY_PAGE_UP;
            case KeyEvent.KEYCODE_PAGE_DOWN: return GuestText.KEY_PAGE_DOWN;
            default: return 0;
        }
    }

    private static String repeat(char c, int n) {
        StringBuilder sb = new StringBuilder(Math.max(0, n));
        for (int i = 0; i < n; i++) sb.append(c);
        return sb.toString();
    }

    /** Sessions whose programs get typed text from the guest itself (yserver): set before
     *  {@link #start}. */
    public void setGuestText(GuestText sink) { guestText = sink; }

    /** Read-only view of {@link #textMode()} for the XMB keyboard's Wayland typer, which asks from its own thread: text goes to the program as text while it accepts it. */
    public boolean acceptsText() { return compositorTextMode(); }

    public void start() {
        WaylandCompositor.setTextInputListener(this);
        GuestText g = guestText;
        if (g != null) g.watch(true);
    }

    public void stop() {
        WaylandCompositor.setTextInputListener(null);
        GuestText g = guestText;
        if (g != null) g.watch(false);
    }

    /** The user pressed the app's keyboard toggle: mirror its state and stop auto-hiding. */
    public void onUserToggledKeyboard() {
        boolean wasTextMode = textMode();
        userForced = !userForced;
        autoShown = false;
        if (userForced && textMode() && !view.hasFocus()) takeFocus();
        else if (!userForced && !autoShown) giveFocusBack();
        if (textMode() != wasTextMode && imm != null) imm.restartInput(view);
    }

    private boolean hardwareKeyboardPresent() {
        Configuration c = activity.getResources().getConfiguration();
        return c.keyboard == Configuration.KEYBOARD_QWERTY
                && c.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO;
    }

    private void takeFocus() {
        View cur = activity.getCurrentFocus();
        if (cur != view) focusBefore = cur;
        view.setFocusable(true);
        view.setFocusableInTouchMode(true);
        view.requestFocus();
    }

    private void giveFocusBack() {
        view.setFocusable(false);
        view.setFocusableInTouchMode(false);
        if (focusBefore != null && focusBefore.isAttachedToWindow()) focusBefore.requestFocus();
        focusBefore = null;
    }

    @Override
    public void onTextInput(boolean enabled, String program, int x, int y, int w, int h) {
        main.post(() -> {
            boolean wasTextMode = textMode();
            textActive = enabled;
            caretKnown = enabled && w > 0 && h > 0;
            textModeChanged(wasTextMode, program);
        });
    }

    /** The guest's focused window shows a text cursor ({@code active}), or no longer does; with
     *  {@code reopen} the user tapped its box or the cursor moved to another box. From any thread. */
    public void onGuestTextFocus(boolean active, int x, int y, int w, int h, boolean reopen) {
        main.post(() -> {
            if (guestText == null) return;
            boolean wasTextMode = textMode();
            guestCaret = active;
            textModeChanged(wasTextMode, "the guest");
            if (reopen && active && wasTextMode && textMode()) reopenKeyboard();
        });
    }

    /** A tap on the session screen (a click in the guest). */
    public void onUserTap() {
        GuestText g = guestText;
        if (g != null && guestCaret && !compositorTextMode()) {
            if (!keyboardShown()) sessionLog("tap, asking the guest whether it was on the text box");
            g.tapped();
        }
    }

    /** The user tapped the text box, or the text cursor moved to another one: the keyboard they
     *  closed comes back, as a tablet's does. */
    private void reopenKeyboard() {
        if (hardwareKeyboardPresent()) return;
        boolean wasShown = keyboardShown();
        takeFocus();
        boolean shown = imm != null && imm.showSoftInput(view, 0); /* harmless when it is up */
        if (shown && !userForced) autoShown = true;
        if (!wasShown) sessionLog("shown again (text box tapped or a new one)" + (shown ? "" : ", refused by Android"));
    }

    /** A line in the session log (Share logs) and logcat. */
    private static void sessionLog(String message) {
        Log.i(TAG, "keyboard " + message);
        try { WaylandCompositor.nativeLog("keyboard", message); } catch (Throwable ignored) {}
    }

    private boolean keyboardShown() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return false; /* showing it again is harmless */
        WindowInsets insets = view.getRootWindowInsets();
        return insets != null && insets.isVisible(WindowInsets.Type.ime());
    }

    private void textModeChanged(boolean wasTextMode, String program) {
        if (textMode() && !wasTextMode) {
            if (autoShown && !keyboardShown()) autoShown = false; /* the user closed the one we opened */
            if (!autoShown && !userForced && !hardwareKeyboardPresent()) {
                takeFocus();
                boolean shown = imm != null && imm.showSoftInput(view, 0);
                if (shown) autoShown = true;
                sessionLog("shown for " + program + (shown ? "" : " (refused by Android)"));
            } else if (userForced) {
                takeFocus();                       /* the user's keyboard switches to text mode */
            }
            if (imm != null) imm.restartInput(view);
        } else if (!textMode() && wasTextMode) {
            if (autoShown) {
                if (imm != null) imm.hideSoftInputFromWindow(view.getWindowToken(), 0);
                autoShown = false;
                sessionLog("hidden, no text box");
            }
            giveFocusBack();                       /* back to key mode for whoever had focus */
            if (imm != null) imm.restartInput(view);
        }
    }

    /** What the IME types goes to the guest as text; keys it sends go the wl_keyboard way. */
    final class GuestInputConnection extends BaseInputConnection {
        private String composing;

        GuestInputConnection(View target) { super(target, true); }

        /** The guest types this connection's text (no compositor text input). */
        private GuestText guest() { return guestTextMode() ? guestText : null; }

        @Override
        public boolean commitText(CharSequence text, int newCursorPosition) {
            composing = null;
            String t = text == null ? "" : text.toString();
            GuestText g = guest();
            if (g != null) {
                if (!t.isEmpty()) g.type(t);
            } else {
                WaylandCompositor.textInputCommit(t);
            }
            return true;
        }

        @Override
        public boolean setComposingText(CharSequence text, int newCursorPosition) {
            composing = text == null ? "" : text.toString();
            // The guest has no preedit: the word is typed when the keyboard finishes it.
            if (guest() == null) WaylandCompositor.textInputPreedit(composing, -1);
            return true;
        }

        @Override
        public boolean setComposingRegion(int start, int end) { return true; }

        @Override
        public boolean finishComposingText() {
            GuestText g = guest();
            if (g != null) {
                if (composing != null && !composing.isEmpty()) g.type(composing);
            } else if (composing != null && !composing.isEmpty()) {
                WaylandCompositor.textInputCommit(composing);
            } else if (composing != null) {
                WaylandCompositor.textInputPreedit("", 0);
            }
            composing = null;
            return true;
        }

        @Override
        public boolean deleteSurroundingText(int beforeLength, int afterLength) {
            composing = null;
            GuestText g = guest();
            if (g != null) {
                String keys = repeat(GuestText.KEY_BACKSPACE, Math.min(beforeLength, 64))
                        + repeat(GuestText.KEY_DELETE, Math.min(afterLength, 64));
                if (!keys.isEmpty()) g.type(keys);
            } else {
                WaylandCompositor.textInputDelete(beforeLength, afterLength);
            }
            return true;
        }

        @Override
        public boolean deleteSurroundingTextInCodePoints(int beforeLength, int afterLength) {
            return deleteSurroundingText(beforeLength, afterLength);
        }

        @Override
        public boolean sendKeyEvent(KeyEvent event) {
            // The keyboard's editing keys go with the text, in order; anything else as a key.
            GuestText g = guest();
            char key = g != null ? guestKey(event.getKeyCode()) : 0;
            if (key != 0) {
                if (event.getAction() == KeyEvent.ACTION_DOWN) g.type(String.valueOf(key));
                return true;
            }
            return activity.dispatchKeyEvent(event);
        }

        @Override
        public boolean performEditorAction(int actionCode) {
            GuestText g = guest();
            if (g != null) {
                g.type(String.valueOf(GuestText.KEY_ENTER));
                return true;
            }
            long t = System.currentTimeMillis();
            activity.dispatchKeyEvent(new KeyEvent(t, t, KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_ENTER, 0));
            activity.dispatchKeyEvent(new KeyEvent(t, t, KeyEvent.ACTION_UP, KeyEvent.KEYCODE_ENTER, 0));
            return true;
        }

        @Override
        public CharSequence getTextBeforeCursor(int n, int flags) { return ""; }

        @Override
        public CharSequence getTextAfterCursor(int n, int flags) { return ""; }

        @Override
        public CharSequence getSelectedText(int flags) { return null; }
    }
}
