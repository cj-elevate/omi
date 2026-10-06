#!/usr/bin/env bash
# Regression tests for the pendant's 1M-only PHY policy.
#
# The factory network core supports 2M, so only the PHY requests keep the link on 1M: the
# relay's and update_phy()'s. With CONFIG_BT_AUTO_PHY_UPDATE=y the Zephyr host also requests
# 2M on every connect (conn.c perform_auto_initiated_procedures), racing those 1M requests;
# 2M links dropped 2-4x more often at weak RSSI (2026-10-06). These checks keep that from
# coming back.
#
# Usage: ./phy_policy_test.sh [--source-only]
# By default the release checks are required: a missing release dir, .config, ELF or objdump
# fails. --source-only checks omi.conf and transport.c only (no build needed).
# RELEASE_DIR is a retained release dir with app_<ver>.config and app_<ver>_zephyr.elf
# (default: the newest dfu_images/<ver>/ in the main checkout). OBJDUMP overrides the
# toolchain objdump used for the image check.

set -uo pipefail

source_only=0
case "${1:-}" in
    "") ;;
    --source-only) source_only=1 ;;
    *) echo "usage: $0 [--source-only]" >&2; exit 2 ;;
esac

HERE="$(cd "$(dirname "$0")" && pwd)"
CONF="$HERE/omi/firmware/omi/omi.conf"
TRANSPORT="$HERE/omi/firmware/omi/src/lib/core/transport.c"
main_root="$(cd "$(git -C "$HERE" rev-parse --path-format=absolute --git-common-dir)/.." && pwd)"
RELEASE_DIR="${RELEASE_DIR:-$(ls -d "$main_root"/dfu_images/3.*/ 2>/dev/null | sort -V | tail -1)}"
RELEASE_DIR="${RELEASE_DIR%/}"
OBJDUMP="${OBJDUMP:-$(find "$HOME/ncs/toolchains" -name arm-zephyr-eabi-objdump -type f 2>/dev/null | head -1)}"

pass=0
fail=0

# judge <name> <condition-exit-code> [detail]
judge() {
    if [[ "$2" == 0 ]]; then
        pass=$((pass + 1))
        echo "ok   $1"
    else
        fail=$((fail + 1))
        echo "FAIL $1${3:+ ($3)}"
    fi
}

# Source config: auto PHY update is off, set exactly once.
n_off=$(grep -c '^CONFIG_BT_AUTO_PHY_UPDATE=n$' "$CONF")
n_any=$(grep -c '^CONFIG_BT_AUTO_PHY_UPDATE=' "$CONF")
[[ "$n_off" == 1 && "$n_any" == 1 ]]
judge "omi.conf sets CONFIG_BT_AUTO_PHY_UPDATE=n exactly once" $? "off=$n_off any=$n_any"

# Source: update_phy() still asks for 1M in both directions (the pendant's only PHY request).
body=$(sed -n '/^static void update_phy(struct bt_conn \*conn)$/,/^}/p' "$TRANSPORT")
[[ "$body" == *".pref_rx_phy = BT_GAP_LE_PHY_1M,"* && "$body" == *".pref_tx_phy = BT_GAP_LE_PHY_1M,"* ]]
judge "transport.c update_phy() requests 1M for rx and tx" $?

if (( source_only )); then
    echo "release checks not run (--source-only)"
else
    ver="$(basename "${RELEASE_DIR:-none}")"
    cfg="$RELEASE_DIR/app_${ver}.config"
    elf="$RELEASE_DIR/app_${ver}_zephyr.elf"

    # Release .config: the built image really had it off (a stale prj.conf copy would not).
    [[ -n "$RELEASE_DIR" && -f "$cfg" ]] && grep -qx '# CONFIG_BT_AUTO_PHY_UPDATE is not set' "$cfg"
    judge "release $ver .config has CONFIG_BT_AUTO_PHY_UPDATE unset" $? "config: ${RELEASE_DIR:+$cfg}"

    # Release image: bt_le_set_phy is reachable only from bt_conn_le_phy_update, i.e. the
    # host's auto-initiated 2M request is not compiled in.
    callers=""
    if [[ -n "$RELEASE_DIR" && -f "$elf" && -n "$OBJDUMP" && -x "$OBJDUMP" ]]; then
        callers=$("$OBJDUMP" -d "$elf" | awk '/^[0-9a-f]+ <.*>:$/{fn=$2} /bl.*<bt_le_set_phy>/{print fn}' | sort -u | tr '\n' ' ')
    fi
    [[ "$callers" == "<bt_conn_le_phy_update>: " ]]
    judge "release $ver image calls bt_le_set_phy only from bt_conn_le_phy_update" $? \
        "elf: ${RELEASE_DIR:+$elf}, objdump: ${OBJDUMP:-none}, callers: ${callers:-none}"
fi

echo "passed=$pass failed=$fail"
(( fail == 0 ))
