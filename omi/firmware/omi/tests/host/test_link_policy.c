/* Host unit test for src/lib/core/link_policy.h (pure C, no Zephyr). Run by link_policy_test.sh:
 *   gcc -std=c11 -Wall -Wextra -Werror -iquote src/lib/core tests/host/test_link_policy.c && ./a.out */
#include <stdio.h>

#include "link_policy.h"

static int failures;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);      \
            failures++;                                                \
        }                                                              \
    } while (0)

static void test_needs_reassert(void)
{
    /* target 20 s, preferred max interval 15 ms (12 units) */
    CHECK(link_policy_needs_reassert(12, 400, 2000, 12));  /* pendant 3.0.23 params: 4 s */
    CHECK(link_policy_needs_reassert(12, 500, 2000, 12));  /* phone priority request: 5 s */
    CHECK(link_policy_needs_reassert(6, 500, 2000, 12));   /* phone service-discovery params */
    CHECK(link_policy_needs_reassert(24, 2000, 2000, 12)); /* right timeout, 30 ms interval */
    CHECK(link_policy_needs_reassert(13, 2000, 2000, 12)); /* one unit above the max */
    CHECK(link_policy_needs_reassert(12, 1999, 2000, 12)); /* one unit below the target */
    CHECK(!link_policy_needs_reassert(12, 2000, 2000, 12));
    CHECK(!link_policy_needs_reassert(6, 2000, 2000, 12));
    CHECK(!link_policy_needs_reassert(12, 3200, 2000, 12)); /* longer than asked is fine */
    /* safe mode target (4 s) */
    CHECK(!link_policy_needs_reassert(12, 400, LINK_POLICY_LEGACY_TIMEOUT_10MS, 12));
}

static void test_reassert_cap(void)
{
    CHECK(link_policy_reassert_allowed(0));
    CHECK(link_policy_reassert_allowed(LINK_POLICY_REASSERT_MAX - 1));
    CHECK(!link_policy_reassert_allowed(LINK_POLICY_REASSERT_MAX));
    CHECK(!link_policy_reassert_allowed(255));
}

static void test_boot_strikes(void)
{
    uint8_t next = 99;

    CHECK(!link_policy_boot_strikes(0, &next) && next == 1);
    CHECK(!link_policy_boot_strikes(LINK_POLICY_STRIKE_LIMIT - 1, &next) &&
          next == LINK_POLICY_STRIKE_LIMIT);
    CHECK(link_policy_boot_strikes(LINK_POLICY_STRIKE_LIMIT, &next) &&
          next == LINK_POLICY_STRIKE_LIMIT);
    CHECK(link_policy_boot_strikes(255, &next) && next == 255);
    CHECK(LINK_POLICY_STRIKE_LIMIT == 3);
    CHECK(LINK_POLICY_STRIKE_CLEAR_MS == 300000);
    CHECK(link_policy_strikes_after_uptime(false) == 0);
    CHECK(link_policy_strikes_after_uptime(true) == LINK_POLICY_STRIKE_LIMIT - 1);
}

/*
 * The boot-strike ladder as transport.c drives it: each boot reads the saved count, saves
 * [next] unless in safe mode, and a boot that lives 5 minutes saves strikes_after_uptime().
 * [save_ok] false models a failed settings save (the stored value stays as it was).
 */
static uint8_t stored_strikes;

static bool boot(bool lives_5_min, bool save_ok)
{
    uint8_t next;
    bool safe = link_policy_boot_strikes(stored_strikes, &next);

    if (!safe && save_ok) {
        stored_strikes = next;
    }
    if (lives_5_min && save_ok) {
        stored_strikes = link_policy_strikes_after_uptime(safe);
    }
    return safe;
}

static void test_strike_ladder(void)
{
    /* a connect crash loop: three short boots, then safe mode */
    stored_strikes = 0;
    CHECK(!boot(false, true) && !boot(false, true) && !boot(false, true));
    CHECK(boot(false, true)); /* a short safe-mode boot keeps safe mode */
    CHECK(boot(true, true) && stored_strikes == LINK_POLICY_STRIKE_LIMIT - 1);
    /* the next power cycle tries the policy once; still crashing -> safe mode again */
    CHECK(!boot(false, true) && stored_strikes == LINK_POLICY_STRIKE_LIMIT);
    CHECK(boot(true, true) && stored_strikes == LINK_POLICY_STRIKE_LIMIT - 1);

    /* three brown-outs on a flat battery, then a charged, healthy image */
    stored_strikes = 0;
    CHECK(!boot(false, true) && !boot(false, true) && !boot(false, true));
    CHECK(boot(true, true));   /* one safe-mode boot */
    CHECK(!boot(true, true));  /* the probe boot works */
    CHECK(stored_strikes == 0);
    CHECK(!boot(false, true)); /* back to normal: a single short boot is one strike */

    /* a failed save never engages safe mode by itself (bit5 reports it) */
    stored_strikes = 0;
    CHECK(!boot(false, false) && !boot(false, false) && !boot(false, false) && !boot(false, false));
    CHECK(stored_strikes == 0);
    /* a failed decay save in safe mode keeps safe mode on the next boot (fails safe) */
    stored_strikes = LINK_POLICY_STRIKE_LIMIT;
    CHECK(boot(true, false) && boot(false, true));
}

static void test_pack_radio(void)
{
    uint8_t out[2] = {0, 0};

    link_policy_pack_radio(out, true, 3, LINK_RADIO_FLAG_TX_POWER_READ);
    CHECK(out[0] == 3 && out[1] == LINK_RADIO_FLAG_TX_POWER_READ);
    link_policy_pack_radio(out, true, -8, LINK_RADIO_FLAG_TX_POWER_READ | LINK_RADIO_FLAG_TX_POWER_DYN);
    CHECK(out[0] == 0xF8 && out[1] == 0x03);
    link_policy_pack_radio(out, false, 3, LINK_RADIO_FLAG_SAFE_MODE | LINK_RADIO_FLAG_SUPERVISION_OK);
    CHECK(out[0] == LINK_POLICY_TX_POWER_UNKNOWN && out[1] == 0x18);
    /* stable wire bits (docs/export/ble-telemetry-protocol.md in voice-gateway) */
    CHECK(LINK_RADIO_FLAG_TX_POWER_READ == 0x01 && LINK_RADIO_FLAG_TX_POWER_DYN == 0x02);
    CHECK(LINK_RADIO_FLAG_SAFE_MODE == 0x08 && LINK_RADIO_FLAG_SUPERVISION_OK == 0x10);
    CHECK(LINK_RADIO_FLAG_STRIKES_UNSAVED == 0x20);
}

static void test_legacy_constants(void)
{
    CHECK(LINK_POLICY_LEGACY_TIMEOUT_10MS == 400);
    CHECK(LINK_POLICY_LEGACY_MAX_INTERVAL == 24);
    CHECK(LINK_POLICY_REASSERT_MAX == 4 && LINK_POLICY_REASSERT_DELAY_MS == 2000);
}

int main(void)
{
    test_needs_reassert();
    test_reassert_cap();
    test_boot_strikes();
    test_strike_ladder();
    test_pack_radio();
    test_legacy_constants();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("link_policy host tests: all checks passed\n");
    return 0;
}
