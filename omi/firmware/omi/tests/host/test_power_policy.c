/* Host unit test for src/lib/core/power_policy.h (pure C, no Zephyr). Run by power_policy_test.sh:
 *   gcc -std=c11 -Wall -Wextra -Werror -iquote src/lib/core tests/host/test_power_policy.c && ./a.out */
#include <stdio.h>
#include <string.h>

#include "link_policy.h"
#include "power_policy.h"

static int failures;

#define CHECK(cond)                                               \
    do {                                                          \
        if (!(cond)) {                                            \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                           \
        }                                                         \
    } while (0)

static void test_button_wake(void)
{
    /* active-low button: a press is a physical low, so a held button arms HIGH (wake on release) */
    CHECK(power_policy_button_wake(true) == POWER_WAKE_HIGH);
    CHECK(power_policy_button_wake(false) == POWER_WAKE_LOW);
}

static void test_vin_wake(void)
{
    /* opposite its current level, never the level it already has */
    CHECK(power_policy_vin_wake(true, true) == POWER_WAKE_LOW);   /* on the charger: wake on unplug */
    CHECK(power_policy_vin_wake(true, false) == POWER_WAKE_HIGH); /* off the charger: wake on plug */
    CHECK(power_policy_vin_wake(false, true) == POWER_WAKE_NONE); /* unreadable pin: nothing armed */
    CHECK(power_policy_vin_wake(false, false) == POWER_WAKE_NONE);
}

static void test_release_wait(void)
{
    CHECK(power_policy_release_wait_continue(true, 0));
    CHECK(power_policy_release_wait_continue(true, POWER_RELEASE_WAIT_MS - POWER_RELEASE_POLL_MS));
    CHECK(!power_policy_release_wait_continue(true, POWER_RELEASE_WAIT_MS)); /* stuck button: stop, wake on release */
    CHECK(!power_policy_release_wait_continue(false, 0));                    /* released: nothing to wait for */
}

static void test_sense(void)
{
    CHECK(power_policy_sense_for(POWER_WAKE_HIGH) == POWER_SENSE_HIGH);
    CHECK(power_policy_sense_for(POWER_WAKE_LOW) == POWER_SENSE_LOW);
    CHECK(power_policy_sense_for(POWER_WAKE_NONE) == POWER_SENSE_DISABLED);
    CHECK(power_policy_sense_matches(POWER_WAKE_LOW, 3));
    CHECK(power_policy_sense_matches(POWER_WAKE_HIGH, 2));
    CHECK(!power_policy_sense_matches(POWER_WAKE_LOW, 0));  /* silently failed write: the strand case */
    CHECK(!power_policy_sense_matches(POWER_WAKE_LOW, 2));  /* armed at the wrong level */
    CHECK(!power_policy_sense_matches(POWER_WAKE_HIGH, 3));
    CHECK(power_policy_sense_matches(POWER_WAKE_NONE, 0));
    CHECK(!power_policy_sense_matches(POWER_WAKE_NONE, 3));
}

static void test_arm_verdict(void)
{
    CHECK(power_policy_arm_verdict(true, true) == POWER_OFF_ENTER_SYSTEM_OFF);
    CHECK(power_policy_arm_verdict(true, false) == POWER_OFF_REBOOT);  /* armed but readback mismatch */
    CHECK(power_policy_arm_verdict(false, true) == POWER_OFF_REBOOT);  /* could not arm the button */
    CHECK(power_policy_arm_verdict(false, false) == POWER_OFF_REBOOT); /* no wake source: reboot, never sleep */
}

static void test_boot_class(void)
{
    CHECK(power_policy_boot_class(0) == POWER_BOOT_POWER_ON);
    CHECK(power_policy_boot_class(POWER_RESETREAS_OFF) == POWER_BOOT_OFF_WAKE);
    CHECK(power_policy_boot_class(POWER_RESETREAS_DOG0) == POWER_BOOT_WATCHDOG);
    CHECK(power_policy_boot_class(POWER_RESETREAS_DOG1) == POWER_BOOT_WATCHDOG);
    CHECK(power_policy_boot_class(POWER_RESETREAS_LOCKUP) == POWER_BOOT_LOCKUP);
    CHECK(power_policy_boot_class(POWER_RESETREAS_RESETPIN) == POWER_BOOT_PIN);
    CHECK(power_policy_boot_class(POWER_RESETREAS_SREQ) == POWER_BOOT_SOFT);
    CHECK(power_policy_boot_class(POWER_RESETREAS_CTRLAP) == POWER_BOOT_DEBUGGER);
    CHECK(power_policy_boot_class(1u << 24) == POWER_BOOT_OTHER); /* NFC field detect */
    /* accumulated bits: the OFF wake explains the boot even after an MCUboot swap set SREQ */
    CHECK(power_policy_boot_class(POWER_RESETREAS_OFF | POWER_RESETREAS_SREQ) == POWER_BOOT_OFF_WAKE);
    CHECK(power_policy_boot_class(POWER_RESETREAS_DOG0 | POWER_RESETREAS_SREQ) == POWER_BOOT_WATCHDOG);
    CHECK(power_policy_boot_class(POWER_RESETREAS_LOCKUP | POWER_RESETREAS_RESETPIN) == POWER_BOOT_LOCKUP);
    CHECK(power_policy_boot_class(POWER_RESETREAS_RESETPIN | POWER_RESETREAS_SREQ) == POWER_BOOT_PIN);
}

static void test_button_filter(void)
{
    bool ignoring;

    /* wake press still down at init: swallowed until released once */
    ignoring = power_policy_button_ignore_at_boot(POWER_BOOT_OFF_WAKE, true);
    CHECK(ignoring);
    CHECK(!power_policy_button_filter(&ignoring, true));
    CHECK(!power_policy_button_filter(&ignoring, true));
    CHECK(ignoring);
    CHECK(!power_policy_button_filter(&ignoring, false)); /* released: the ignore clears */
    CHECK(!ignoring);
    CHECK(power_policy_button_filter(&ignoring, true)); /* the next press is a real gesture */
    CHECK(!power_policy_button_filter(&ignoring, false));

    /* wake tap already over at init: armed by the wake reason, cleared by the first released sample */
    ignoring = power_policy_button_ignore_at_boot(POWER_BOOT_OFF_WAKE, false);
    CHECK(ignoring);
    CHECK(!power_policy_button_filter(&ignoring, false));
    CHECK(!ignoring);

    /* ordinary boot, button up: no filter */
    ignoring = power_policy_button_ignore_at_boot(POWER_BOOT_WATCHDOG, false);
    CHECK(!ignoring);
    CHECK(power_policy_button_filter(&ignoring, true));

    /* ordinary boot with the button held (does not depend on the reset reason) */
    ignoring = power_policy_button_ignore_at_boot(POWER_BOOT_POWER_ON, true);
    CHECK(ignoring);
}

static void test_strike_restore(void)
{
    uint8_t out = 99;

    CHECK(power_policy_strikes_to_restore(false, false, 0, &out) && out == 0); /* first boot of an image */
    CHECK(power_policy_strikes_to_restore(false, false, 1, &out) && out == 1);
    CHECK(power_policy_strikes_to_restore(false, false, LINK_POLICY_STRIKE_LIMIT - 1, &out) &&
          out == LINK_POLICY_STRIKE_LIMIT - 1);
    out = 99;
    CHECK(!power_policy_strikes_to_restore(true, false, 2, &out) && out == 99); /* after the 5 minute clear */
    CHECK(!power_policy_strikes_to_restore(false, true, 3, &out) && out == 99); /* safe mode: nothing taken */
    CHECK(!power_policy_strikes_to_restore(true, true, 3, &out) && out == 99);
}

static void test_low_cell(void)
{
    uint8_t count = 0;

    /* two lows are not enough; the third shuts down */
    CHECK(!power_policy_low_cell_step(&count, 3400, 3500, false, true) && count == 1);
    CHECK(!power_policy_low_cell_step(&count, 3400, 3500, false, true) && count == 2);
    CHECK(power_policy_low_cell_step(&count, 3400, 3500, false, true) && count == 3);
    /* a good reading restarts the run */
    count = 2;
    CHECK(!power_policy_low_cell_step(&count, 3500, 3500, false, true) && count == 0);
    /* charging restarts the run and never shuts down, however low the cell */
    count = 2;
    CHECK(!power_policy_low_cell_step(&count, 3000, 3500, true, true) && count == 0);
    /* a failed charging read holds the count and never authorizes a shutdown (no stale "not charging") */
    count = 2;
    CHECK(!power_policy_low_cell_step(&count, 3000, 3500, false, false) && count == 2);
    /* the counter saturates instead of wrapping to a false "good" */
    count = 255;
    CHECK(power_policy_low_cell_step(&count, 3000, 3500, false, true) && count == 255);
}

static void test_notice(void)
{
    uint8_t n[POWER_NOTICE_LEN];

    power_policy_encode_notice(n, POWER_CAUSE_REQUESTED, 3987, 561222);
    /* 3987 = 0x0F93, 561222 = 0x0008 9046 */
    const uint8_t want_req[POWER_NOTICE_LEN] = {0xF0, 0x01, 0x93, 0x0F, 0x46, 0x90, 0x08, 0x00};
    CHECK(memcmp(n, want_req, sizeof(n)) == 0);
    power_policy_encode_notice(n, POWER_CAUSE_BATTERY_CRITICAL, 3480, 0xA1B2C3D4u);
    const uint8_t want_crit[POWER_NOTICE_LEN] = {0xF0, 0x02, 0x98, 0x0D, 0xD4, 0xC3, 0xB2, 0xA1};
    CHECK(memcmp(n, want_crit, sizeof(n)) == 0);
    /* shorter than the 18 bytes a relay parser needs, and byte 0 is never a telemetry version (1, 2, ...) */
    CHECK(POWER_NOTICE_LEN < 18);
    CHECK(POWER_NOTICE_TYPE > 0x7F);
}

static void test_telemetry_len(void)
{
    CHECK(power_policy_telemetry_len(23) == 20); /* default ATT MTU: exact v2 record */
    CHECK(power_policy_telemetry_len(24) == 20); /* 21 is never sent */
    CHECK(power_policy_telemetry_len(25) == 22);
    CHECK(power_policy_telemetry_len(247) == 22);
    CHECK(power_policy_telemetry_len(0) == 20);
}

int main(void)
{
    test_button_wake();
    test_vin_wake();
    test_release_wait();
    test_sense();
    test_arm_verdict();
    test_boot_class();
    test_button_filter();
    test_strike_restore();
    test_low_cell();
    test_notice();
    test_telemetry_len();

    if (failures) {
        printf("power_policy host test: %d failures\n", failures);
        return 1;
    }
    printf("power_policy host test: all passed\n");
    return 0;
}
