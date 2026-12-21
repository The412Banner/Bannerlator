package com.winlator.star.winhandler;

abstract class RequestCodes {
    public static final byte EXIT = 0;
    public static final byte INIT = 1;
    public static final byte EXEC = 2;
    public static final byte KILL_PROCESS = 3;
    public static final byte LIST_PROCESSES = 4;
    public static final byte GET_PROCESS = 5;
    public static final byte SET_PROCESS_AFFINITY = 6;
    public static final byte MOUSE_EVENT = 7;
    public static final byte GET_GAMEPAD = 8;
    public static final byte GET_GAMEPAD_STATE = 9;
    public static final byte RELEASE_GAMEPAD = 10;
    public static final byte KEYBOARD_EVENT = 11;
    public static final byte BRING_TO_FRONT = 12;
    public static final byte CURSOR_POS_FEEDBACK = 13;
    /** BANNERIN-XInput (Direct XInput) rumble: "BXR1", slot u8, low/high-frequency motor u16 LE
     *  (raw XInput 0..65535), duration ms u16 LE; 12 bytes with the code. Sent by the guest DLL
     *  (app/src/main/cpp/bannerin/xinput) only when the motors change, plus a refresh while running.
     *  BANNERIN-DInput's force-feedback engine sends the same plus a 13th byte, the source (2). */
    public static final byte XINPUT_RUMBLE = 14;
    /** BANNERIN-XInput status: "BXS1", requested mode u8, mode now u8, ok u8, control gen u32 LE,
     *  flags u32 LE, pid u32 LE, build u8; 21 bytes with the code. Sent when a control-block change
     *  (Direct / forward / hidden) has been applied in a process. */
    public static final byte XINPUT_STATUS = 16;
    /** The soft keyboard's text for the focused window: count u8, then that many UTF-16LE units (at
     *  most 30). winhandler.exe types a character on its key when the layout has one (Shift at most),
     *  else as Unicode input; editing keys come in the text (WaylandTextInput.GuestText). */
    public static final byte TYPE_TEXT = 17;
    /** From winhandler.exe: the focused window shows a text cursor (u8 1) or not (0), then its
     *  rectangle x, y, w, h (i32 LE, guest screen pixels), then flags u8 (WinHandler.TEXT_TAPPED,
     *  WinHandler.TEXT_OTHER_BOX). Sent when it changes while watched, and after a TEXT_TAP. */
    public static final byte TEXT_FOCUS = 18;
    /** Start (u8 1) or stop (0) the TEXT_FOCUS reports. */
    public static final byte TEXT_WATCH = 19;
    /** The user tapped the screen: winhandler.exe says in TEXT_FOCUS whether it was on the box with
     *  the text cursor. */
    public static final byte TEXT_TAP = 20;
}