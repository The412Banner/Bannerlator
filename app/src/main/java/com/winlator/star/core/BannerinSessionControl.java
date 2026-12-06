package com.winlator.star.core;

import android.util.Log;

import com.winlator.star.inputcontrols.BannerinWriter;

/**
 * The app's writes into BANNERIN's control block (format minor 5): each slot's identity, read by the
 * evdev layer when a reader attaches (so a reconnect presents a new identity), and the session control,
 * read live by the readers (stick pacing) and by the XInput DLLs (Direct / forward / hidden), plus
 * DirectInput vibration, read when a reader attaches. One place, used at launch (before the guest
 * starts) and from the in-game menu.
 */
public final class BannerinSessionControl {
    private static final String TAG = "BannerinControl";

    private BannerinSessionControl() {}

    /** Every slot's identity (generic included: an explicit generic beats the env fallback). */
    public static void writeSlotIdentities(String identity) {
        for (int slot = 0; slot < BannerinWriter.MAX_SLOTS; slot++) {
            BannerinWriter.setSlotIdentity(slot,
                    ControllerIdentity.SLOT_BUSTYPE,
                    ControllerIdentity.slotVendor(identity, slot),
                    ControllerIdentity.slotProduct(identity, slot),
                    ControllerIdentity.SLOT_VERSION,
                    identity,
                    ControllerIdentity.slotName(identity, slot));
        }
        Log.i(TAG, "slot identity: " + ControllerIdentity.describe(identity));
    }

    /**
     * Pacing and XInput mode for the session. {@code pacingFromEnv}: BANNERIN_AXIS_* are set in the env
     * vars, so the readers keep using those (mode 0 = unset/env).
     */
    public static void writeSessionControl(StickPacing pacing, int xinputMode, int xinputFlags, boolean pacingFromEnv) {
        int axisMode = BannerinWriter.AXIS_MODE_UNSET, axisHz = 0, autoMax = 0;
        if (!pacingFromEnv) {
            switch (pacing.mode) {
                case StickPacing.MODE_FIXED: axisMode = BannerinWriter.AXIS_MODE_FIXED; axisHz = pacing.hz; break;
                case StickPacing.MODE_OFF: axisMode = BannerinWriter.AXIS_MODE_UNPACED; break;
                default: axisMode = BannerinWriter.AXIS_MODE_AUTO; autoMax = pacing.hz; break;
            }
        }
        BannerinWriter.setSessionControl(axisMode, axisHz, autoMax, xinputMode, xinputFlags);
        Log.i(TAG, "session control: pacing " + (pacingFromEnv ? "from env vars" : pacing.format())
                + ", xinput mode " + xinputMode + " flags " + xinputFlags);
    }

    /**
     * DirectInput vibration (core.DInputVibration) for every slot: readers take it when a pad is
     * opened, so write it before the guest starts, and before a reconnect's replug in-game.
     * BANNERIN_DINPUT_FF in the guest's env wins over it.
     */
    public static void writeFfMode(boolean on) {
        applyFfMode(DInputVibration.ffMode(on));
        Log.i(TAG, "DirectInput vibration: " + (on ? "on" : "off"));
    }

    private static void applyFfMode(int mode) {
        try {
            BannerinWriter.setFfMode(mode);
        } catch (UnsatisfiedLinkError e) {
            // libbannerin.so missing or older than the force-feedback API: the readers keep their default.
            Log.w(TAG, "DirectInput vibration: setFfMode unavailable", e);
        }
    }

    /**
     * The DirectInput DLL's mode (core.BannerinDInput) for every slot: before the guest starts, and
     * in-game for a live switch (the DLL reads it at its next call).
     */
    public static void writeDInputMode(int mode, int flags) {
        try {
            BannerinWriter.setDInputMode(mode, flags);
            Log.i(TAG, "DirectInput source: " + BannerinDInput.modeName(mode) + ", flags " + flags);
        } catch (UnsatisfiedLinkError e) {
            // libbannerin.so older than the DirectInput mode: the DLL keeps its default (direct)
            Log.w(TAG, "DirectInput source: setDInputMode unavailable", e);
        }
    }

    /**
     * No identity and no session settings: the readers go by their environment (FAKE_EVDEV_IDENTITY,
     * BANNERIN_AXIS_*). For the Linux runtime session, which sets its own env. The record outlives a
     * session in this process, so without this a Linux launch after a Wine game would present that
     * game's identity and pacing. Call it before the slots' discovery nodes are made.
     */
    public static void resetForEnv() {
        for (int slot = 0; slot < BannerinWriter.MAX_SLOTS; slot++) {
            BannerinWriter.clearSlotIdentity(slot);
        }
        BannerinWriter.setSessionControl(BannerinWriter.AXIS_MODE_UNSET, 0, 0,
                BannerinWriter.XINPUT_MODE_UNSET, 0);
        applyFfMode(DInputVibration.FF_MODE_UNSET);
        writeDInputMode(BannerinDInput.DINPUT_MODE_UNSET, 0);
        Log.i(TAG, "control block cleared: identity, pacing and DirectInput vibration from the env vars");
    }

    /** The XInput mode for a live Direct/Wine choice, when the session can switch. */
    public static int xinputModeFor(boolean direct) {
        return BannerinXInput.liveMode(direct);
    }
}
