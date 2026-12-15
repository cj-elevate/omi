/*
 * Pure BLE link policy decisions (no Zephyr types), shared by transport.c and the
 * host-compiled unit test (tests/host/test_link_policy.c, run by link_policy_test.sh).
 *
 * - Connection-parameter re-assert: the Android central applies whichever parameter
 *   request lands last (its service-discovery fast params, the relay's priority request,
 *   then the pendant's own). The pendant re-asserts its preferred parameters when an
 *   update leaves the supervision timeout below target or the interval above the
 *   preferred maximum, a bounded number of times per connection. A rejection by the phone
 *   comes back through le_param_updated with the unchanged values (NCS v2.9.0 hci_core.c
 *   le_conn_update_complete), which re-enters this path; a local send error brings no
 *   callback, so the re-assert retries it itself within the same budget (3.0.25).
 *   Limit: a local send error of the host's own deferred request 5 s after connect, or an
 *   L2CAP request the phone never answers, has no callback and is not retried.
 * - Boot strikes: overwrite-only MCUboot has no revert, so a new image that crash-loops
 *   on connect could only be recovered with a J-Link. Every boot of this image counts a
 *   strike that a 5 minute uptime clears; at LINK_POLICY_STRIKE_LIMIT strikes the image
 *   runs in link safe mode (the 3.0.23 connection behaviour) for that boot (latched at boot).
 *   A safe-mode boot that lasts 5 minutes leaves LINK_POLICY_STRIKE_LIMIT - 1 strikes, so
 *   the next boot tries the link policy once more and one more short boot returns to safe
 *   mode: three brown-out resets on a flat battery cost one boot of the policy, not the rest
 *   of the image's life, and a real crash loop costs one crash per power cycle.
 *   Limits: the 5 minutes run from boot, not from a connection (a crash on a connection that
 *   starts later is not counted); a crash before transport_start() or in code shared with
 *   safe mode is not mitigated. The strike record is read by a stable prefix, and a record
 *   that exists but cannot be read keeps the guard armed instead of reading as 0 strikes;
 *   a record whose bytes are corrupted at an intact length is not detected.
 * - GAP PPCP: Zephyr compiles it from CONFIG_BT_PERIPHERAL_PREF_* (20 s) into a const GAP
 *   service, so it cannot carry the safe-mode 4 s; a safe-mode boot refuses reads of it.
 * - Telemetry v2 radio bytes: byte 18 is the connection TX power in dBm (int8,
 *   LINK_POLICY_TX_POWER_UNKNOWN when not read), byte 19 the radio flags below.
 */
#ifndef LINK_POLICY_H
#define LINK_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 3.0.23 supervision timeout (4 s, 10 ms units): what link safe mode requests. */
#define LINK_POLICY_LEGACY_TIMEOUT_10MS 400
/* 3.0.23 re-request rule: interval above 30 ms (1.25 ms units). */
#define LINK_POLICY_LEGACY_MAX_INTERVAL 24

#define LINK_POLICY_REASSERT_MAX 4
#define LINK_POLICY_REASSERT_DELAY_MS 2000

#define LINK_POLICY_STRIKE_LIMIT 3
#define LINK_POLICY_STRIKE_CLEAR_MS (5 * 60 * 1000)
_Static_assert(LINK_POLICY_STRIKE_LIMIT >= 2, "the safe-mode decay leaves LIMIT - 1 strikes");

#define LINK_POLICY_TX_POWER_UNKNOWN 127

/* telemetry v2 byte 19 */
#define LINK_RADIO_FLAG_TX_POWER_READ   (1 << 0) /* HCI Read Transmit Power Level answered */
#define LINK_RADIO_FLAG_TX_POWER_DYN    (1 << 1) /* VS Read TX Power answered: dynamic control is live */
#define LINK_RADIO_FLAG_SAFE_MODE       (1 << 3) /* boot strikes reached the limit: 3.0.23 link behaviour */
#define LINK_RADIO_FLAG_SUPERVISION_OK  (1 << 4) /* last negotiated supervision timeout >= target */
#define LINK_RADIO_FLAG_STRIKES_UNSAVED (1 << 5) /* the last boot-strike record save failed: the saved count is stale */
/* Power-input pins sampled when the record is built (3.0.26-diag; kept in 3.0.26 so the field shows which
 * wake source a boot had): P1.06 charger-input sense high, charge-status pin low (charging). Bits 2 and 6 were
 * free; bit 7 stays free. */
#define LINK_RADIO_FLAG_VIN_HIGH        (1 << 2) /* VIN sense pin (P1.06) reads high */
#define LINK_RADIO_FLAG_CHARGING        (1 << 6) /* charge-status pin (P0.07) reads low: the charger IC is charging */

/*
 * True when the negotiated parameters miss the pendant's preference: the supervision
 * timeout is below target or the interval is above the preferred maximum. Latency is
 * left to the central (the phone's priority request uses latency 1; audio has data
 * every event, so latency costs nothing there).
 */
static inline bool link_policy_needs_reassert(uint16_t interval, uint16_t timeout,
                                              uint16_t target_timeout, uint16_t max_interval)
{
    return timeout < target_timeout || interval > max_interval;
}

/* True while this connection may still send a re-assert ([used] already sent). */
static inline bool link_policy_reassert_allowed(uint8_t used)
{
    return used < LINK_POLICY_REASSERT_MAX;
}

/*
 * True when a re-assert send that returned [send_err] should be tried again after
 * LINK_POLICY_REASSERT_DELAY_MS ([used] sends so far, this one included). Failed sends count
 * against the same budget, so a connection makes at most LINK_POLICY_REASSERT_MAX sends.
 */
static inline bool link_policy_reassert_retry(int send_err, uint8_t used)
{
    return send_err != 0 && link_policy_reassert_allowed(used);
}

/* True when a GAP PPCP read may be answered: always, except the PPCP value in link safe mode. */
static inline bool link_policy_ppcp_readable(bool safe_mode, bool is_ppcp)
{
    return !(safe_mode && is_ppcp);
}

/*
 * Boot-strike record (settings key omi/link_strikes). Layout v1: the DIS firmware string,
 * NUL padded to LINK_STRIKE_RECORD_FW_LEN bytes, then the strike count. It is a stable
 * prefix: a later layout may only append fields and keeps these two at these offsets with
 * this meaning, so every image reads any record at least LINK_STRIKE_RECORD_V1_LEN long.
 */
#define LINK_STRIKE_RECORD_FW_LEN 16
#define LINK_STRIKE_RECORD_V1_LEN (LINK_STRIKE_RECORD_FW_LEN + 1)

enum link_strike_record {
    LINK_STRIKE_RECORD_NONE,       /* no record, or a deleted one */
    LINK_STRIKE_RECORD_VALID,      /* the v1 prefix was read */
    LINK_STRIKE_RECORD_UNREADABLE, /* shorter than the v1 prefix, or the prefix read failed */
};

/*
 * Classifies a saved record of [len] bytes. [prefix_read] is what reading its first
 * LINK_STRIKE_RECORD_V1_LEN bytes returned (bytes read or a negative errno); it is ignored
 * when [len] is shorter, since nothing is read then.
 */
static inline enum link_strike_record link_policy_strike_record_state(size_t len, long prefix_read)
{
    if (len == 0) {
        return LINK_STRIKE_RECORD_NONE;
    }
    if (len < LINK_STRIKE_RECORD_V1_LEN || prefix_read != (long)LINK_STRIKE_RECORD_V1_LEN) {
        return LINK_STRIKE_RECORD_UNREADABLE;
    }
    return LINK_STRIKE_RECORD_VALID;
}

/*
 * Strikes this image counts from the saved record ([same_image]: its tag is this image's
 * DIS string). No record, or another image's (a new OTA), counts 0. A record that exists
 * but cannot be read counts LINK_POLICY_STRIKE_LIMIT - 1, never 0: the guard stays armed
 * (one more short boot engages safe mode) and a 5 minute boot rewrites a valid record.
 */
static inline uint8_t link_policy_stored_strikes(enum link_strike_record rec, bool same_image,
                                                 uint8_t strikes)
{
    switch (rec) {
    case LINK_STRIKE_RECORD_VALID:
        return same_image ? strikes : 0;
    case LINK_STRIKE_RECORD_UNREADABLE:
        return (uint8_t)(LINK_POLICY_STRIKE_LIMIT - 1);
    case LINK_STRIKE_RECORD_NONE:
    default:
        return 0;
    }
}

/*
 * Telemetry bit5 after a strike-record save that returned [save_err]: the saved count is
 * stale only while the last save failed, so a later save that succeeds clears it.
 */
static inline bool link_policy_strikes_stale_after_save(int save_err)
{
    return save_err != 0;
}

/*
 * Boot-strike decision. [stored] is the strike count saved for THIS image (0 when the
 * saved record belongs to another image or none exists). Returns true for link safe
 * mode; otherwise *next is the count to save before Bluetooth starts.
 */
static inline bool link_policy_boot_strikes(uint8_t stored, uint8_t *next)
{
    if (stored >= LINK_POLICY_STRIKE_LIMIT) {
        *next = stored;
        return true;
    }
    *next = (uint8_t)(stored + 1);
    return false;
}

/* Strike count to save once a boot reaches LINK_POLICY_STRIKE_CLEAR_MS of uptime. */
static inline uint8_t link_policy_strikes_after_uptime(bool safe_mode)
{
    return safe_mode ? (uint8_t)(LINK_POLICY_STRIKE_LIMIT - 1) : 0;
}

/* Writes telemetry v2 bytes 18-19 into [out] (two bytes). */
static inline void link_policy_pack_radio(uint8_t *out, bool tx_power_read, int8_t tx_power_dbm,
                                          uint8_t flags)
{
    out[0] = (uint8_t)(tx_power_read ? tx_power_dbm : (int8_t)LINK_POLICY_TX_POWER_UNKNOWN);
    out[1] = flags;
}

#endif /* LINK_POLICY_H */
