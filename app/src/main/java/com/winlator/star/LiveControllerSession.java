package com.winlator.star;

import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import com.winlator.star.container.Container;
import com.winlator.star.container.Shortcut;
import com.winlator.star.core.BannerinDInput;
import com.winlator.star.core.BannerinSessionControl;
import com.winlator.star.core.BannerinXInput;
import com.winlator.star.core.ControllerIdentity;
import com.winlator.star.core.ControllerLog;
import com.winlator.star.core.DInputVibration;
import com.winlator.star.core.JoystickRegistry;
import com.winlator.star.core.StickPacing;
import com.winlator.star.inputcontrols.BannerinWriter;
import com.winlator.star.ui.XServerDialogState;
import com.winlator.star.winhandler.LiveWineRegistry;
import com.winlator.star.winhandler.SlotReconnector;
import com.winlator.star.winhandler.WinHandler;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

/**
 * The in-game controller settings (Controls › Pad) of a Wine session: Controller type, XInput source,
 * DirectInput visibility, DirectInput vibration and stick updates. Every change is saved through
 * {@link ControllerSaveTarget} (this game, or all games in the container, as the footer says) and
 * reaches the running game in one of three ways:
 * <ul>
 *   <li>live: stick updates (BANNERIN session control, read by the readers at once)</li>
 *   <li>by reconnecting the controller (WinHandler.reconnectSlots): the identity, DirectInput
 *       visibility, DirectInput vibration (BANNERIN reads it when the pad is opened again) and, when
 *       the session allows it, the XInput source. Batched: 800 ms after the last change, on
 *       "Reconnect now", or when the menu closes</li>
 *   <li>on the next launch: switching to or from the Classic DirectInput pad (winebus reads "Map
 *       Controllers" once), and the XInput source when in-game switching was off at launch</li>
 * </ul>
 * Main thread.
 */
final class LiveControllerSession {
    private static final String TAG = "LiveController";
    static final long AUTO_RECONNECT_MS = 800;
    static final String NOTE_IDENTITY = "identity";
    static final String NOTE_XINPUT = "xinput";
    static final String NOTE_DINPUT = "Direct controller applies on the next launch.";

    /** What the activity shows around a reconnect. */
    interface Host {
        void onReconnecting();
        /** {@code ok}: the game opened the controller again. */
        void onReconnected(boolean ok, String identityLabel);
        /** The game's XInput applied a source switch ({@code ok} false: Wine's XInput was unavailable). */
        void onXInputApplied(boolean direct, boolean ok);
    }

    private final Container container;
    private final Shortcut shortcut;
    private final WinHandler winHandler;
    private final File driveC;
    private final Host host;
    private final ControllerSaveTarget saveTarget;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable autoReconnect = this::reconnectNow;

    // At launch.
    private final String launchIdentity;
    private final String identityLockedReason;
    private final String pacingLockedReason;
    private final String dinputLockedReason;
    private final String vibrationLockedReason;
    private final boolean xinputSwitchable;
    /** Control block xinput_flags written at launch (FORWARD_AVAILABLE, HIDDEN). */
    private final int xinputFlags;
    /** Control block xinput_mode in force. */
    private int xinputMode;

    // Wanted (saved) and applied (what the game sees now).
    private String identity;
    private String appliedIdentity;
    private boolean dinputVisible;
    private boolean appliedDInputVisible;
    private boolean dinputVibration;
    private boolean appliedDInputVibration;
    private boolean xinputDirect;
    private boolean appliedXInputDirect;
    private StickPacing pacing;
    /** Direct DInput (BANNERIN-DInput): wanted, and whether the DLLs are installed for this session
     *  (then the DirectInput source switches live: the DLLs read the control block at every call). */
    private boolean dinputDirect;
    private boolean dinputSwitchable;

    private boolean pending;
    private boolean reconnecting;
    private boolean awaitingXInputStatus;
    private int nowHz;
    private final List<String> nextLaunchOnly = new ArrayList<>();

    /**
     * @param launchIdentity   the identity the session started with (ControllerIdentity.effective)
     * @param launchDInput     the DirectInput visibility written at launch (forced values included)
     * @param dinputForcedWhy  non-null when the launch forced DirectInput on (passthrough, DirectInput pad)
     * @param xinputDirect     Direct XInput (the setting) for this launch
     * @param xinputSwitchable the XInput source can switch in-game (the forwarding copy is installed)
     * @param xinputMode       control block xinput_mode written at launch
     * @param xinputFlags      control block xinput_flags written at launch
     */
    LiveControllerSession(Container container, Shortcut shortcut, WinHandler winHandler, Host host,
                          ControllerSaveTarget saveTarget, String launchIdentity, boolean launchDInput, String dinputForcedWhy,
                          boolean xinputDirect, boolean xinputSwitchable, int xinputMode, int xinputFlags) {
        this.container = container;
        this.shortcut = shortcut;
        this.winHandler = winHandler;
        this.host = host;
        this.saveTarget = saveTarget;
        this.driveC = new File(container.getRootDir(), ".wine/drive_c");
        this.launchIdentity = launchIdentity;
        this.identity = launchIdentity;
        this.appliedIdentity = launchIdentity;
        String source = ControllerIdentity.source(container, shortcut);
        this.identityLockedReason = source.endsWith("env var")
                ? "Set by " + ControllerIdentity.ENV + " in the " + (source.startsWith("game") ? "game's" : "container's") + " env vars."
                : null;
        this.dinputVisible = launchDInput;
        this.appliedDInputVisible = launchDInput;
        this.dinputLockedReason = dinputForcedWhy != null ? "Always on for this launch (" + dinputForcedWhy + ")." : null;
        // The launch wrote this game's setting (GuestProgramLauncherComponent); BANNERIN_DINPUT_FF in the
        // env vars wins in the guest, so the row then shows that value and can't change.
        this.dinputVibration = DInputVibration.effective(container, shortcut);
        this.appliedDInputVibration = dinputVibration;
        this.vibrationLockedReason = DInputVibration.lockedReason(container, shortcut);
        this.xinputDirect = xinputDirect;
        this.appliedXInputDirect = xinputDirect;
        this.xinputSwitchable = xinputSwitchable;
        this.xinputMode = xinputMode;
        this.xinputFlags = xinputFlags;
        this.pacing = StickPacing.forGame(container, shortcut);
        this.pacingLockedReason = StickPacing.envOverrides(container, shortcut)
                ? "Set by " + StickPacing.ENV_AXIS_HZ + " / " + StickPacing.ENV_AXIS_AUTO_MAX + " in the env vars." : null;

        winHandler.setReconnectListener(new SlotReconnector.Listener() {
            @Override public void onReconnecting(int[] slots) {
                reconnecting = true;
                publish();
                if (slots.length > 0) host.onReconnecting();
            }

            @Override public void onReconnected(boolean ok, int[] slots, int attempts) {
                reconnecting = false;
                publish();
                if (slots.length > 0) host.onReconnected(ok, ControllerIdentity.shortLabel(appliedIdentity));
            }
        });
    }

    /** Direct DInput for this session: the setting at launch and whether its DLLs are installed. Before {@link #attach}. */
    void setDInput(boolean direct, boolean installed) {
        this.dinputDirect = direct;
        this.dinputSwitchable = installed;
    }

    /** Wires the drawer callbacks and shows the current values. */
    void attach() {
        // Direct XInput confirms a mode switch once per game process (status datagram); report the first
        // answer after each switch only.
        winHandler.setXInputStatusListener((requested, mode, ok, gen, pid) -> main.post(() -> {
            if (!awaitingXInputStatus) return;
            awaitingXInputStatus = false;
            if (!ok) {
                // Forward was unavailable in the game: it stayed on Direct XInput.
                appliedXInputDirect = true;
                xinputDirect = true;
                publish();
            }
            host.onXInputApplied(mode == com.winlator.star.core.BannerinXInput.XINPUT_MODE_DIRECT, ok);
        }));
        XServerDialogState ds = XServerDialogState.INSTANCE;
        ds.onPadIdentity = this::onIdentity;
        ds.onPadXInputDirect = this::onXInputDirect;
        ds.onPadDInputDirect = this::onDInputDirect;
        ds.onPadDInputVisible = this::onDInputVisible;
        ds.onPadDInputVibration = this::onDInputVibration;
        ds.onPadPacing = this::onPacing;
        ds.onPadReconnectNow = this::reconnectNow;
        ds.onPadNextLaunch = this::nextLaunch;
        ds.onPadRefresh = this::refreshNowHz;
        publish();
    }

    /** The game ships its own XInput DLL ({@code names}), served by Wine's builtin this launch: say so on Pad. */
    void noteGameShipsXInput(String names) {
        addNote("This game ships its own " + names + ": Wine's XInput serves it, so the XInput source doesn't change it. "
                + "Game settings › Controller: Use Direct XInput over the game's own XInput DLL.");
        publish();
    }

    /** The in-game menu closed: a pending change reconnects now rather than waiting. */
    void onMenuClosed() {
        if (pending) reconnectNow();
    }

    // ── Changes from the drawer ─────────────────────────────────────────────────────────────────

    private void onIdentity(String value) {
        if (identityLockedReason != null) return;
        String next = ControllerIdentity.forWine(value);
        if (next.equals(identity)) return;
        identity = next;
        saveIdentity(next);
        boolean nextIsPad = ControllerIdentity.DINPUT_PAD.equals(next);
        boolean launchIsPad = ControllerIdentity.DINPUT_PAD.equals(launchIdentity);
        logChange("Controller type -> " + next + (nextIsPad != launchIsPad ? " (next launch)" : ""));
        if (nextIsPad != launchIsPad) {
            // winebus reads "Map Controllers" once: the Classic DirectInput pad comes or goes at the next launch.
            addNote(NOTE_IDENTITY);
            publish();
            return;
        }
        nextLaunchOnly.remove(NOTE_IDENTITY);
        markPending();
    }

    private void onDInputVisible(boolean visible) {
        if (dinputLockedReason != null || visible == dinputVisible) return;
        dinputVisible = visible;
        saveDInput(visible);
        logChange("DirectInput games can see the controller -> " + (visible ? "on" : "off"));
        markPending();
    }

    private void onDInputVibration(boolean on) {
        if (vibrationLockedReason != null || on == dinputVibration) return;
        dinputVibration = on;
        saveDInputVibration(on);
        logChange("DirectInput vibration -> " + (on ? "on" : "off"));
        markPending();
    }

    private void onXInputDirect(boolean direct) {
        if (direct == xinputDirect) return;
        xinputDirect = direct;
        saveXInput(direct);
        logChange("XInput source -> " + (direct ? "Direct" : "Wine") + (xinputSwitchable ? "" : " (next launch)"));
        if (!xinputSwitchable) {
            addNote(NOTE_XINPUT);
            publish();
            return;
        }
        nextLaunchOnly.remove(NOTE_XINPUT);
        markPending();
    }

    private void onDInputDirect(boolean direct) {
        if (direct == dinputDirect) return;
        dinputDirect = direct;
        saveDInputDirect(direct);
        if (dinputSwitchable) {
            // live: the DLLs read dinput_mode at their next call, no reconnect
            BannerinSessionControl.writeDInputMode(BannerinDInput.liveMode(direct), BannerinDInput.DINPUT_FLAG_FORWARD_AVAILABLE);
            logChange("DirectInput source -> " + (direct ? "Direct" : "Wine") + " (live)");
        } else {
            logChange("DirectInput source -> " + (direct ? "Direct" : "Wine") + " (next launch)");
            if (direct) addNote(NOTE_DINPUT);
            else nextLaunchOnly.remove(NOTE_DINPUT);
        }
        publish();
    }

    private void onPacing(String value) {
        if (pacingLockedReason != null) return;
        StickPacing next = StickPacing.parse(value);
        if (next == null || next.equals(pacing)) return;
        pacing = next;
        savePacing(next);
        BannerinSessionControl.writeSessionControl(pacing, xinputMode, xinputFlags, false);
        logChange("Stick updates -> " + next.format() + " (live)");
        publish();
    }

    /** An in-game change: logcat, and the controller log when it is on. */
    private static void logChange(String line) {
        Log.i(TAG, line);
        ControllerLog.event("in game: " + line);
    }

    private void markPending() {
        pending = needsReconnect();
        main.removeCallbacks(autoReconnect);
        if (pending) main.postDelayed(autoReconnect, AUTO_RECONNECT_MS);
        publish();
    }

    private boolean needsReconnect() {
        boolean identityChange = !identity.equals(appliedIdentity) && !nextLaunchOnly.contains(NOTE_IDENTITY);
        boolean xinputChange = xinputSwitchable && xinputDirect != appliedXInputDirect;
        return identityChange || dinputVisible != appliedDInputVisible
                || dinputVibration != appliedDInputVibration || xinputChange;
    }

    private void reconnectNow() {
        main.removeCallbacks(autoReconnect);
        if (!needsReconnect()) {
            pending = false;
            publish();
            return;
        }
        pending = false;
        publish();
        winHandler.reconnectSlots(new SlotReconnector.Job() {
            // Read when the reconnect runs, so changes made meanwhile ride along.
            private String targetIdentity;
            private boolean targetDInput;

            @Override public boolean needsRegistry() {
                targetIdentity = nextLaunchOnly.contains(NOTE_IDENTITY) ? appliedIdentity : identity;
                targetDInput = dinputVisible;
                return !targetIdentity.equals(appliedIdentity) || targetDInput != appliedDInputVisible;
            }

            @Override public void registry(Runnable done) {
                JoystickRegistry.Desired desired = JoystickRegistry.desired(targetIdentity, targetDInput,
                        dinputLockedReason != null);
                LiveWineRegistry.apply(winHandler, driveC, desired, (ok, detail) -> done.run());
            }

            @Override public void applyInGap() {
                if (targetIdentity == null) needsRegistry();
                if (!targetIdentity.equals(appliedIdentity)) {
                    BannerinSessionControl.writeSlotIdentities(targetIdentity);
                    appliedIdentity = targetIdentity;
                }
                appliedDInputVisible = targetDInput;
                // Before the replug: BANNERIN reads the mode when the game opens the pad again.
                if (dinputVibration != appliedDInputVibration) {
                    appliedDInputVibration = dinputVibration;
                    BannerinSessionControl.writeFfMode(dinputVibration);
                }
                if (xinputSwitchable && xinputDirect != appliedXInputDirect) {
                    appliedXInputDirect = xinputDirect;
                    xinputMode = BannerinSessionControl.xinputModeFor(xinputDirect);
                    awaitingXInputStatus = true;
                    BannerinSessionControl.writeSessionControl(pacing, xinputMode, xinputFlags, pacingLockedReason != null);
                }
            }
        });
    }

    /** "Next launch": keep the session as it is; the saved values apply when the game starts again. */
    private void nextLaunch() {
        main.removeCallbacks(autoReconnect);
        pending = false;
        if (!identity.equals(appliedIdentity)) addNote(NOTE_IDENTITY);
        if (xinputDirect != appliedXInputDirect) addNote(NOTE_XINPUT);
        if (dinputVisible != appliedDInputVisible) addNote("DirectInput visibility applies on the next launch.");
        if (dinputVibration != appliedDInputVibration) addNote("DirectInput vibration applies on the next launch.");
        publish();
    }

    private void refreshNowHz() {
        int hz = 0;
        for (int slot : winHandler.getUsedSlotsSnapshot())
            hz = (int) Math.max(hz, BannerinWriter.getSlotStat(slot, BannerinWriter.STAT_READER_AXIS_HZ));
        if (hz != nowHz) {
            nowHz = hz;
            publish();
        }
    }

    private void addNote(String note) {
        if (!nextLaunchOnly.contains(note)) nextLaunchOnly.add(note);
    }

    private void publish() {
        XServerDialogState.INSTANCE.setPad(new XServerDialogState.PadState(
                true,
                identity,
                identityLockedReason,
                true,
                xinputDirect,
                xinputSwitchable,
                dinputVisible,
                dinputLockedReason,
                dinputVibration,
                vibrationLockedReason,
                pacing.format(),
                pacingLockedReason,
                nowHz,
                pending,
                reconnecting,
                new ArrayList<>(nextLaunchOnly),
                dinputDirect,
                dinputSwitchable));
    }

    // ── Saving: this game or the container, as the footer's "Save for" says (ControllerSaveTarget) ──

    private void saveIdentity(String value) {
        saveTarget.save(ControllerIdentity.EXTRA, value, () -> container.setControllerIdentity(value));
    }

    private void saveDInput(boolean visible) {
        saveTarget.saveDInput(visible);
    }

    private void saveDInputVibration(boolean on) {
        saveTarget.save(DInputVibration.EXTRA, on ? "1" : "0",
                () -> container.putExtra(DInputVibration.EXTRA, DInputVibration.containerExtra(on)));
    }

    // Both sources are one setting, "Direct controller" (core.DirectController): the in-game row flips both.
    private void saveXInput(boolean direct) {
        saveDirect(direct);
    }

    private void saveDInputDirect(boolean direct) {
        saveDirect(direct);
    }

    private void saveDirect(boolean direct) {
        if (shortcut != null && (shortcut.hasExtra(BannerinXInput.EXTRA_KEY) || shortcut.hasExtra(BannerinDInput.EXTRA_KEY))) {
            // the old per-API values would otherwise still decide for this game
            shortcut.removeExtra(BannerinXInput.EXTRA_KEY);
            shortcut.removeExtra(BannerinDInput.EXTRA_KEY);
            shortcut.saveData();
        }
        saveTarget.save(com.winlator.star.core.DirectController.EXTRA, direct ? "1" : "0", () -> container.setDirectController(direct));
    }

    private void savePacing(StickPacing value) {
        saveTarget.save(StickPacing.EXTRA, value.format(), () -> container.putExtra(StickPacing.EXTRA, value.format()));
    }
}
