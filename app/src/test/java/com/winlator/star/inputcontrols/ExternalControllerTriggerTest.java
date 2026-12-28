package com.winlator.star.inputcontrols;

import org.junit.Test;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class ExternalControllerTriggerTest {
    private static boolean hasButtonBit(ExternalController controller, int buttonIdx) {
        return (controller.state.buttons & (1 << buttonIdx)) != 0;
    }

    @Test
    public void digitalOnlyTriggersSurviveStickMotionEvents() {
        ExternalController controller = new ExternalController();

        // Nintendo Switch Pro Controller: digital L2/R2 KeyEvents, no analog trigger axes.
        controller.applyDigitalTrigger(true, true, false);
        assertEquals(1.0f, controller.state.triggerL, 0.0f);
        assertTrue(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        // Stick MotionEvent reports 0 on analog trigger axes; must not wipe held digital L2.
        controller.applyAnalogTriggers(0.0f, 0.0f, false, false);
        assertEquals(1.0f, controller.state.triggerL, 0.0f);
        assertTrue(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));

        // Hold digital R2 while L2 stays held, then release L2 only.
        controller.applyDigitalTrigger(false, true, false);
        controller.applyAnalogTriggers(0.0f, 0.0f, false, false);
        assertEquals(1.0f, controller.state.triggerR, 0.0f);
        assertTrue(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        controller.applyDigitalTrigger(true, false, false);
        assertEquals(0.0f, controller.state.triggerL, 0.0f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertEquals(1.0f, controller.state.triggerR, 0.0f);
        assertTrue(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        controller.applyDigitalTrigger(false, false, false);
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));
    }

    @Test
    public void analogControllerIgnoresDigitalKeyEventsAndKeepsSmoothValues() {
        ExternalController controller = new ExternalController();

        // DualSense/Xbox: analog trigger axes present; partial pull must not jump to 1.0 on KeyEvent.
        controller.applyAnalogTriggers(0.35f, 0.6f, true, true);
        controller.applyDigitalTrigger(true, true, true);
        controller.applyDigitalTrigger(false, true, true);
        assertEquals(0.35f, controller.state.triggerL, 0.001f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertEquals(0.6f, controller.state.triggerR, 0.001f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        controller.applyAnalogTriggers(1.0f, 1.0f, true, true);
        assertTrue(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertTrue(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        controller.applyAnalogTriggers(0.0f, 0.0f, true, true);
        assertEquals(0.0f, controller.state.triggerL, 0.0f);
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));
    }

    @Test
    public void switchingFromDigitalToAnalogClearsStaleDigitalLatch() {
        ExternalController controller = new ExternalController();

        // Shared controllerTestController instance: digital L2/R2 held, then analog pad reports 0.
        controller.applyDigitalTrigger(true, true, false);
        controller.applyDigitalTrigger(false, true, false);
        controller.applyAnalogTriggers(0.0f, 0.0f, true, true);
        assertEquals(0.0f, controller.state.triggerL, 0.0f);
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        // Synthetic analog events with null device (deviceHasAnalog=false) still zero out on release.
        controller.applyAnalogTriggers(0.5f, 0.4f, false, false);
        assertEquals(0.5f, controller.state.triggerL, 0.001f);
        assertEquals(0.4f, controller.state.triggerR, 0.001f);
        controller.applyAnalogTriggers(0.0f, 0.0f, false, false);
        assertEquals(0.0f, controller.state.triggerL, 0.0f);
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
    }

    @Test
    public void nonZeroAnalogSampleOverridesHeldDigitalTrigger() {
        ExternalController controller = new ExternalController();
        controller.applyDigitalTrigger(true, true, false);
        controller.applyDigitalTrigger(false, true, false);

        // If analog values > 0 arrive even without MotionRange, analog takes over cleanly.
        controller.applyAnalogTriggers(0.4f, 0.25f, false, false);
        assertEquals(0.4f, controller.state.triggerL, 0.001f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_L2));
        assertEquals(0.25f, controller.state.triggerR, 0.001f);
        assertFalse(hasButtonBit(controller, ExternalController.IDX_BUTTON_R2));

        // Releasing analog axis back to 0 clears state because digital latch was cleared.
        controller.applyAnalogTriggers(0.0f, 0.0f, false, false);
        assertEquals(0.0f, controller.state.triggerL, 0.0f);
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
    }

    @Test
    public void stateResetOrCopyClearsStaleDigitalLatch() {
        ExternalController controller = new ExternalController();
        controller.applyDigitalTrigger(true, true, false);
        controller.applyDigitalTrigger(false, true, false);

        // Focus loss / ControllerTest reset wipes GamepadState directly.
        controller.state.reset();
        controller.state.triggerL = 0.5f;
        controller.state.triggerR = 0.5f;

        // Next neutral MotionEvent must clear stale digital latch and zero copied analog state.
        controller.applyAnalogTriggers(0.0f, 0.0f, false, false);
        assertEquals(0.0f, controller.state.triggerL, 0.0f);
        assertEquals(0.0f, controller.state.triggerR, 0.0f);
    }
}
