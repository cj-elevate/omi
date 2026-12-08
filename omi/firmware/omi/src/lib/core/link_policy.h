/*
 * Pure BLE link policy decisions (no Zephyr types), shared by transport.c and the
 * host-compiled unit test (tests/host/test_link_policy.c, run by link_policy_test.sh).
 *
 * - Connection-parameter re-assert: the Android central applies whichever parameter
 *   request lands last (its service-discovery fast params, the relay's priority request,
 *   then the pendant's own). The pendant re-asserts its preferred parameters when an
 *   update leaves the supervision timeout below target or the interval above the
 *   preferred maximum, a bounded number of times per connection.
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
 *   safe mode is not mitigated.
 * - Telemetry v2 radio bytes: byte 18 is the connection TX power in dBm (int8,
 *   LINK_POLICY_TX_POWER_UNKNOWN when not read), byte 19 the radio flags below.
 */
#ifndef LINK_POLICY_H
#define LINK_POLICY_H

#include <stdbool.h>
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
#define LINK_RADIO_FLAG_STRIKES_UNSAVED (1 << 5) /* a boot-strike record save failed during this boot */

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
