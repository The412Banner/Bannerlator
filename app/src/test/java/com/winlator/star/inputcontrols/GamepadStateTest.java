package com.winlator.star.inputcontrols;

import org.junit.Test;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class GamepadStateTest {
    @Test
    public void triggerAxesCountAsPressedPastThreshold() {
        GamepadState state = new GamepadState();
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_L2));
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_R2));

        // Virtual gamepad writes triggerL/triggerR directly without setting buttons bits.
        state.triggerL = 1.0f;
        assertTrue(state.isPressed(ExternalController.IDX_BUTTON_L2));
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_R2));

        state.triggerL = 0.15f;
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_L2));

        state.triggerL = 0.16f;
        assertTrue(state.isPressed(ExternalController.IDX_BUTTON_L2));

        state.triggerL = 0.0f;
        state.triggerR = 0.5f;
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_L2));
        assertTrue(state.isPressed(ExternalController.IDX_BUTTON_R2));

        state.triggerR = 0.15f;
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_R2));
    }

    @Test
    public void digitalButtonBitsRemainIndependent() {
        GamepadState state = new GamepadState();
        state.setPressed(ExternalController.IDX_BUTTON_L2, true);
        assertTrue(state.isPressed(ExternalController.IDX_BUTTON_L2));

        state.setPressed(ExternalController.IDX_BUTTON_L1, true);
        assertTrue(state.isPressed(ExternalController.IDX_BUTTON_L1));
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_R1));

        state.reset();
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_L2));
        assertFalse(state.isPressed(ExternalController.IDX_BUTTON_L1));
    }
}
