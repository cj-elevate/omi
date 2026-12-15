#!/usr/bin/env bash
# Regression tests for the pendant's BLE link policy (3.0.24): 20 s supervision timeout owned by
# the pendant (re-asserted when the phone overwrites it), read-only TX power telemetry (v2 record),
# and the boot-strike link safe mode. Every pendant drop is a supervision timeout at the edge of
# sensitivity; a fade shorter than the timeout no longer ends the link. 3.0.25: safe mode refuses
# GAP PPCP reads, the strike record is read by a stable prefix (unreadable keeps the guard armed),
# a failed re-assert send is retried within its budget, and bit5 follows the last strike save.
#
# Usage: ./link_policy_test.sh [--release DIR]
# Always: host-compiles and runs omi/firmware/omi/tests/host/test_link_policy.c (CC, default gcc;
# a bare `cc` on this host is the session launcher, not a compiler; this is the behavioural test)
# and checks omi.conf / transport.c / settings.c with STATIC source guards (text tripwires that
# keep the wiring to the tested decisions; they prove no behaviour). With --release DIR (a
# dfu_images/<ver>/ dir holding app_<ver>.config) it also checks the built configuration.

set -uo pipefail

release_dir=""
case "${1:-}" in
    "") ;;
    --release) release_dir="${2:-}"; [[ -n "$release_dir" ]] || { echo "usage: $0 [--release DIR]" >&2; exit 2; } ;;
    *) echo "usage: $0 [--release DIR]" >&2; exit 2 ;;
esac

HERE="$(cd "$(dirname "$0")" && pwd)"
OMI="$HERE/omi/firmware/omi"
CONF="$OMI/omi.conf"
TRANSPORT="$OMI/src/lib/core/transport.c"
SETTINGS="$OMI/src/settings.c"

pass=0
fail=0

# judge <name> <condition-exit-code> [detail]
judge() {
    if [[ "$2" == 0 ]]; then
        pass=$((pass + 1))
        echo "PASS $1"
    else
        fail=$((fail + 1))
        echo "FAIL $1${3:+ ($3)}"
    fi
}

conf_value() { grep -E "^$1=" "$2" | sed "s/^$1=//"; }

# 1. host unit test of the pure policy header
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
if "${CC:-gcc}" -std=c11 -Wall -Wextra -Werror -iquote "$OMI/src/lib/core" "$OMI/tests/host/test_link_policy.c" -o "$tmp/t" 2>"$tmp/cc.err"; then
    "$tmp/t" >"$tmp/run.out" 2>&1
    rc=$?
    judge "host unit test (link_policy.h)" "$rc" "$(tail -3 "$tmp/run.out" | tr '\n' ' ')"
else
    judge "host unit test compiles" 1 "$(head -3 "$tmp/cc.err" | tr '\n' ' ')"
fi

# 2. omi.conf: one 20 s timeout inside the spec range, preferred interval and latency unchanged
n="$(grep -cE '^CONFIG_BT_PERIPHERAL_PREF_TIMEOUT=' "$CONF")"
t="$(conf_value CONFIG_BT_PERIPHERAL_PREF_TIMEOUT "$CONF")"
[[ "$n" == 1 && "$t" == 2000 ]]; judge "omi.conf PREF_TIMEOUT=2000 exactly once" $? "count=$n value=$t"
[[ "$(conf_value CONFIG_BT_PERIPHERAL_PREF_MIN_INT "$CONF")" == 6 && "$(conf_value CONFIG_BT_PERIPHERAL_PREF_MAX_INT "$CONF")" == 12 && "$(conf_value CONFIG_BT_PERIPHERAL_PREF_LATENCY "$CONF")" == 0 ]]
judge "omi.conf preferred interval 6-12, latency 0" $?
# spec: 10 <= timeout <= 3200 and timeout*10 ms > (1 + latency) * interval_max * 1.25 ms * 2
(( t >= 10 && t <= 3200 && t * 10 * 100 > 12 * 125 * 2 )); judge "supervision timeout inside the spec range" $?

# 3. transport.c: the timeout comes from the policy (no literal), telemetry v2 is 20 bytes,
#    TX power stays read-only, strikes are counted before Bluetooth starts
grep -q '\.timeout = link_target_timeout()' "$TRANSPORT"; judge "update params use link_target_timeout()" $?
! grep -qE '\.timeout = [0-9]+' "$TRANSPORT"; judge "no literal conn-param timeout in transport.c" $?
grep -q 'return link_safe_mode ? LINK_POLICY_LEGACY_TIMEOUT_10MS : CONFIG_BT_PERIPHERAL_PREF_TIMEOUT;' "$TRANSPORT"
judge "target timeout = Kconfig, legacy in safe mode" $?
size="$(grep -E '^#define TELEMETRY_PAYLOAD_SIZE ' "$TRANSPORT" | awk '{print $3}')"
[[ "$size" == 20 ]]; judge "telemetry payload 20 bytes (fits ATT MTU 23)" $? "size=$size"
grep -qE '^#define TELEMETRY_VERSION 2$' "$TRANSPORT"; judge "telemetry version 2" $?
! grep -q 'BT_HCI_OP_VS_WRITE_TX_POWER_LEVEL' "$TRANSPORT"; judge "no TX power write in this release" $?
start_line="$(grep -n '^int transport_start' "$TRANSPORT" | cut -d: -f1)"
strikes_line="$(awk -v s="$start_line" 'NR > s && /link_strikes_on_boot\(\);/ {print NR; exit}' "$TRANSPORT")"
enable_line="$(awk -v s="$start_line" 'NR > s && /bt_enable\(NULL\)/ {print NR; exit}' "$TRANSPORT")"
[[ -n "$strikes_line" && -n "$enable_line" && "$strikes_line" -lt "$enable_line" ]]
judge "boot strike counted before bt_enable" $? "strikes=$strikes_line enable=$enable_line"
! grep -qE 'if \(interval > 24\)' "$TRANSPORT"; judge "old in-callback re-request replaced" $?
grep -qE 'uint8_t payload\[POWER_TELEMETRY_LEN_BOOT\]' "$TRANSPORT"; judge "telemetry payload array sized by POWER_TELEMETRY_LEN_BOOT (3.0.26: 22 bytes at MTU >= 25)" $?
grep -qF 'BUILD_ASSERT(TELEMETRY_PAYLOAD_SIZE == POWER_TELEMETRY_LEN_V2,' "$TRANSPORT"; judge "v2 record length pinned to power_policy.h" $?
grep -qF 'power_policy_telemetry_len(bt_gatt_get_mtu(conn)));' "$TRANSPORT"; judge "telemetry notify length from the ATT MTU (never 21)" $?
# the 5-minute strike work is armed on both paths (outside the safe-mode branch) and decays through the policy
body="$(awk '/^static void link_strikes_on_boot\(void\)/,/^}/' "$TRANSPORT")"
[[ "$(grep -c 'k_work_reschedule(&link_strikes_clear_work' <<<"$body")" == 1 && "$(tail -2 <<<"$body" | head -1)" == *'k_work_reschedule(&link_strikes_clear_work'* ]]
judge "strike work armed once, after the safe-mode branch" $?
grep -q 'link_policy_strikes_after_uptime(link_safe_mode)' "$TRANSPORT"; judge "strike work saves strikes_after_uptime()" $?
# the link-policy handlers act only on their own held reference; disconnect waits for a running handler
handlers="$(awk '/^static void (param_reassert|tx_power)_work_handler\(struct k_work \*work\)$/,/^}/' "$TRANSPORT")"  # definitions, not the forward declarations
[[ "$(grep -c 'struct bt_conn \*conn = atomic_ptr_get(&link_work_conn);' <<<"$handlers")" == 2 ]] && ! grep -qE 'current_connection|bt_conn_(un)?ref' <<<"$handlers"
judge "work handlers read link_work_conn atomically only (no global, no ref churn)" $?
# k_work_reschedule/submit ignore a cancel in progress; k_work_schedule is refused during one (Zephyr kernel/work.c)
! grep -qE 'k_work_(reschedule|submit)' <<<"$handlers"; judge "no handler reschedules or submits a link work (cancel then clear holds)" $?
reassert_h="$(awk '/^static void param_reassert_work_handler\(struct k_work \*work\)$/,/^}/' "$TRANSPORT")"
txp_h="$(awk '/^static void tx_power_work_handler\(struct k_work \*work\)$/,/^}/' "$TRANSPORT")"
[[ "$(grep -vE '^[[:space:]]*(/\*|\*)' <<<"$handlers" | grep -c 'k_work_schedule')" == 1 && "$(grep -c 'k_work_schedule(&param_reassert_work, K_MSEC(LINK_POLICY_REASSERT_DELAY_MS));' <<<"$reassert_h")" == 1 ]] &&
    ! grep -qE 'k_work_(schedule|reschedule|submit)' <<<"$txp_h"
judge "the only handler-armed work is the re-assert arming itself with k_work_schedule" $?
grep -q 'if (!atomic_get(&link_works_stopped) && link_policy_reassert_retry(err, (uint8_t)used)) {' <<<"$reassert_h"
judge "re-assert retry gated by the stop flag and link_policy_reassert_retry()" $?
release="$(awk '/^static void link_works_release\(void\)$/,/^}/' "$TRANSPORT")"
c1="$(grep -n 'k_work_cancel_delayable_sync(&param_reassert_work' <<<"$release" | head -1 | cut -d: -f1)"
c2="$(grep -n 'k_work_cancel_delayable_sync(&tx_power_work' <<<"$release" | head -1 | cut -d: -f1)"
clr="$(grep -n '^    conn = atomic_ptr_clear(&link_work_conn);$' <<<"$release" | head -1 | cut -d: -f1)"
[[ -n "$c1" && -n "$c2" && -n "$clr" && "$c1" -lt "$clr" && "$c2" -lt "$clr" ]] && grep -q 'bt_conn_unref(conn);' <<<"$release" && [[ "$(grep -c 'bt_conn_unref' <<<"$release")" == 1 ]]
judge "release waits for both works, then one atomic clear hands the reference to one caller" $? "cancel=$c1,$c2 clear=$clr"
# link_work_conn is touched only through atomic_ptr_*: the declaration, one set (connect), two gets (handlers), one clear (release)
grep -qE '^static atomic_ptr_t link_work_conn = ATOMIC_PTR_INIT\(NULL\);$' "$TRANSPORT"; judge "link_work_conn declared atomic_ptr_t" $?
uses="$(grep -E 'link_work_conn' "$TRANSPORT" | grep -vE '^\s*(/?\*|//)')"
n_all="$(grep -oE 'link_work_conn' <<<"$uses" | wc -l)"
[[ "$(grep -oE 'atomic_ptr_set\(&link_work_conn, ' <<<"$uses" | wc -l)" == 1 && "$(grep -oE 'atomic_ptr_get\(&link_work_conn\)' <<<"$uses" | wc -l)" == 2 &&
   "$(grep -oE 'atomic_ptr_clear\(&link_work_conn\)' <<<"$uses" | wc -l)" == 1 && "$n_all" == 5 ]]
judge "link_work_conn has no plain read or write" $? "$n_all occurrences"
conn_body="$(awk '/^static void _transport_connected\(/,/^}/' "$TRANSPORT")"
r_line="$(grep -n 'link_works_release();' <<<"$conn_body" | head -1 | cut -d: -f1)"
s_line="$(grep -n 'atomic_ptr_set(&link_work_conn, bt_conn_ref(conn));' <<<"$conn_body" | head -1 | cut -d: -f1)"
[[ -n "$r_line" && -n "$s_line" && "$r_line" -lt "$s_line" ]] && grep -q 'bt_conn_unref(stale_work_conn);' <<<"$conn_body"
judge "connect releases before it publishes, and drops a stale reference" $? "release=$r_line set=$s_line"
# transport_off() stops the link works for good: the flag goes up before its release, a connect that publishes after that
# release drops its reference again, nothing schedules a link work once it is up, and no handler acts
k_line="$(grep -n 'if (atomic_get(&link_works_stopped)) {' <<<"$conn_body" | head -1 | cut -d: -f1)"
[[ -n "$k_line" && -n "$s_line" && "$k_line" -gt "$s_line" ]] && [[ "$(sed -n "$((k_line + 1))p" <<<"$conn_body")" == *'link_works_release();'* ]]
judge "connect re-checks the stop flag after it publishes" $? "set=$s_line check=$k_line"
grep -q 'if (!link_safe_mode && !atomic_get(&link_works_stopped)) {' <<<"$conn_body" && [[ "$(grep -c 'k_work_reschedule(&tx_power_work' <<<"$conn_body")" == 1 ]]
judge "connect schedules the TX power read only while not stopped" $?
upd="$(awk '/^static void _le_param_updated\(/,/^}/' "$TRANSPORT")"
grep -q 'if (!atomic_get(&link_works_stopped) &&' <<<"$upd" && [[ "$(grep -c 'k_work_reschedule(&param_reassert_work' <<<"$upd")" == 1 ]]
judge "param update schedules the re-assert only while not stopped" $?
[[ "$(grep -c 'if (!conn || link_safe_mode || atomic_get(&link_works_stopped)) {' <<<"$handlers")" == 2 ]]
judge "both handlers return once the link works are stopped" $?
[[ "$(grep -c 'atomic_set(&link_works_stopped' "$TRANSPORT")" == 1 ]]; judge "only transport_off sets the stop flag" $?
disc="$(awk '/^static void _transport_disconnected\(/,/^}/' "$TRANSPORT")"
grep -q 'link_works_release();' <<<"$disc"; judge "disconnect releases the link works" $?
off="$(awk '/^int transport_off\(/,/^}/' "$TRANSPORT")"
rel_line="$(grep -n 'link_works_release();' <<<"$off" | head -1 | cut -d: -f1)"
dis_line="$(grep -n 'err = bt_disable();' <<<"$off" | head -1 | cut -d: -f1)"
[[ -n "$rel_line" && -n "$dis_line" && "$rel_line" -lt "$dis_line" ]]
judge "transport_off releases the link works before bt_disable" $? "release=$rel_line disable=$dis_line"
stop_line="$(grep -n 'atomic_set(&link_works_stopped, 1);' <<<"$off" | head -1 | cut -d: -f1)"
[[ -n "$stop_line" && -n "$rel_line" && "$stop_line" -lt "$rel_line" ]]
judge "transport_off raises the stop flag before its release" $? "stop=$stop_line release=$rel_line"
! grep -qE 'link_works_release\(\);' <<<"$handlers"; judge "no handler calls link_works_release (self-wait)" $?

# 3.0.25 wiring (static): PPCP refusal registered on a safe-mode boot only, strike saves set bit5 from their own
# result, the settings handler classifies the record and never fails the load
[[ "$(grep -c '^CONFIG_BT_GATT_AUTHORIZATION_CUSTOM=y$' "$CONF")" == 1 ]]; judge "omi.conf enables GATT read authorization" $?
[[ "$(grep -rc 'bt_gatt_authorization_cb_register(' "$OMI/src" | awk -F: '{s += $2} END {print s}')" == 1 ]]
judge "one GATT authorization registration in the app" $?
body="$(awk '/^static void link_strikes_on_boot\(void\)/,/^}/' "$TRANSPORT")"
if_l="$(grep -n '^    if (link_safe_mode) {$' <<<"$body" | head -1 | cut -d: -f1)"
reg_l="$(grep -n 'bt_gatt_authorization_cb_register(&link_authorization_cb)' <<<"$body" | head -1 | cut -d: -f1)"
else_l="$(grep -n '^    } else {$' <<<"$body" | head -1 | cut -d: -f1)"
[[ -n "$if_l" && -n "$reg_l" && -n "$else_l" && "$if_l" -lt "$reg_l" && "$reg_l" -lt "$else_l" ]]
judge "PPCP read refusal registered inside the safe-mode branch only" $? "if=$if_l register=$reg_l else=$else_l"
auth="$(awk '/^static bool link_read_authorize\(/,/^}/' "$TRANSPORT")"
grep -q 'return link_policy_ppcp_readable(link_safe_mode, bt_uuid_cmp(attr->uuid, BT_UUID_GAP_PPCP) == 0);' <<<"$auth"
judge "authorization callback decides through link_policy_ppcp_readable on the PPCP value" $?
[[ "$(grep -c 'app_settings_save_link_strikes(' "$TRANSPORT")" == 1 ]] &&
    grep -q 'atomic_set(&link_strikes_unsaved, link_policy_strikes_stale_after_save(err));' "$TRANSPORT" &&
    ! grep -qE '^[[:space:]]+link_strikes_unsaved = ' "$TRANSPORT"
judge "every strike save sets bit5 from its own result (link_strikes_save)" $?
sset="$(awk '/^static int settings_set\(/,/^}/' "$SETTINGS")"
strk="$(awk '/settings_name_steq\(name, "link_strikes", &next\)/,/^    }$/' <<<"$sset")"
grep -q 'link_strikes_record = link_policy_strike_record_state(len, (long)prefix_read);' <<<"$strk" &&
    [[ "$(grep -c 'return ' <<<"$strk")" == 1 ]] && grep -q 'return 0;' <<<"$strk"
judge "settings handler classifies the strike record and consumes it (returns 0)" $?
grep -q 'return link_policy_stored_strikes(link_strikes_record, same_image, link_strikes.strikes);' "$SETTINGS"
judge "strike getter decides through link_policy_stored_strikes" $?

# 4. optional: the built configuration
if [[ -n "$release_dir" ]]; then
    cfg="$(ls "$release_dir"/app_*.config 2>/dev/null | head -1)"
    if [[ -z "$cfg" ]]; then
        judge "release .config present" 1 "$release_dir"
    else
        [[ "$(conf_value CONFIG_BT_PERIPHERAL_PREF_TIMEOUT "$cfg")" == 2000 ]]; judge "release PREF_TIMEOUT=2000" $?
        [[ "$(conf_value CONFIG_BT_DIS_FW_REV_STR "$cfg")" == "$(conf_value CONFIG_BT_DIS_FW_REV_STR "$CONF")" ]]
        judge "release DIS version matches omi.conf" $?
        [[ "$(conf_value CONFIG_BT_CONN_PARAM_UPDATE_TIMEOUT "$cfg")" == 5000 ]]; judge "release host param update timer 5 s" $?
        [[ "$(conf_value CONFIG_BT_GATT_AUTHORIZATION_CUSTOM "$cfg")" == y ]]; judge "release GATT read authorization built in" $?
    fi
fi

echo "link_policy_test: $pass passed, $fail failed"
[[ "$fail" == 0 ]]
