#!/usr/bin/env bash
# Regression tests for the pendant's power-off path (3.0.26): System OFF is entered only with a verified
# wake source (the button, read back from the hardware; the charger input VIN as a second source), any
# failure after the radio is down ends in a cold reboot, the shutdown runs on its own thread with the
# watchdog gated on it, the 0xDE 0xAD write is gone, and the low-cell shutdown needs 3 readings.
#
# Usage: ./power_policy_test.sh [--release DIR]
# Always: host-compiles and runs omi/firmware/omi/tests/host/test_power_policy.c (CC, default gcc; a bare
# `cc` on this host is the session launcher, not a compiler; this is the behavioural test) and checks
# button.c / dock_wake.c / transport.c / main.c / omi.conf with STATIC source guards (text tripwires that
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
CORE="$OMI/src/lib/core"
CONF="$OMI/omi.conf"
TRANSPORT="$CORE/transport.c"
BUTTON="$CORE/button.c"
DOCK="$CORE/dock_wake.c"
POLICY="$CORE/power_policy.h"
MAIN="$OMI/src/main.c"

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

# line number of the first match of a fixed string in a text block (empty when absent)
line_of() { grep -nF -- "$1" <<<"$2" | head -1 | cut -d: -f1; }

# 1. host unit test of the pure policy header
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
if "${CC:-gcc}" -std=c11 -Wall -Wextra -Werror -iquote "$CORE" "$OMI/tests/host/test_power_policy.c" -o "$tmp/t" 2>"$tmp/cc.err"; then
    "$tmp/t" >"$tmp/run.out" 2>&1
    rc=$?
    judge "host unit test (power_policy.h)" "$rc" "$(tail -3 "$tmp/run.out" | tr '\n' ' ')"
else
    judge "host unit test compiles" 1 "$(head -3 "$tmp/cc.err" | tr '\n' ' ')"
fi

# 2. control characteristic: one 1-byte opcode, the legacy 2-byte power-off write is gone
ctl="$(awk '/^static ssize_t control_write_handler\(/,/^}/' "$TRANSPORT")"
[[ -n "$ctl" ]] && ! grep -qiE '0xDE|0xAD' <<<"$ctl"; judge "control_write_handler has no 0xDE 0xAD branch" $?
grep -qF 'if (len != 1) {' <<<"$ctl"; judge "control_write_handler accepts only a 1-byte opcode" $?
act="$(awk '/^static void control_action_handler\(/,/^}/' "$TRANSPORT")"
grep -qF 'turnoff_all();' <<<"$act"; judge "opcode 0x02 still reaches turnoff_all" $?
grep -qF 'k_work_delayable_is_pending(&control_action_work) || power_shutdown_in_progress()' <<<"$ctl"
judge "a control write is refused while a power-off is in progress" $?
grep -qF 'control_pending_op != CONTROL_OP_POWER_OFF && power_shutdown_in_progress()' <<<"$act"
judge "a queued reboot or factory reset is dropped once a power-off has started" $?

# 3. shutdown runs on its own thread; callers only post a request
[[ "$(grep -cE '^K_THREAD_DEFINE\(power_off_tid, ' "$BUTTON")" == 1 ]]; judge "power-off thread defined once" $?
[[ "$(grep -cE 'shutdown_device\(' "$BUTTON")" == 2 ]] && grep -qF 'shutdown_device(shutdown_critical, shutdown_cause);' "$BUTTON"
judge "shutdown_device is called only from the power-off thread" $?
all_body="$(awk '/^void turnoff_all\(void\)/,/^}/' "$BUTTON")"
crit_body="$(awk '/^void turnoff_critical\(void\)/,/^}/' "$BUTTON")"
[[ "$(grep -c 'power_off_request(' <<<"$all_body")" == 1 && "$(grep -c 'power_off_request(' <<<"$crit_body")" == 1 ]] &&
    ! grep -qE 'k_msleep|transport_off' <<<"$all_body$crit_body"
judge "turnoff_all / turnoff_critical only post a request" $?
grep -qF 'atomic_cas(&shutting_down, 0, 1)' "$BUTTON"; judge "one shutdown at a time (first request wins)" $?

# 4. arming: wake source verified before System OFF, callback removed first, failure reboots
sd="$(awk '/^static void shutdown_device\(/,/^}/' "$BUTTON")"
rm_l="$(line_of 'gpio_remove_callback(usr_btn.port, &button_cb_data);' "$sd")"
off_l="$(line_of 'rc = dock_wake_enter_system_off();' "$sd")"
dis_l="$(line_of 'gpio_pin_interrupt_configure_dt(&usr_btn, GPIO_INT_DISABLE);' "$sd")"
[[ -n "$rm_l" && -n "$off_l" && -n "$dis_l" && "$dis_l" -lt "$off_l" && "$rm_l" -lt "$off_l" ]]
judge "button interrupt and callback removed before arming" $? "disable=$dis_l remove=$rm_l arm=$off_l"
tail_after="$(sed -n "$((off_l + 1)),\$p" <<<"$sd")"
grep -qF 'power_off_abort_reboot();' <<<"$tail_after"; judge "a failed arm ends in a reboot" $?
abort_body="$(awk '/^static FUNC_NORETURN void power_off_abort_reboot\(void\)/,/^}/' "$BUTTON")"
grep -qF 'sys_reboot(SYS_REBOOT_COLD);' <<<"$abort_body"; judge "power_off_abort_reboot cold-reboots" $?
! grep -qE '^[[:space:]]*sys_poweroff\(\);' "$BUTTON"; judge "button.c never calls sys_poweroff itself" $?
[[ "$(grep -cE '^[[:space:]]*sys_poweroff\(\);' "$DOCK")" == 1 ]]; judge "sys_poweroff is called once, in dock_wake.c" $?
arm="$(awk '/^int dock_wake_enter_system_off\(void\)/,/^}/' "$DOCK")"
sense_l="$(line_of 'power_policy_sense_matches(button_want, sense_field(NRF_P0, usr_btn.pin))' "$arm")"
verdict_l="$(line_of 'power_policy_arm_verdict(button_armed, button_sense_ok) != POWER_OFF_ENTER_SYSTEM_OFF' "$arm")"
poff_l="$(grep -nE '^[[:space:]]*sys_poweroff\(\);' <<<"$arm" | head -1 | cut -d: -f1)"
[[ -n "$sense_l" && -n "$verdict_l" && -n "$poff_l" && "$sense_l" -lt "$verdict_l" && "$verdict_l" -lt "$poff_l" ]]
judge "SENSE read back and verdict taken before sys_poweroff" $? "sense=$sense_l verdict=$verdict_l poweroff=$poff_l"
grep -qF 'enum power_wake_level button_want = power_policy_button_wake(button_pressed > 0);' <<<"$arm"
judge "button wake level comes from the policy (held button wakes on release)" $?
grep -qF 'power_policy_vin_wake(vin_level >= 0, vin_level > 0)' <<<"$arm"; judge "VIN wake level comes from the policy" $?
grep -qF 'irq_lock()' <<<"$arm"; judge "arming runs with interrupts masked" $?

imu_l="$(line_of 'lsm6dsl_time_prepare_for_system_off();' "$sd")"
feed_l="$(awk -v s="${imu_l:-0}" 'NR > s && /watchdog_feed\(\);/ {print NR; exit}' <<<"$sd")"
cause_l="$(line_of 'app_settings_save_shutdown_cause(' "$sd")"
[[ -n "$imu_l" && -n "$feed_l" && -n "$cause_l" && "$imu_l" -lt "$feed_l" && "$feed_l" -lt "$cause_l" ]]
judge "watchdog fed after the IMU wait, before the cause save and the watchdog stop" $? "imu=$imu_l feed=$feed_l cause=$cause_l"

# 5. watchdog: the main loop stops feeding once a shutdown starts; the shutdown thread feeds it
loop="$(awk '/^    while \(1\) \{/,/^    }/' "$MAIN")"
[[ "$(grep -c 'watchdog_feed();' <<<"$loop")" == 1 ]] && grep -qF 'if (!power_shutdown_in_progress()) {' <<<"$loop"
judge "main loop feeds the watchdog only while no shutdown runs" $?
[[ "$(grep -c 'watchdog_feed();' "$MAIN")" == 1 ]]; judge "main.c has one watchdog_feed" $?
callers="$(grep -rlE 'watchdog_feed\(\);' "$OMI/src" --include=*.c | xargs -n1 basename | sort | tr '\n' ' ')"
[[ "$callers" == "button.c main.c " ]]; judge "watchdog_feed is called from button.c and main.c only" $? "$callers"

# 6. boot class and cause: BUILD_ASSERTed against the HAL, handed to transport and button before button_init
for bit in RESETPIN DOG0 SREQ LOCKUP OFF DOG1 CTRLAP; do
    grep -qF "BUILD_ASSERT(POWER_RESETREAS_$bit == NRF_RESET_RESETREAS_${bit}_MASK" "$MAIN"; judge "RESETREAS $bit pinned to the HAL mask" $?
done
bc_l="$(grep -nF 'button_set_boot_class(boot_class);' "$MAIN" | head -1 | cut -d: -f1)"
bi_l="$(grep -nF 'ret = button_init();' "$MAIN" | head -1 | cut -d: -f1)"
[[ -n "$bc_l" && -n "$bi_l" && "$bc_l" -lt "$bi_l" ]]; judge "boot class given to the button before button_init" $? "set=$bc_l init=$bi_l"
grep -qF 'transport_set_boot_cause((uint8_t) boot_class, last_shutdown_cause);' "$MAIN"; judge "boot class and shutdown cause handed to transport" $?

# 7. power-down notice, strike restore, low cell, telemetry
grep -qE '^#define POWER_NOTICE_TYPE 0xF0' "$POLICY"; judge "notice type byte 0xF0 (never a telemetry version)" $?
grep -qE '^#define POWER_NOTICE_LEN 8$' "$POLICY"; judge "notice is 8 bytes" $?
notice_fn="$(awk '/^void transport_send_power_down_notice\(/,/^}/' "$TRANSPORT")"
notice="$(awk '/^static void power_notice_to_conn\(/,/^}/' "$TRANSPORT")"
grep -qF 'bt_conn_foreach(BT_CONN_TYPE_LE, power_notice_to_conn, &cause);' <<<"$notice_fn" && ! grep -qF 'current_connection' <<<"$notice_fn$notice"
judge "notice goes through bt_conn_foreach (own reference; current_connection never read)" $?
grep -qF 'static uint8_t notice[POWER_NOTICE_LEN];' <<<"$notice" && grep -qF 'static struct bt_gatt_notify_params params;' <<<"$notice"
judge "notice buffer and notify params are static (outlive the notify call)" $?
grep -qF 'bt_gatt_notify_cb(conn, &params)' <<<"$notice" && grep -qF 'k_sem_take(&power_notice_sent_sem, K_MSEC(300))' <<<"$notice" &&
    grep -qF 'bt_gatt_is_subscribed(conn, &audio_service.attrs[TELEMETRY_ATTR_INDEX], BT_GATT_CCC_NOTIFY)' <<<"$notice" &&
    grep -qF 'info.state != BT_CONN_STATE_CONNECTED' <<<"$notice" && ! grep -qF 'bt_conn_unref' <<<"$notice"
judge "notice: connected and subscribed peers only, bounded 300 ms wait, no extra unref" $?
restore="$(awk '/^void transport_restore_boot_strikes\(void\)/,/^}/' "$TRANSPORT")"
c_l="$(line_of 'k_work_cancel_delayable_sync(&link_strikes_clear_work' "$restore")"
s_l="$(line_of 'power_policy_strikes_to_restore(' "$restore")"
[[ -n "$c_l" && -n "$s_l" && "$c_l" -lt "$s_l" ]]; judge "strike restore cancels the 5 minute clear first" $? "cancel=$c_l restore=$s_l"
sd_notice="$(line_of 'transport_send_power_down_notice(cause);' "$sd")"
sd_restore="$(line_of 'transport_restore_boot_strikes();' "$sd")"
sd_off="$(line_of 'transport_off();' "$sd")"
[[ -n "$sd_notice" && -n "$sd_restore" && -n "$sd_off" && "$sd_restore" -lt "$sd_notice" && "$sd_notice" -lt "$sd_off" ]]
judge "shutdown: restore strikes, send notice, then transport_off" $? "restore=$sd_restore notice=$sd_notice off=$sd_off"
bat="$(awk '/^void broadcast_battery_level\(/,/^}/' "$TRANSPORT" | tail -n +2)"
grep -qF 'power_policy_low_cell_step(&low_cell_count, battery_millivolt, CONFIG_OMI_BATTERY_CRITICAL_MV,' <<<"$bat" &&
    grep -qF 'turnoff_critical();' <<<"$bat" && ! grep -qF 'turnoff_all();' <<<"$bat"
judge "low cell: 3-reading step then turnoff_critical (no single-reading turnoff_all)" $?
grep -qF 'payload[TELEMETRY_PAYLOAD_SIZE] = telemetry_boot_class;' "$TRANSPORT" &&
    grep -qF 'payload[TELEMETRY_PAYLOAD_SIZE + 1] = telemetry_last_shutdown_cause;' "$TRANSPORT"
judge "telemetry bytes 20 and 21 carry boot class and last shutdown cause" $?

# 8. config
[[ "$(grep -cE '^CONFIG_BT_DIS_FW_REV_STR=' "$CONF")" == 1 && "$(conf_value CONFIG_BT_DIS_FW_REV_STR "$CONF")" == '"3.0.26"' ]]
judge "omi.conf DIS firmware revision 3.0.26 exactly once" $?
[[ "$(conf_value CONFIG_POWEROFF "$CONF")" == y ]]; judge "omi.conf enables CONFIG_POWEROFF" $?
grep -qF 'src/lib/core/dock_wake.c' "$OMI/CMakeLists.txt"; judge "CMake builds dock_wake.c" $?
grep -qF 'gpios = <&gpio1 6 GPIO_ACTIVE_HIGH>;' "$OMI/app.overlay"; judge "app.overlay: VIN sense on P1.06, active high" $?

# 9. optional: the built configuration
if [[ -n "$release_dir" ]]; then
    cfg="$(ls "$release_dir"/app_*.config 2>/dev/null | head -1)"
    if [[ -z "$cfg" ]]; then
        judge "release .config present" 1 "$release_dir"
    else
        [[ "$(conf_value CONFIG_BT_DIS_FW_REV_STR "$cfg")" == '"3.0.26"' ]]; judge "release DIS version 3.0.26" $?
        [[ "$(conf_value CONFIG_POWEROFF "$cfg")" == y ]]; judge "release CONFIG_POWEROFF=y" $?
        [[ "$(conf_value CONFIG_BT_DIS_FW_REV_STR "$cfg")" == "$(conf_value CONFIG_BT_DIS_FW_REV_STR "$CONF")" ]]
        judge "release DIS version matches omi.conf" $?
    fi
fi

echo "power_policy_test: $pass passed, $fail failed"
[[ "$fail" == 0 ]]
