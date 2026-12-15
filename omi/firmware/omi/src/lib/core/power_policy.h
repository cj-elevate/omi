/*
 * Pure power-off / System OFF wake decisions (no Zephyr types), shared by button.c, dock_wake.c,
 * transport.c, main.c and the host-compiled unit test (tests/host/test_power_policy.c, run by
 * power_policy_test.sh). 3.0.26, design D7 (voice-gateway docs/plans/pendant-power-off/design.md).
 *
 * The one rule behind most of this file: never enter System OFF without a verified wake source,
 * and never leave a half-off pendant. Any failure after the radio is down ends in a cold reboot
 * (the pendant comes back working); only a button wake that was armed AND read back from the
 * hardware lets the routine reach sys_poweroff().
 *
 * - Wake sources: the button (always) and the charger input VIN (P1.06 through a 10k/10k divider;
 *   proven wired by the 3.0.26-diag image). A wake source is a physical level on a pin; nRF GPIO
 *   SENSE wakes System OFF when the pin is AT that level, so a source armed at the level the pin
 *   already has wakes at once. The button is active low (a press is a physical low): pressed ->
 *   arm HIGH (wake on release), released -> arm LOW (wake on press). VIN is armed at the level
 *   opposite to its current one: plugging in (or, if it was on the charger at power-off,
 *   unplugging) wakes the pendant and it boots fully (a deliberate recovery path: no OTA while
 *   off and no probe on the board).
 * - Strike restore: every boot adds a boot strike that 5 minutes of uptime clears. A deliberate
 *   power-off is not a crash, so before it the boot-time count is put back, but only while the
 *   5 minute clear has not run (after it the saved count is already 0, or LIMIT - 1 in safe mode,
 *   and restoring the boot-time count would raise it).
 * - Low cell: 3 consecutive readings under the threshold while NOT charging (a failed charging
 *   read holds the count: a stale "not charging" must not authorize a shutdown).
 * - Notice: one 8-byte notification on the telemetry characteristic just before the disconnect
 *   (docs/fleet_inventory.md "Power-off (3.0.26)"). A relay that parses telemetry drops anything
 *   shorter than 18 bytes, so an old relay never misreads it.
 */
#ifndef POWER_POLICY_H
#define POWER_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- wake arming ---------------------------------------------------------------------- */

enum power_wake_level {
    POWER_WAKE_NONE = 0, /* source not armed */
    POWER_WAKE_HIGH = 1, /* wakes when the pin is physically high */
    POWER_WAKE_LOW = 2,  /* wakes when the pin is physically low */
};

/* nRF GPIO PIN_CNF.SENSE field values (nrf5340 GPIO): 0 disabled, 2 high, 3 low. */
#define POWER_SENSE_DISABLED 0u
#define POWER_SENSE_HIGH 2u
#define POWER_SENSE_LOW 3u

/* Longest wait for a held button to be released before arming (wake on release then). */
#define POWER_RELEASE_WAIT_MS 60000
#define POWER_RELEASE_POLL_MS 50

/* Button wake level for the active-low button: [pressed] (a physical low) arms HIGH. */
static inline enum power_wake_level power_policy_button_wake(bool pressed)
{
    return pressed ? POWER_WAKE_HIGH : POWER_WAKE_LOW;
}

/* VIN wake level: opposite its current level; an unreadable pin arms nothing. */
static inline enum power_wake_level power_policy_vin_wake(bool vin_valid, bool vin_high)
{
    if (!vin_valid) {
        return POWER_WAKE_NONE;
    }
    return vin_high ? POWER_WAKE_LOW : POWER_WAKE_HIGH;
}

/* True while the release wait should keep waiting ([waited_ms] already spent). */
static inline bool power_policy_release_wait_continue(bool pressed, int waited_ms)
{
    return pressed && waited_ms < POWER_RELEASE_WAIT_MS;
}

/* PIN_CNF.SENSE value that arms [want]. */
static inline uint32_t power_policy_sense_for(enum power_wake_level want)
{
    switch (want) {
    case POWER_WAKE_HIGH:
        return POWER_SENSE_HIGH;
    case POWER_WAKE_LOW:
        return POWER_SENSE_LOW;
    case POWER_WAKE_NONE:
    default:
        return POWER_SENSE_DISABLED;
    }
}

/* True when the SENSE field read back from the hardware is the one [want] needs. A silently
 * failed SENSE write is the strand case (no DETECT ever asserts), so this gates sys_poweroff. */
static inline bool power_policy_sense_matches(enum power_wake_level want, uint32_t sense_field)
{
    return sense_field == power_policy_sense_for(want);
}

enum power_off_verdict {
    POWER_OFF_ENTER_SYSTEM_OFF = 0,
    POWER_OFF_REBOOT = 1,
};

/*
 * Go / no-go for System OFF. Only a button wake that was armed and verified lets the pendant
 * sleep; anything else reboots. A VIN wake that failed to arm is dropped before this call (the
 * button wake alone is enough), but it never makes a failed button wake acceptable.
 */
static inline enum power_off_verdict power_policy_arm_verdict(bool button_armed, bool button_sense_ok)
{
    return (button_armed && button_sense_ok) ? POWER_OFF_ENTER_SYSTEM_OFF : POWER_OFF_REBOOT;
}

/* ---- shutdown causes and boot classes ---------------------------------------------------- */

enum power_cause {
    POWER_CAUSE_NONE = 0,
    POWER_CAUSE_REQUESTED = 1,        /* control characteristic opcode 0x02 */
    POWER_CAUSE_BATTERY_CRITICAL = 2, /* 3 consecutive low readings, not charging */
};

enum power_boot_class {
    POWER_BOOT_POWER_ON = 0, /* no reset-reason bit: first power-up or a brown-out */
    POWER_BOOT_PIN = 1,
    POWER_BOOT_WATCHDOG = 2,
    POWER_BOOT_SOFT = 3,
    POWER_BOOT_LOCKUP = 4,
    POWER_BOOT_OFF_WAKE = 5, /* System OFF wake (button or charger: RESETREAS cannot tell which) */
    POWER_BOOT_OTHER = 6,
    POWER_BOOT_DEBUGGER = 7,
};

/* nRF5340 application RESETREAS bit positions (RESET_RESETREAS_*_Pos); main.c BUILD_ASSERTs them
 * against the HAL masks. */
#define POWER_RESETREAS_RESETPIN (1u << 0)
#define POWER_RESETREAS_DOG0 (1u << 1)
#define POWER_RESETREAS_CTRLAP (1u << 2)
#define POWER_RESETREAS_SREQ (1u << 3)
#define POWER_RESETREAS_LOCKUP (1u << 4)
#define POWER_RESETREAS_OFF (1u << 5)
#define POWER_RESETREAS_DOG1 (1u << 25)

/*
 * Classifies the RESETREAS snapshot. Bits accumulate until cleared, so the order is priority:
 * a System OFF wake first (it explains the boot), then watchdog, lockup, pin, soft (the MCUboot
 * swap reboot also sets SREQ), debugger, anything else.
 */
static inline enum power_boot_class power_policy_boot_class(uint32_t resetreas)
{
    if (resetreas == 0) {
        return POWER_BOOT_POWER_ON;
    }
    if (resetreas & POWER_RESETREAS_OFF) {
        return POWER_BOOT_OFF_WAKE;
    }
    if (resetreas & (POWER_RESETREAS_DOG0 | POWER_RESETREAS_DOG1)) {
        return POWER_BOOT_WATCHDOG;
    }
    if (resetreas & POWER_RESETREAS_LOCKUP) {
        return POWER_BOOT_LOCKUP;
    }
    if (resetreas & POWER_RESETREAS_RESETPIN) {
        return POWER_BOOT_PIN;
    }
    if (resetreas & POWER_RESETREAS_SREQ) {
        return POWER_BOOT_SOFT;
    }
    if (resetreas & POWER_RESETREAS_CTRLAP) {
        return POWER_BOOT_DEBUGGER;
    }
    return POWER_BOOT_OTHER;
}

/* ---- post-wake button debounce ------------------------------------------------------------- */

/*
 * The press that woke the pendant (or a button held through boot) is not a gesture. While
 * [*ignoring] is set the button reads as released; the first released sample clears it. Returns
 * the pressed state the gesture code should see.
 */
static inline bool power_policy_button_filter(bool *ignoring, bool pressed)
{
    if (*ignoring) {
        if (!pressed) {
            *ignoring = false;
        }
        return false;
    }
    return pressed;
}

/* The filter starts armed after a System OFF wake, or when the button is already down at init. */
static inline bool power_policy_button_ignore_at_boot(enum power_boot_class boot, bool pressed_at_init)
{
    return boot == POWER_BOOT_OFF_WAKE || pressed_at_init;
}

/* ---- boot strikes ------------------------------------------------------------------------- */

/*
 * Whether a deliberate power-off writes the boot-time strike count back, and which. Only while the
 * 5 minute clear has not run, and not in safe mode (a safe-mode boot saved nothing, so there is
 * nothing to take back). A strike that was never saved (boot save failed) is also harmless to
 * rewrite: [boot_stored] is the count read from flash before this boot's increment.
 */
static inline bool power_policy_strikes_to_restore(bool clear_ran, bool safe_mode, uint8_t boot_stored,
                                                   uint8_t *out)
{
    if (clear_ran || safe_mode) {
        return false;
    }
    *out = boot_stored;
    return true;
}

/* ---- low cell ----------------------------------------------------------------------------- */

#define POWER_LOW_CELL_READINGS 3

/*
 * One battery reading. [*count] is the run of consecutive low readings. Returns true when the
 * critical shutdown is due. [charging_known] false (the charging pin could not be read) leaves
 * the count alone and never authorizes a shutdown; charging, or a good reading, restart the run.
 */
static inline bool power_policy_low_cell_step(uint8_t *count, uint16_t mv, uint16_t threshold_mv,
                                              bool charging, bool charging_known)
{
    if (!charging_known) {
        return false;
    }
    if (charging || mv >= threshold_mv) {
        *count = 0;
        return false;
    }
    if (*count < 255) {
        (*count)++;
    }
    return *count >= POWER_LOW_CELL_READINGS;
}

/* ---- power-down notice -------------------------------------------------------------------- */

#define POWER_NOTICE_LEN 8
#define POWER_NOTICE_TYPE 0xF0 /* record type byte: never a telemetry version */

/* One 8-byte notice: 0xF0, cause, battery mV (u16 LE), uptime_s (u32 LE). */
static inline void power_policy_encode_notice(uint8_t *out, enum power_cause cause, uint16_t battery_mv,
                                              uint32_t uptime_s)
{
    out[0] = POWER_NOTICE_TYPE;
    out[1] = (uint8_t)cause;
    out[2] = (uint8_t)(battery_mv & 0xFF);
    out[3] = (uint8_t)(battery_mv >> 8);
    out[4] = (uint8_t)(uptime_s & 0xFF);
    out[5] = (uint8_t)((uptime_s >> 8) & 0xFF);
    out[6] = (uint8_t)((uptime_s >> 16) & 0xFF);
    out[7] = (uint8_t)((uptime_s >> 24) & 0xFF);
}

/* ---- telemetry record length ----------------------------------------------------------------- */

#define POWER_TELEMETRY_LEN_V2 20
#define POWER_TELEMETRY_LEN_BOOT 22 /* v2 plus byte 20 boot class, byte 21 last shutdown cause */
#define POWER_ATT_HEADER 3

/* A notification carries at most ATT MTU - 3 bytes: 22 only fits an MTU of 25 or more, and a
 * default-MTU (23) client keeps the exact v2 record. Never 21. */
static inline size_t power_policy_telemetry_len(uint16_t att_mtu)
{
    return (size_t)att_mtu >= (size_t)(POWER_TELEMETRY_LEN_BOOT + POWER_ATT_HEADER) ? POWER_TELEMETRY_LEN_BOOT
                                                                                    : POWER_TELEMETRY_LEN_V2;
}

#endif /* POWER_POLICY_H */
