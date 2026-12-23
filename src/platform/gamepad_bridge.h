#ifndef OH2_GAMEPAD_BRIDGE_H
#define OH2_GAMEPAD_BRIDGE_H

#include <android/input.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ANativeActivity;

/*
 * Android gamepad / Xbox controller bridge.
 *
 * Layer 1: AInputEvent (AINPUT_SOURCE_GAMEPAD / AINPUT_SOURCE_JOYSTICK) ->
 *          per-device state snapshot, isolated from the UITouch path.
 * Layer 2: Objective-C GameController.framework object tree emulation
 *          (GCController / GCExtendedGamepad / GCControllerButtonInput /
 *          GCControllerAxisInput / GCControllerDirectionPad) + real
 *          NSNotificationCenter delivery for connect/disconnect notifications.
 *
 * Diagnostic logs (tag OH2_GAMEPAD) are silent unless the trigger file
 * "<bundle_root>/.oh2_gamepad_log" exists.
 */

void oh2_platform_gamepad_register(void);
void oh2_platform_gamepad_shutdown(void);
void oh2_platform_gamepad_set_activity(struct ANativeActivity *activity);

/* Returns 1 if the event belonged to a gamepad and was consumed. */
int  oh2_platform_gamepad_handle_input_event(const AInputEvent *event);

/* Periodic InputManager device enumeration (connect / disconnect sync). */
void oh2_platform_gamepad_poll(void);

int  oh2_platform_gamepad_connected_count(void);

#ifdef __cplusplus
}
#endif

#endif /* OH2_GAMEPAD_BRIDGE_H */
