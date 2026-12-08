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

static void test_reassert_retry(void)
{
    /* a sent request is never retried here (its result comes back through le_param_updated) */
    CHECK(!link_policy_reassert_retry(0, 1));
    CHECK(!link_policy_reassert_retry(0, 0));
    /* a local send error is retried while the budget lasts; failed sends count against it */
    CHECK(link_policy_reassert_retry(-5, 1));
    CHECK(link_policy_reassert_retry(-12, LINK_POLICY_REASSERT_MAX - 1));
    CHECK(!link_policy_reassert_retry(-5, LINK_POLICY_REASSERT_MAX));
    CHECK(!link_policy_reassert_retry(-5, 255));
    /* four failed sends in a row: the retries stop after the budget, at most MAX sends */
    int sends = 0;
    for (uint8_t used = 1; used <= 10; used++) {
        sends++;
        if (!link_policy_reassert_retry(-5, used)) {
            break;
        }
    }
    CHECK(sends == LINK_POLICY_REASSERT_MAX);
}

static void test_ppcp_readable(void)
{
    CHECK(link_policy_ppcp_readable(false, true));  /* normal mode: PPCP (20 s) is the truth */
    CHECK(link_policy_ppcp_readable(false, false));
    CHECK(!link_policy_ppcp_readable(true, true));  /* safe mode asks for 4 s: never state 20 s */
    CHECK(link_policy_ppcp_readable(true, false));  /* every other attribute stays readable */
}

static void test_strike_record_state(void)
{
    const long v1 = LINK_STRIKE_RECORD_V1_LEN;

    CHECK(LINK_STRIKE_RECORD_FW_LEN == 16 && v1 == 17); /* the 3.0.24 layout on flash */
    CHECK(link_policy_strike_record_state(0, 0) == LINK_STRIKE_RECORD_NONE);
    CHECK(link_policy_strike_record_state(0, -5) == LINK_STRIKE_RECORD_NONE);
    CHECK(link_policy_strike_record_state(1, 0) == LINK_STRIKE_RECORD_UNREADABLE);
    CHECK(link_policy_strike_record_state(16, 0) == LINK_STRIKE_RECORD_UNREADABLE);
    CHECK(link_policy_strike_record_state(16, v1) == LINK_STRIKE_RECORD_UNREADABLE); /* the length decides */
    CHECK(link_policy_strike_record_state(17, v1) == LINK_STRIKE_RECORD_VALID);
    CHECK(link_policy_strike_record_state(17, v1 - 1) == LINK_STRIKE_RECORD_UNREADABLE); /* short read */
    CHECK(link_policy_strike_record_state(17, -5) == LINK_STRIKE_RECORD_UNREADABLE);     /* read error */
    /* a later layout that appends fields is read by its v1 prefix */
    CHECK(link_policy_strike_record_state(18, v1) == LINK_STRIKE_RECORD_VALID);
    CHECK(link_policy_strike_record_state(64, v1) == LINK_STRIKE_RECORD_VALID);
    CHECK(link_policy_strike_record_state(64, -5) == LINK_STRIKE_RECORD_UNREADABLE);
}

static void test_stored_strikes(void)
{
    const uint8_t armed = LINK_POLICY_STRIKE_LIMIT - 1;

    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_NONE, false, 0) == 0);
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_NONE, true, 3) == 0);
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_VALID, true, 0) == 0);
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_VALID, true, 2) == 2);
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_VALID, true, 255) == 255);
    /* another image's record (a new OTA, here 3.0.24's when 3.0.25 boots) counts 0 */
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_VALID, false, 3) == 0);
    /* a record that cannot be read never reads as 0: the guard stays armed */
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_UNREADABLE, true, 0) == armed);
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_UNREADABLE, false, 0) == armed);
    CHECK(link_policy_stored_strikes((enum link_strike_record)42, true, 3) == 0);
}

static void test_strikes_stale_after_save(void)
{
    CHECK(!link_policy_strikes_stale_after_save(0));
    CHECK(link_policy_strikes_stale_after_save(-5));
    CHECK(link_policy_strikes_stale_after_save(-28));
}

/*
 * The full record path as transport.c and settings.c drive it: settings_set classifies the
 * saved record, link_strikes_on_boot reads the effective count and saves [next] unless in safe
 * mode, and a boot that lives 5 minutes saves strikes_after_uptime(); every save sets bit5 to
 * its own failure. A save that succeeds leaves a valid record of this image.
 */
static enum link_strike_record rec_state;
static bool rec_this_image;
static uint8_t rec_count;
static bool bit5;

static void save(uint8_t n, bool ok)
{
    bit5 = link_policy_strikes_stale_after_save(ok ? 0 : -5);
    if (ok) {
        rec_state = LINK_STRIKE_RECORD_VALID;
        rec_this_image = true;
        rec_count = n;
    }
}

static bool record_boot(bool lives_5_min, bool boot_save_ok, bool clear_save_ok)
{
    uint8_t next;
    bool safe = link_policy_boot_strikes(link_policy_stored_strikes(rec_state, rec_this_image, rec_count), &next);

    bit5 = false; /* a new boot */
    if (!safe) {
        save(next, boot_save_ok);
    }
    if (lives_5_min) {
        save(link_policy_strikes_after_uptime(safe), clear_save_ok);
    }
    return safe;
}

static void test_record_ladder(void)
{
    /* OTA 3.0.24 -> 3.0.25: 3.0.24's valid record, even at the limit, never starts safe mode */
    rec_state = LINK_STRIKE_RECORD_VALID;
    rec_this_image = false;
    rec_count = LINK_POLICY_STRIKE_LIMIT;
    CHECK(!record_boot(true, true, true) && rec_this_image && rec_count == 0 && !bit5);

    /* an unreadable record keeps the guard armed: a crash loop reaches safe mode on the next boot */
    rec_state = LINK_STRIKE_RECORD_UNREADABLE;
    rec_this_image = false;
    rec_count = 0;
    CHECK(!record_boot(false, true, true) && rec_state == LINK_STRIKE_RECORD_VALID &&
          rec_count == LINK_POLICY_STRIKE_LIMIT);
    CHECK(record_boot(false, true, true));
    /* ...and a healthy boot over an unreadable record rewrites it valid at 0 */
    rec_state = LINK_STRIKE_RECORD_UNREADABLE;
    CHECK(!record_boot(true, true, true) && rec_state == LINK_STRIKE_RECORD_VALID && rec_count == 0);
    /* the old behaviour (unreadable read as 0) needed three more short boots: */
    CHECK(link_policy_stored_strikes(LINK_STRIKE_RECORD_UNREADABLE, false, 0) + 1 ==
          LINK_POLICY_STRIKE_LIMIT);

    /* bit5 follows the last save: a failed boot save, then a 5-minute save that succeeds */
    rec_state = LINK_STRIKE_RECORD_VALID;
    rec_this_image = true;
    rec_count = 0;
    bit5 = false;
    {
        uint8_t next;
        CHECK(!link_policy_boot_strikes(0, &next));
        save(next, false);
        CHECK(bit5 && rec_count == 0); /* this boot is not counted: reported */
        save(link_policy_strikes_after_uptime(false), true);
        CHECK(!bit5 && rec_count == 0); /* the record is right again: cleared */
    }
    /* a boot save that works and a 5-minute save that fails leaves bit5 set (the record is stale) */
    CHECK(!record_boot(true, true, false) && bit5 && rec_count == 1);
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
    test_reassert_retry();
    test_ppcp_readable();
    test_strike_record_state();
    test_stored_strikes();
    test_strikes_stale_after_save();
    test_record_ladder();
    test_pack_radio();
    test_legacy_constants();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("link_policy host tests: all checks passed\n");
    return 0;
}
