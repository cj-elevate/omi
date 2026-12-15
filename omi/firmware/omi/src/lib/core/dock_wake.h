/*
 * Charger-input (VIN, P1.06 through a 10k/10k divider) access for telemetry, and the final System OFF
 * arming step. The pure decisions live in power_policy.h (host-tested); this file is the hardware side.
 */
#ifndef DOCK_WAKE_H
#define DOCK_WAKE_H

/*
 * Physical level of the VIN sense pin: 1 = high (charger present: proven on the hardware by 3.0.26-diag),
 * 0 = low, negative errno when the pin is not available (no vin_detect_pin node, port not ready,
 * configure or read failure). Configures the pin as a plain input (no pull) on first use.
 */
int dock_wake_vin_read(void);

/*
 * Arms the System OFF wake sources and enters System OFF. Never returns on success.
 *
 * Call it last: radio, mic, SD and the watchdog are already down, the runtime button callback is
 * removed and the button has been given time to be released (a held button is handled here, not
 * waited for). Under irq_lock it disables SENSE on both pins, clears their latches, samples them,
 * arms the button at the level opposite to the one it holds (a held button wakes on release, so it
 * can never wake at once), reads the SENSE field back from the hardware, then arms VIN (opposite its
 * current level) as the second source, and only then calls sys_poweroff() with interrupts still
 * masked. A VIN source that fails to arm or read back is dropped; the button source is mandatory.
 *
 * Returns a negative errno ONLY when it did not enter System OFF (no verified button wake): interrupts
 * are unmasked again and the caller must reboot (no half-off pendant, no unwakeable pendant).
 */
int dock_wake_enter_system_off(void);

#endif /* DOCK_WAKE_H */
