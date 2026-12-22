package com.winlator.star.core;

import android.app.Activity;
import android.graphics.Bitmap;

/**
 * Thin shim — delegates to PreloaderState (observed by the Compose overlay in MainActivity and
 * XServerDisplayActivity). No Dialog, no XML layout, no theme issues.
 */
public class PreloaderDialog {
    private final Activity activity;

    public PreloaderDialog(Activity activity) {
        this.activity = activity;
    }

    public synchronized void show(int textResId) {
        PreloaderState.show(activity.getString(textResId));
    }

    public synchronized void show(String text, Bitmap icon) {
        PreloaderState.show(text, icon);
    }

    // Game launch: title + shortcut icon + full-bleed cover art for the hero overlay.
    public synchronized void show(String text, Bitmap icon, Bitmap coverArt) {
        PreloaderState.show(text, icon, coverArt);
    }

    // Game launch with the card-mirrored component spec under the title.
    public synchronized void show(String text, Bitmap icon, Bitmap coverArt, PreloaderSpec spec) {
        PreloaderState.show(text, icon, coverArt, spec);
    }

    // Game launch with the component spec + accumulated game details (right-side launch panel).
    public synchronized void show(String text, Bitmap icon, Bitmap coverArt, PreloaderSpec spec, PreloaderDetails details) {
        PreloaderState.show(text, icon, coverArt, spec, details);
    }

    public void showOnUiThread(final int textResId) {
        activity.runOnUiThread(() -> show(textResId));
    }

    // Linux session launch: its own checklist rows (see PreloaderState.planLinuxSession).
    public synchronized void planLinuxSession() {
        PreloaderState.planLinuxSession();
    }

    // Determinate step bar (1..total). Safe to call from any thread.
    public synchronized void step(int index, String label) {
        PreloaderState.step(index, label);
    }

    public void stepOnUiThread(final int index, final String label) {
        activity.runOnUiThread(() -> step(index, label));
    }

    // Switch to the indeterminate guest-boot spinner.
    public synchronized void enterGuest(String tailLabel) {
        PreloaderState.enterGuest(tailLabel);
    }

    // Not-frozen reassurance line (null clears it).
    public synchronized void hint(String text) {
        PreloaderState.hint(text);
    }

    // Surface a launch-failure card.
    public synchronized void fail(String stage, String what, String detail, String logDir, boolean loggingEnabled) {
        PreloaderState.fail(stage, what, detail, logDir, loggingEnabled);
    }

    public void failOnUiThread(final String stage, final String what, final String detail,
                               final String logDir, final boolean loggingEnabled) {
        activity.runOnUiThread(() -> fail(stage, what, detail, logDir, loggingEnabled));
    }

    // Failure card with extra action buttons (rendered before Close / Open log folder).
    public synchronized void fail(String stage, String what, String detail, String logDir,
                                  boolean loggingEnabled, java.util.List<FailureAction> actions) {
        PreloaderState.fail(stage, what, detail, logDir, loggingEnabled, actions);
    }

    // A question before the game starts: the same card, tagged "Warning".
    public synchronized void warn(String stage, String what, String detail, java.util.List<FailureAction> actions) {
        PreloaderState.warn(stage, what, detail, actions);
    }

    public synchronized void close() {
        PreloaderState.hide();
    }

    public void closeOnUiThread() {
        activity.runOnUiThread(this::close);
    }

    public boolean isShowing() {
        return PreloaderState.isVisible();
    }
}
