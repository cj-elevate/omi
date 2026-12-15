#include "transport.h"

#include <errno.h>
#include <hal/nrf_power.h>
#include <math.h> // For float conversion in logs
#include <shell/shell_bt_nus.h>
#include <stdint.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/services/bas.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/dt-bindings/gpio/nordic-nrf-gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/ring_buffer.h>

#include "accel.h"
#include "button.h"
#include "config.h"
#include "dock_wake.h"
#include "features.h"
#include "haptic.h"
#include "link_policy.h"
#include "mic.h"
#ifdef CONFIG_OMI_ENABLE_MONITOR
#include "monitor.h"
#endif
#include "power_policy.h"
#include "rtc.h"
#include "sd_card.h"
#include "settings.h"
#include "storage.h"
#include "lib/battery/battery.h"
LOG_MODULE_REGISTER(transport, CONFIG_LOG_DEFAULT_LEVEL);

#ifdef CONFIG_OMI_ENABLE_RFSW_CTRL
static const struct gpio_dt_spec rfsw_en = GPIO_DT_SPEC_GET_OR(DT_NODELABEL(rfsw_en_pin), gpios, {0});
#endif

#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
extern struct bt_gatt_service storage_service;
extern bool storage_is_on;
static bool storage_full_warned = false;
#endif

extern bool is_connected;
#ifdef CONFIG_OMI_ENABLE_BATTERY
extern bool is_charging;
#endif
static atomic_t pusher_stop_flag;

struct bt_conn *current_connection = NULL;
uint16_t current_mtu = 0;
uint16_t current_package_index = 0;

/* Link policy state (link_policy.h). link_safe_mode is set once in transport_start() before
 * Bluetooth starts; the atomics are written on the BT RX thread and the system workqueue. */
static bool link_safe_mode;
/* Telemetry bit5: the last strike-record save failed. Written on the main thread and the system
 * workqueue, read by telemetry. */
static atomic_t link_strikes_unsaved = ATOMIC_INIT(0);
/* The connection the link-policy works act on: a reference taken in _transport_connected and dropped by
 * link_works_release(), which first waits for a running handler. A handler never sees a released
 * connection or a newer peer. Only atomic_ptr_* touches it: a disconnect (BT RX thread) and a
 * transport_off() (system workqueue) can release at the same time, and the swap in
 * link_works_release() gives the reference to exactly one of them. */
static atomic_ptr_t link_work_conn = ATOMIC_PTR_INIT(NULL);
/* Set by transport_off() before it releases the link works, never cleared (power-off follows): from then on
 * no link work is scheduled or acts, and a connect that publishes after that release drops its reference. */
static atomic_t link_works_stopped = ATOMIC_INIT(0);
static atomic_t link_reasserts_used = ATOMIC_INIT(0);
static atomic_t link_supervision_ok = ATOMIC_INIT(0);
static atomic_t link_tx_power_flags = ATOMIC_INIT(0);
static atomic_t link_tx_power_dbm = ATOMIC_INIT(LINK_POLICY_TX_POWER_UNKNOWN);

static ssize_t audio_data_write_handler(struct bt_conn *conn,
                                        const struct bt_gatt_attr *attr,
                                        const void *buf,
                                        uint16_t len,
                                        uint16_t offset,
                                        uint8_t flags);

static struct bt_conn_cb _callback_references;
static void audio_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value);
static void telemetry_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value);
static void heartbeat_work_handler(struct k_work *work);
static ssize_t audio_data_read_characteristic(struct bt_conn *conn,
                                              const struct bt_gatt_attr *attr,
                                              void *buf,
                                              uint16_t len,
                                              uint16_t offset);
static ssize_t audio_codec_read_characteristic(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               void *buf,
                                               uint16_t len,
                                               uint16_t offset);
static ssize_t settings_dim_ratio_write_handler(struct bt_conn *conn,
                                                const struct bt_gatt_attr *attr,
                                                const void *buf,
                                                uint16_t len,
                                                uint16_t offset,
                                                uint8_t flags);
static ssize_t settings_dim_ratio_read_handler(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               void *buf,
                                               uint16_t len,
                                               uint16_t offset);
static ssize_t settings_mic_gain_write_handler(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               const void *buf,
                                               uint16_t len,
                                               uint16_t offset,
                                               uint8_t flags);
static ssize_t settings_mic_gain_read_handler(struct bt_conn *conn,
                                              const struct bt_gatt_attr *attr,
                                              void *buf,
                                              uint16_t len,
                                              uint16_t offset);
static void charging_status_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value);
static ssize_t settings_charging_status_read_handler(struct bt_conn *conn,
                                                     const struct bt_gatt_attr *attr,
                                                     void *buf,
                                                     uint16_t len,
                                                     uint16_t offset);
static int notify_charging_status(struct bt_conn *conn, bool force_notify);
static ssize_t
features_read_handler(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, uint16_t len, uint16_t offset);

// Forward declarations for update functions and callbacks
static void update_phy(struct bt_conn *conn);
static void update_data_length(struct bt_conn *conn);
static void update_mtu(struct bt_conn *conn);
static void update_conn_params(struct bt_conn *conn);
static uint16_t link_target_timeout(void);
static void param_reassert_work_handler(struct k_work *work);
static void tx_power_work_handler(struct k_work *work);
static void link_works_release(void);
static void link_strikes_clear_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(param_reassert_work, param_reassert_work_handler);
K_WORK_DELAYABLE_DEFINE(tx_power_work, tx_power_work_handler);
K_WORK_DELAYABLE_DEFINE(link_strikes_clear_work, link_strikes_clear_work_handler);
/* After the host's deferred conn-param update (CONFIG_BT_CONN_PARAM_UPDATE_TIMEOUT, 5 s) and the
 * PHY / data length / MTU requests, so the TX power read never overlaps them. */
#define TX_POWER_READ_DELAY_MS 8000
static void schedule_mtu_recheck(void);
static void mtu_recheck_work_handler(struct k_work *work);
static void exchange_func(struct bt_conn *conn, uint8_t att_err, struct bt_gatt_exchange_params *params);

// --- GATT Exchange MTU Params ---
static struct bt_gatt_exchange_params exchange_params;

#define MTU_RECHECK_DELAY_MS 800
#define MTU_RECHECK_MAX_ATTEMPTS 6
static uint8_t mtu_recheck_attempts = 0;
K_WORK_DELAYABLE_DEFINE(mtu_recheck_work, mtu_recheck_work_handler);

//
// Service and Characteristic
//
// Audio service with UUID 19B10000-E8F2-537E-4F6C-D104768A1214
// exposes following characteristics:
// - Audio data (UUID 19B10001-E8F2-537E-4F6C-D104768A1214) to send audio data (read/notify)
// - Audio codec (UUID 19B10002-E8F2-537E-4F6C-D104768A1214) to send audio codec type (read)
// TODO: The current audio service UUID seems to come from old Intel sample code,
// we should change it to UUID 814b9b7c-25fd-4acd-8604-d28877beee6d
static struct bt_uuid_128 audio_service_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10000, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 audio_characteristic_data_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10001, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 audio_characteristic_format_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10002, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 audio_characteristic_speaker_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10003, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 audio_characteristic_telemetry_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10004, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));

static struct bt_gatt_attr audio_service_attr[] = {
    BT_GATT_PRIMARY_SERVICE(&audio_service_uuid),
    BT_GATT_CHARACTERISTIC(&audio_characteristic_data_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           audio_data_read_characteristic,
                           NULL,
                           NULL),
    BT_GATT_CCC(audio_ccc_config_changed_handler, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
    BT_GATT_CHARACTERISTIC(&audio_characteristic_format_uuid.uuid,
                           BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ,
                           audio_codec_read_characteristic,
                           NULL,
                           NULL),
    BT_GATT_CHARACTERISTIC(&audio_characteristic_telemetry_uuid.uuid,
                           BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_NONE,
                           NULL,
                           NULL,
                           NULL),
    BT_GATT_CCC(telemetry_ccc_config_changed_handler, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
#ifdef CONFIG_OMI_ENABLE_SPEAKER
    BT_GATT_CHARACTERISTIC(&audio_characteristic_speaker_uuid.uuid,
                           BT_GATT_CHRC_WRITE | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_WRITE,
                           NULL,
                           audio_data_write_handler,
                           NULL),
    BT_GATT_CCC(audio_ccc_config_changed_handler, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
#endif

};

static struct bt_gatt_service audio_service = BT_GATT_SERVICE(audio_service_attr);

// --- Settings Service ---
static struct bt_uuid_128 settings_service_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10010, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 settings_dim_ratio_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10011, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 settings_mic_gain_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10012, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 settings_charging_status_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10013, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));

static struct bt_gatt_attr settings_service_attr[] = {
    BT_GATT_PRIMARY_SERVICE(&settings_service_uuid),
    BT_GATT_CHARACTERISTIC(&settings_dim_ratio_characteristic_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
                           settings_dim_ratio_read_handler,
                           settings_dim_ratio_write_handler,
                           NULL),
    BT_GATT_CHARACTERISTIC(&settings_mic_gain_characteristic_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
                           settings_mic_gain_read_handler,
                           settings_mic_gain_write_handler,
                           NULL),
    BT_GATT_CHARACTERISTIC(&settings_charging_status_characteristic_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           settings_charging_status_read_handler,
                           NULL,
                           NULL),
    BT_GATT_CCC(charging_status_ccc_config_changed_handler, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
};

static struct bt_gatt_service settings_service = BT_GATT_SERVICE(settings_service_attr);

// --- Features Service ---
static struct bt_uuid_128 features_service_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10020, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 features_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10021, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));

static struct bt_gatt_attr features_service_attr[] = {
    BT_GATT_PRIMARY_SERVICE(&features_service_uuid),
    BT_GATT_CHARACTERISTIC(&features_characteristic_uuid.uuid,
                           BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ,
                           features_read_handler,
                           NULL,
                           NULL),
};

static struct bt_gatt_service features_service = BT_GATT_SERVICE(features_service_attr);

// --- Time Sync Service ---
// Service UUID: 19B10030-E8F2-537E-4F6C-D104768A1214
// Characteristics:
//   - Time Write (19B10031): Write 4 bytes (uint32_t epoch_s) to sync time
//   - Time Read  (19B10032): Read 4 bytes (uint32_t epoch_s) current device time
static struct bt_uuid_128 time_sync_service_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10030, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 time_sync_write_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10031, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 time_sync_read_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10032, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));

static ssize_t time_sync_write_handler(struct bt_conn *conn,
                                       const struct bt_gatt_attr *attr,
                                       const void *buf,
                                       uint16_t len,
                                       uint16_t offset,
                                       uint8_t flags)
{
    if (len != sizeof(uint32_t)) {
        LOG_WRN("Invalid length for time sync write: %u (expected %u)", len, sizeof(uint32_t));
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    uint32_t epoch_s;
    memcpy(&epoch_s, buf, sizeof(epoch_s));

    LOG_INF("Time sync received: %u seconds", epoch_s);

    int err = rtc_set_utc_time((uint64_t) epoch_s);
    if (err) {
        LOG_ERR("Failed to set RTC time: %d", err);
        return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
    }

    LOG_INF("Time synchronized successfully");

    /* Notify SD card module so it can rename temp files to real timestamps */
    sd_notify_time_synced(epoch_s);

    return len;
}

static ssize_t
time_sync_read_handler(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, uint16_t len, uint16_t offset)
{
    uint32_t epoch_s = get_utc_time();
    LOG_INF("Time sync read: %u seconds", epoch_s);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &epoch_s, sizeof(epoch_s));
}

static struct bt_gatt_attr time_sync_service_attr[] = {
    BT_GATT_PRIMARY_SERVICE(&time_sync_service_uuid),
    BT_GATT_CHARACTERISTIC(&time_sync_write_characteristic_uuid.uuid,
                           BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_WRITE,
                           NULL,
                           time_sync_write_handler,
                           NULL),
    BT_GATT_CHARACTERISTIC(&time_sync_read_characteristic_uuid.uuid,
                           BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ,
                           time_sync_read_handler,
                           NULL,
                           NULL),
};

static struct bt_gatt_service time_sync_service = BT_GATT_SERVICE(time_sync_service_attr);

// --- Control Service ---
// Accepts device management commands: reboot, power off, factory reset.
// Opcode 0x01 (1 byte): reboot
// Opcode 0x02 (1 byte): power off (System OFF; woken by the button or the charger)
// Opcode 0x03 (1 byte): factory reset (erase app settings + reboot)
static struct bt_uuid_128 control_service_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10040, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));
static struct bt_uuid_128 control_characteristic_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x19B10041, 0xE8F2, 0x537E, 0x4F6C, 0xD104768A1214));

#define CONTROL_OP_REBOOT        0x01
#define CONTROL_OP_POWER_OFF     0x02
#define CONTROL_OP_FACTORY_RESET 0x03

static struct k_work_delayable control_action_work;
static uint8_t control_pending_op;

static void control_action_handler(struct k_work *work)
{
    /* A power-off that has started owns the pendant to the end (System OFF or a reboot of its own): a reboot or
     * factory reset that was already queued must not run beside it. (A new write is refused for the same reason in
     * control_write_handler: the power-off action returns at once, so control_action_work is no longer pending.) */
    if (control_pending_op != CONTROL_OP_POWER_OFF && power_shutdown_in_progress()) {
        LOG_WRN("Control: opcode 0x%02x dropped, a power-off is in progress", control_pending_op);
        return;
    }

    switch (control_pending_op) {
    case CONTROL_OP_REBOOT:
        LOG_INF("Control: executing reboot");
        sys_reboot(SYS_REBOOT_COLD);
        break;
    case CONTROL_OP_POWER_OFF:
        LOG_INF("Control: executing power off");
        turnoff_all();
        break;
    case CONTROL_OP_FACTORY_RESET:
        LOG_INF("Control: executing factory reset");
        int rc = app_settings_factory_reset();
        if (rc) {
            LOG_ERR("Control: factory reset failed (%d), aborting reboot", rc);
            break;
        }
        sys_reboot(SYS_REBOOT_COLD);
        break;
    }
}

static ssize_t control_write_handler(struct bt_conn *conn,
                                     const struct bt_gatt_attr *attr,
                                     const void *buf,
                                     uint16_t len,
                                     uint16_t offset,
                                     uint8_t flags)
{
    const uint8_t *data = buf;
    uint8_t op;

    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }

    if (len != 1) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }
    op = data[0];

    if (op < CONTROL_OP_REBOOT || op > CONTROL_OP_FACTORY_RESET) {
        return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
    }

    if (k_work_delayable_is_pending(&control_action_work) || power_shutdown_in_progress()) {
        LOG_WRN("Control: command already pending or power-off in progress, rejecting 0x%02x", op);
        return BT_GATT_ERR(BT_ATT_ERR_PROCEDURE_IN_PROGRESS);
    }

    LOG_INF("Control: received opcode 0x%02x", op);
    control_pending_op = op;
    k_work_schedule(&control_action_work, K_MSEC(300));

    return len;
}

static struct bt_gatt_attr control_service_attr[] = {
    BT_GATT_PRIMARY_SERVICE(&control_service_uuid),
    BT_GATT_CHARACTERISTIC(&control_characteristic_uuid.uuid,
                           BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_WRITE,
                           NULL,
                           control_write_handler,
                           NULL),
};

static struct bt_gatt_service control_service = BT_GATT_SERVICE(control_service_attr);

// Advertisement data
static const struct bt_data bt_ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA(BT_DATA_UUID128_ALL, audio_service_uuid.val, sizeof(audio_service_uuid.val)),
    BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

// Scan response data
static const struct bt_data bt_sd[] = {
    BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_DIS_VAL)),
};

//
// State and Characteristics
//

static void audio_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value)
{
    if (value == BT_GATT_CCC_NOTIFY) {
        LOG_INF("Client subscribed for notifications");
    } else if (value == 0) {
        LOG_INF("Client unsubscribed from notifications");
    } else {
        LOG_INF("Invalid CCC value: %u", value);
    }
}

// --- Telemetry / Heartbeat ---
// Attribute index of the telemetry characteristic declaration in audio_service.
// PRIMARY_SERVICE(0), audio DECL(1)+VAL(2), audio CCC(3),
// format DECL(4)+VAL(5), telemetry DECL(6)+VAL(7), telemetry CCC(8)
#define TELEMETRY_ATTR_INDEX 6

static bool telemetry_subscribed = false;
static atomic_t last_audio_tx_uptime_ms = ATOMIC_INIT(0);

/* v2 = the 18-byte v1 record + byte 18 TX power (int8 dBm) + byte 19 radio flags
 * (link_policy.h); 20 bytes still fit one notification at the default ATT MTU of 23. */
#define TELEMETRY_PAYLOAD_SIZE 20
#define TELEMETRY_VERSION 2

/* 3.0.26 appends byte 20 (boot class, power_policy.h enum power_boot_class) and byte 21 (cause of the
 * power-off before this boot, enum power_cause) when the ATT MTU allows 22 bytes; the version stays 2
 * and a default-MTU client keeps the exact 20-byte record (power_policy_telemetry_len). */
BUILD_ASSERT(TELEMETRY_PAYLOAD_SIZE == POWER_TELEMETRY_LEN_V2, "v2 record length");

static uint8_t telemetry_boot_class;
static uint8_t telemetry_last_shutdown_cause;

void transport_set_boot_cause(uint8_t boot_class, uint8_t last_shutdown_cause)
{
    telemetry_boot_class = boot_class;
    telemetry_last_shutdown_cause = last_shutdown_cause;
}

#define TELEMETRY_FLAG_AAD_ASLEEP   (1 << 0)
#define TELEMETRY_FLAG_CONNECTED    (1 << 1)
#define TELEMETRY_FLAG_AUDIO_ACTIVE (1 << 2)

#define HEARTBEAT_INTERVAL_MS 1000
#define AUDIO_ACTIVE_THRESHOLD_MS 1500

K_WORK_DELAYABLE_DEFINE(heartbeat_work, heartbeat_work_handler);

static void telemetry_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value)
{
    ARG_UNUSED(attr);

    if (value == BT_GATT_CCC_NOTIFY) {
        telemetry_subscribed = true;
        LOG_INF("Client subscribed for telemetry notifications");
        k_work_reschedule(&heartbeat_work, K_MSEC(HEARTBEAT_INTERVAL_MS));
    } else if (value == 0) {
        telemetry_subscribed = false;
        LOG_INF("Client unsubscribed from telemetry notifications");
    }
}

static void send_telemetry(struct bt_conn *conn)
{
    if (!telemetry_subscribed) {
        return;
    }

    uint8_t payload[POWER_TELEMETRY_LEN_BOOT];
    uint8_t flags = 0;

    if (mic_in_aad_sleep()) {
        flags |= TELEMETRY_FLAG_AAD_ASLEEP;
    }
    if (is_connected) {
        flags |= TELEMETRY_FLAG_CONNECTED;
    }
    uint32_t now32 = (uint32_t)k_uptime_get();
    uint32_t last_tx = (uint32_t)atomic_get(&last_audio_tx_uptime_ms);
    if ((now32 - last_tx) < AUDIO_ACTIVE_THRESHOLD_MS) {
        flags |= TELEMETRY_FLAG_AUDIO_ACTIVE;
    }

    payload[0] = TELEMETRY_VERSION;
    payload[1] = flags;

#ifdef CONFIG_OMI_ENABLE_MONITOR
    struct monitor_snapshot snap;
    monitor_snapshot_and_reset(&snap);
    memcpy(&payload[2], &snap.gatt_notify, 2);
    memcpy(&payload[4], &snap.gatt_notify_fail, 2);
    memcpy(&payload[6], &snap.broadcast_audio, 2);
    memcpy(&payload[8], &snap.broadcast_audio_failed, 2);
    memcpy(&payload[10], &snap.tx_queue_write, 2);
    memcpy(&payload[12], &snap.sem_timeout, 2);
#else
    memset(&payload[2], 0, 12);
#endif

    uint32_t uptime_s = (uint32_t)(k_uptime_get() / 1000);
    memcpy(&payload[14], &uptime_s, 4);

    uint8_t radio_flags = (uint8_t)atomic_get(&link_tx_power_flags);
    if (link_safe_mode) {
        radio_flags |= LINK_RADIO_FLAG_SAFE_MODE;
    }
    if (atomic_get(&link_supervision_ok)) {
        radio_flags |= LINK_RADIO_FLAG_SUPERVISION_OK;
    }
    if (atomic_get(&link_strikes_unsaved)) {
        radio_flags |= LINK_RADIO_FLAG_STRIKES_UNSAVED;
    }
    if (dock_wake_vin_read() > 0) {
        radio_flags |= LINK_RADIO_FLAG_VIN_HIGH;
    }
    if (is_charging) {
        radio_flags |= LINK_RADIO_FLAG_CHARGING;
    }
    link_policy_pack_radio(&payload[18], (radio_flags & LINK_RADIO_FLAG_TX_POWER_READ) != 0,
                           (int8_t)atomic_get(&link_tx_power_dbm), radio_flags);

    payload[TELEMETRY_PAYLOAD_SIZE] = telemetry_boot_class;
    payload[TELEMETRY_PAYLOAD_SIZE + 1] = telemetry_last_shutdown_cause;

    int err = bt_gatt_notify(conn, &audio_service.attrs[TELEMETRY_ATTR_INDEX], payload,
                             power_policy_telemetry_len(bt_gatt_get_mtu(conn)));
    if (err) {
        LOG_DBG("telemetry notify failed (err %d)", err);
    }
}

static void heartbeat_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    struct bt_conn *conn = current_connection;
    if (!conn || !is_connected || !telemetry_subscribed) {
        goto reschedule;
    }

    uint32_t now32 = (uint32_t)k_uptime_get();
    uint32_t last_tx = (uint32_t)atomic_get(&last_audio_tx_uptime_ms);
    if ((now32 - last_tx) >= AUDIO_ACTIVE_THRESHOLD_MS) {
        conn = bt_conn_ref(conn);
        if (conn) {
            send_telemetry(conn);
            bt_conn_unref(conn);
        }
    }

reschedule:
    if (is_connected && telemetry_subscribed) {
        k_work_reschedule(&heartbeat_work, K_MSEC(HEARTBEAT_INTERVAL_MS));
    }
}

void transport_mark_audio_tx(void)
{
    atomic_set(&last_audio_tx_uptime_ms, (atomic_val_t)k_uptime_get());
}

static void charging_status_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value)
{
    ARG_UNUSED(attr);

    if (value == BT_GATT_CCC_NOTIFY) {
        LOG_INF("Client subscribed for charging status notifications");
        if (current_connection != NULL) {
            (void) notify_charging_status(current_connection, true);
        }
    } else if (value == 0) {
        LOG_INF("Client unsubscribed from charging status notifications");
    } else {
        LOG_INF("Invalid charging status CCC value: %u", value);
    }
}

static ssize_t audio_data_read_characteristic(struct bt_conn *conn,
                                              const struct bt_gatt_attr *attr,
                                              void *buf,
                                              uint16_t len,
                                              uint16_t offset)
{
    LOG_DBG("audio_data_read_characteristic");
    return bt_gatt_attr_read(conn, attr, buf, len, offset, NULL, 0);
}

static ssize_t audio_codec_read_characteristic(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               void *buf,
                                               uint16_t len,
                                               uint16_t offset)
{
    uint8_t value[1] = {CODEC_ID};
    LOG_DBG("audio_codec_read_characteristic %d", CODEC_ID);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, value, sizeof(value));
}

static ssize_t audio_data_write_handler(struct bt_conn *conn,
                                        const struct bt_gatt_attr *attr,
                                        const void *buf,
                                        uint16_t len,
                                        uint16_t offset,
                                        uint8_t flags)
{
    uint16_t amount = 400;
    int16_t *int16_buf = (int16_t *) buf;
    uint8_t *data = (uint8_t *) buf;
    bt_gatt_notify(conn, attr, &amount, sizeof(amount));
    amount = speak(len, buf);
    return len;
}

static ssize_t settings_dim_ratio_write_handler(struct bt_conn *conn,
                                                const struct bt_gatt_attr *attr,
                                                const void *buf,
                                                uint16_t len,
                                                uint16_t offset,
                                                uint8_t flags)
{
    if (len != 1) {
        LOG_WRN("Invalid length for dim ratio write: %u", len);
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    uint8_t new_ratio = ((uint8_t *) buf)[0];
    if (new_ratio > 100) {
        new_ratio = 100; // Cap the value at 100
    }

    LOG_INF("Received new dim ratio: %u", new_ratio);
    int err = app_settings_save_dim_ratio(new_ratio);
    if (err) {
        LOG_ERR("Failed to save dim ratio setting: %d", err);
    }

    return len;
}

static ssize_t settings_dim_ratio_read_handler(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               void *buf,
                                               uint16_t len,
                                               uint16_t offset)
{
    uint8_t current_ratio = app_settings_get_dim_ratio();
    LOG_INF("Reading dim ratio: %u", current_ratio);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &current_ratio, sizeof(current_ratio));
}

static ssize_t settings_mic_gain_write_handler(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               const void *buf,
                                               uint16_t len,
                                               uint16_t offset,
                                               uint8_t flags)
{
    if (len != 1) {
        LOG_WRN("Invalid length for mic gain write: %u", len);
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    uint8_t new_gain = ((uint8_t *) buf)[0];
    if (new_gain > 8) {
        new_gain = 8; // Cap the value at level 8
    }

    LOG_INF("Received new mic gain level: %u", new_gain);
    int err = app_settings_save_mic_gain(new_gain);
    if (err) {
        LOG_ERR("Failed to save mic gain setting: %d", err);
    }

    // Apply the gain immediately
    mic_set_gain(new_gain);

    return len;
}

static ssize_t settings_mic_gain_read_handler(struct bt_conn *conn,
                                              const struct bt_gatt_attr *attr,
                                              void *buf,
                                              uint16_t len,
                                              uint16_t offset)
{
    uint8_t current_gain = app_settings_get_mic_gain();
    LOG_INF("Reading mic gain: %u", current_gain);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &current_gain, sizeof(current_gain));
}

static ssize_t settings_charging_status_read_handler(struct bt_conn *conn,
                                                     const struct bt_gatt_attr *attr,
                                                     void *buf,
                                                     uint16_t len,
                                                     uint16_t offset)
{
    uint8_t charging_status = is_charging ? 1U : 0U;
    LOG_INF("Reading charging status: %u", charging_status);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &charging_status, sizeof(charging_status));
}

static ssize_t
features_read_handler(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, uint16_t len, uint16_t offset)
{
    uint32_t features = 0;

#ifdef CONFIG_OMI_ENABLE_SPEAKER
    features |= OMI_FEATURE_SPEAKER;
#endif
#ifdef CONFIG_OMI_ENABLE_ACCELEROMETER
    features |= OMI_FEATURE_ACCELEROMETER;
#endif
#ifdef CONFIG_OMI_ENABLE_BUTTON
    features |= OMI_FEATURE_BUTTON;
#endif
#ifdef CONFIG_OMI_ENABLE_BATTERY
    features |= OMI_FEATURE_BATTERY;
#endif
#ifdef CONFIG_OMI_ENABLE_USB
    features |= OMI_FEATURE_USB;
#endif
#ifdef CONFIG_OMI_ENABLE_HAPTIC
    features |= OMI_FEATURE_HAPTIC;
#endif
#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    features |= OMI_FEATURE_OFFLINE_STORAGE;
#endif
    // LED dimming is always enabled now with PWM.
    features |= OMI_FEATURE_LED_DIMMING;
    // Mic gain control is always enabled.
    features |= OMI_FEATURE_MIC_GAIN;

    return bt_gatt_attr_read(conn, attr, buf, len, offset, &features, sizeof(features));
}

// --- MTU Update Callback ---
static void exchange_func(struct bt_conn *conn, uint8_t att_err, struct bt_gatt_exchange_params *params)
{
    if (att_err) {
        LOG_ERR("MTU exchange failed (err %u)", att_err);
    } else {
        uint16_t mtu = bt_gatt_get_mtu(conn);
        LOG_INF("MTU exchange successful. New MTU: %u (Payload: %u)", mtu, mtu - 3);
        // Update current_mtu based on the negotiated value, considering header
        // Note: bt_gatt_get_mtu includes the ATT header (3 bytes)
        current_mtu = mtu; // Store the full MTU size
    }
}

//
// Battery Service Handlers
//

#ifdef CONFIG_OMI_ENABLE_BATTERY
#define BATTERY_REFRESH_INTERVAL_CONNECTED 5000     // 5 seconds
#define BATTERY_REFRESH_INTERVAL_DISCONNECTED 10000 // 10 seconds
#ifndef CONFIG_OMI_BATTERY_CRITICAL_MV
#define CONFIG_OMI_BATTERY_CRITICAL_MV 3500 // mV; a test image may override it from the build
#endif
uint8_t battery_percentage = 0;
/* Consecutive low readings while not charging (power_policy_low_cell_step): one noisy reading never
 * powers the pendant off. Only the battery work (system workqueue) touches it. */
static uint8_t low_cell_count;
static int8_t charging_status_last_notified = -1;
void broadcast_battery_level(struct k_work *work_item);

static int notify_charging_status(struct bt_conn *conn, bool force_notify)
{
    if (conn == NULL) {
        return -ENOTCONN;
    }

    if (!bt_gatt_is_subscribed(conn, &settings_service.attrs[6], BT_GATT_CCC_NOTIFY)) {
        return 0;
    }

    uint8_t charging_status = is_charging ? 1U : 0U;
    if (!force_notify && charging_status_last_notified == (int8_t) charging_status) {
        return 0;
    }

    int err = bt_gatt_notify(conn, &settings_service.attrs[6], &charging_status, sizeof(charging_status));
    if (err) {
        LOG_WRN("Charging status notify failed: %d", err);
        return err;
    }

    charging_status_last_notified = (int8_t) charging_status;
    LOG_INF("Charging status notified: %u", charging_status);
    return 0;
}

K_WORK_DELAYABLE_DEFINE(battery_work, broadcast_battery_level);

void broadcast_battery_level(struct k_work *work_item)
{
    (void) work_item;
    uint16_t battery_millivolt;
    uint32_t next_refresh_interval = (is_connected && current_connection != NULL)
                                         ? BATTERY_REFRESH_INTERVAL_CONNECTED
                                         : BATTERY_REFRESH_INTERVAL_DISCONNECTED;

    int chg_err = battery_charging_state_read();
    if (chg_err) {
        LOG_WRN("Charging GPIO read failed (%d), using stale is_charging", chg_err);
    }

    if (battery_get_millivolt(&battery_millivolt) == 0 &&
        battery_get_percentage(&battery_percentage, battery_millivolt) == 0) {

        LOG_PRINTK("Battery at %d mV (capacity %d%%)\n", battery_millivolt, battery_percentage);

        if (is_connected && current_connection != NULL) {
            (void) notify_charging_status(current_connection, false);

            int err = bt_bas_set_battery_level(battery_percentage);
            if (err) {
                LOG_ERR("Error updating battery level: %d", err);
            }
        }
        if (power_policy_low_cell_step(&low_cell_count, battery_millivolt, CONFIG_OMI_BATTERY_CRITICAL_MV,
                                       is_charging, chg_err == 0)) {
            LOG_WRN("Battery critical level reached (%d mV). Initiating shutdown.", battery_millivolt);
            turnoff_critical();
        }
    } else {
        LOG_ERR("Failed to read battery level");
    }

    k_work_reschedule(&battery_work, K_MSEC(next_refresh_interval));
}
#endif

//
// Connection Callbacks
//

// Re-arm the heartbeat whenever the peer is subscribed, even if telemetry_subscribed
// is already set. For a bonded peer the stack restores the CCC in bt_gatt_connected(),
// before _transport_connected() runs, so cfg_changed has already set the flag and
// armed the heartbeat. BT RX runs on its own thread (CONFIG_BT_RECV_WORKQ_BT), so that
// first heartbeat fires on the system workqueue while _transport_connected() is still
// sleeping with is_connected == false, and it stops rescheduling itself.
static void restore_telemetry_ccc(struct bt_conn *conn)
{
    if (!telemetry_subscribed &&
        !bt_gatt_is_subscribed(conn, &audio_service.attrs[TELEMETRY_ATTR_INDEX],
                               BT_GATT_CCC_NOTIFY)) {
        return;
    }
    telemetry_subscribed = true;
    k_work_reschedule(&heartbeat_work, K_MSEC(HEARTBEAT_INTERVAL_MS));
}

static void _security_changed(struct bt_conn *conn, bt_security_t level,
                               enum bt_security_err err)
{
    if (err) {
        LOG_WRN("Security failed (level %u, err %d)", level, err);
        return;
    }
    LOG_INF("Security changed: level %u", level);
    restore_telemetry_ccc(conn);
}

static void _transport_connected(struct bt_conn *conn, uint8_t err)
{
    struct bt_conn_info info = {0};
#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    storage_is_on = true;
#endif

    err = bt_conn_get_info(conn, &info);
    if (err) {
        LOG_ERR("Failed to get connection info (err %d)", err);
        bt_conn_unref(conn);
        return;
    }

    LOG_INF("bluetooth activated");
    link_works_release(); /* no-op unless a disconnect was missed */
    struct bt_conn *stale_work_conn = atomic_ptr_set(&link_work_conn, bt_conn_ref(conn));
    if (stale_work_conn != NULL) {
        /* Not expected: only this callback sets it, right after the release. Drop it, never leak. */
        LOG_ERR("Link works: stale connection reference dropped at connect");
        bt_conn_unref(stale_work_conn);
    }
    if (atomic_get(&link_works_stopped)) {
        link_works_release(); /* transport_off() ran between the release above and the publish */
    }
    current_connection = bt_conn_ref(conn);
    uint16_t mtu = bt_gatt_get_mtu(conn);
    current_mtu = mtu;

#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    /* Kick the SD remount immediately (it may be off from offline AAD sleep) so
     * it is mounted well before the app fires its one-shot sync command. */
    sd_request_power(true);
#endif

    LOG_INF("Transport connected");

    // Log initial connection parameters
    double connection_interval = info.le.interval * 1.25; // in ms
    uint16_t supervision_timeout = info.le.timeout * 10;  // in ms
    LOG_INF("Initial conn params: interval %.2f ms, latency %d intervals, timeout %d ms",
            connection_interval,
            info.le.latency,
            supervision_timeout);
    LOG_INF("Initial MTU: %u", mtu);
    mtu_recheck_attempts = 0;
    atomic_set(&link_reasserts_used, 0);
    atomic_set(&link_supervision_ok, info.le.timeout >= link_target_timeout());
    atomic_set(&link_tx_power_flags, 0);
    atomic_set(&link_tx_power_dbm, LINK_POLICY_TX_POWER_UNKNOWN);

    // Request aggressive connection params for higher BLE sync throughput.
    update_conn_params(current_connection);

    // Delay a bit before PHY request to avoid early HCI race on some phones.
    k_sleep(K_MSEC(300));

    // Initiate PHY, Data Length, and MTU updates
    update_phy(current_connection);

    // Add a delay before data length and MTU updates as per Nordic example
    k_sleep(K_MSEC(1000));
    update_data_length(current_connection);
    update_mtu(current_connection);
    schedule_mtu_recheck();

    is_connected = true;

    if (!link_safe_mode && !atomic_get(&link_works_stopped)) {
        k_work_reschedule(&tx_power_work, K_MSEC(TX_POWER_READ_DELAY_MS));
    }

    restore_telemetry_ccc(current_connection);

    if (IS_ENABLED(CONFIG_SHELL_BT_NUS)) {
        shell_bt_nus_enable(conn);
    }

    // Notify SD module about BLE connection (flush current file)
#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    sd_notify_ble_state(true);
    /* SD power-on was already requested at the top of this handler. */
#endif
}

// Number of BLE TX slots reserved for non-audio notifications (battery, status, diagnostics).
// Audio is throttled so these slots are always available.
#define AUDIO_TX_RESERVED_SLOTS 2

// Semaphore that caps concurrent in-flight audio notifications to
// (CONFIG_BT_CONN_TX_MAX - AUDIO_TX_RESERVED_SLOTS), preserving
// AUDIO_TX_RESERVED_SLOTS buffers for battery/diagnostic/status notifs.
K_SEM_DEFINE(audio_tx_sem,
             CONFIG_BT_CONN_TX_MAX - AUDIO_TX_RESERVED_SLOTS,
             CONFIG_BT_CONN_TX_MAX - AUDIO_TX_RESERVED_SLOTS);

static void _transport_disconnected(struct bt_conn *conn, uint8_t err)
{
    k_work_cancel_delayable(&mtu_recheck_work);
    k_work_cancel_delayable(&heartbeat_work);
    link_works_release();
    mtu_recheck_attempts = 0;
    telemetry_subscribed = false;

    is_connected = false;

    if (IS_ENABLED(CONFIG_SHELL_BT_NUS)) {
        shell_bt_nus_disable();
    }

    // Stop auto-sync and save current sync offset
#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    sd_notify_ble_state(false);
    storage_is_on = false;
    /* No phone left to sync: if the mic is idle in AAD sleep, drop SD power again
     * (it was kept on for the connection). */
    if (mic_in_aad_sleep()) {
        sd_request_power(false);
    }
#endif

    LOG_INF("Transport disconnected");

    if (current_connection != NULL) {
        bt_conn_unref(current_connection);
        current_connection = NULL;
    }
    current_mtu = 0;
    charging_status_last_notified = -1;

    // Reset the audio TX throttle semaphore so the pusher thread is not
    // left blocked forever if it was waiting for a slot when the connection dropped.
    k_sem_init(&audio_tx_sem,
               CONFIG_BT_CONN_TX_MAX - AUDIO_TX_RESERVED_SLOTS,
               CONFIG_BT_CONN_TX_MAX - AUDIO_TX_RESERVED_SLOTS);
}

static bool _le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param)
{
    LOG_INF("Transport connection parameters update request received.");
    LOG_DBG("Minimum interval: %d, Maximum interval: %d", param->interval_min, param->interval_max);
    LOG_DBG("Latency: %d, Timeout: %d", param->latency, param->timeout);

    return true;
}

static void _le_param_updated(struct bt_conn *conn, uint16_t interval, uint16_t latency, uint16_t timeout)
{
    double connection_interval = interval * 1.25; // in ms
    uint16_t supervision_timeout = timeout * 10;  // in ms
    LOG_INF("Connection parameters updated: interval %.2f ms, latency %d intervals, timeout %d ms",
            connection_interval,
            latency,
            supervision_timeout);

    uint16_t target = link_target_timeout();
    atomic_set(&link_supervision_ok, timeout >= target);

    if (link_safe_mode) {
        /* 3.0.23 behaviour */
        if (interval > LINK_POLICY_LEGACY_MAX_INTERVAL) {
            LOG_WRN("Connection interval still high (%u units). Re-requesting preferred params.", interval);
            update_conn_params(conn);
        }
        return;
    }

    /* The central applies whichever request lands last (its own service-discovery params, the
     * relay's priority request): re-assert ours once the churn settles, a few times at most. */
    if (!atomic_get(&link_works_stopped) &&
        link_policy_needs_reassert(interval, timeout, target, CONFIG_BT_PERIPHERAL_PREF_MAX_INT) &&
        link_policy_reassert_allowed((uint8_t)atomic_get(&link_reasserts_used))) {
        LOG_INF("Conn params miss preference (interval %u, timeout %u); re-assert in %d ms",
                interval, timeout, LINK_POLICY_REASSERT_DELAY_MS);
        k_work_reschedule(&param_reassert_work, K_MSEC(LINK_POLICY_REASSERT_DELAY_MS));
    }
}

static void _le_phy_updated(struct bt_conn *conn, struct bt_conn_le_phy_info *param)
{
    LOG_INF("PHY updated: TX PHY %u, RX PHY %u", param->tx_phy, param->rx_phy);
    // Detailed logging based on PHY type
    if (param->tx_phy == BT_CONN_LE_TX_POWER_PHY_1M) {
        LOG_INF("PHY updated. New PHY: 1M");
    } else if (param->tx_phy == BT_CONN_LE_TX_POWER_PHY_2M) {
        LOG_INF("PHY updated. New PHY: 2M");
    } else if (param->tx_phy == BT_CONN_LE_TX_POWER_PHY_CODED_S8) {
        LOG_INF("PHY updated. New PHY: Coded S8 (Long Range)");
    } else if (param->tx_phy == BT_CONN_LE_TX_POWER_PHY_CODED_S2) {
        LOG_INF("PHY updated. New PHY: Coded S2 (Long Range)");
    } else {
        LOG_INF("PHY updated. New PHY: Unknown (%u)", param->tx_phy);
    }
}

static void _le_data_length_updated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
    LOG_INF("Data length updated: TX %u bytes/%u us, RX %u bytes/%u us",
            info->tx_max_len,
            info->tx_max_time,
            info->rx_max_len,
            info->rx_max_time);
    // Note: current_mtu is updated in exchange_func after MTU negotiation

    if (current_mtu <= 23) {
        schedule_mtu_recheck();
    }
}

static struct bt_conn_cb _callback_references = {
    .connected = _transport_connected,
    .disconnected = _transport_disconnected,
    .le_param_req = _le_param_req,
    .le_param_updated = _le_param_updated,
    .le_phy_updated = _le_phy_updated,
    .le_data_len_updated = _le_data_length_updated,
    .security_changed = _security_changed,
};

// --- Update Request Functions ---

#define PHY_UPDATE_RETRY_COUNT 3
#define PHY_UPDATE_RETRY_DELAY_MS 150
#define MTU_UPDATE_RETRY_COUNT 3
#define MTU_UPDATE_RETRY_DELAY_MS 120
#define CONN_PARAM_RETRY_COUNT 3
#define CONN_PARAM_RETRY_DELAY_MS 300

/* Supervision timeout the pendant asks for: CONFIG_BT_PERIPHERAL_PREF_TIMEOUT (also the GAP
 * PPCP value), or the 3.0.23 value in link safe mode. */
static uint16_t link_target_timeout(void)
{
    return link_safe_mode ? LINK_POLICY_LEGACY_TIMEOUT_10MS : CONFIG_BT_PERIPHERAL_PREF_TIMEOUT;
}

static struct bt_le_conn_param link_preferred_params(void)
{
    const struct bt_le_conn_param param = {
        .interval_min = CONFIG_BT_PERIPHERAL_PREF_MIN_INT,
        .interval_max = CONFIG_BT_PERIPHERAL_PREF_MAX_INT,
        .latency = CONFIG_BT_PERIPHERAL_PREF_LATENCY,
        .timeout = link_target_timeout(),
    };
    return param;
}

static void update_conn_params(struct bt_conn *conn)
{
    int err = 0;
    const struct bt_le_conn_param preferred_param = link_preferred_params();

    LOG_INF("Requesting conn params update (7.5-15ms, latency 0, timeout %u ms)...",
            preferred_param.timeout * 10);
    for (int attempt = 1; attempt <= CONN_PARAM_RETRY_COUNT; attempt++) {
        err = bt_conn_le_param_update(conn, &preferred_param);
        if (!err) {
            return;
        }

        if (attempt < CONN_PARAM_RETRY_COUNT) {
            LOG_WRN("bt_conn_le_param_update() failed (err %d), retry %d/%d", err, attempt, CONN_PARAM_RETRY_COUNT);
            k_sleep(K_MSEC(CONN_PARAM_RETRY_DELAY_MS));
        }
    }

    LOG_WRN("bt_conn_le_param_update() still failed after retries (last err %d)", err);
}

/* Cancel the link-policy works, waiting for a running handler, then drop their connection
 * reference. Called from the connect / disconnect callbacks (BT RX thread) and transport_off(),
 * whose two callers both run on the system workqueue (control_action_work for the control
 * power-off, broadcast_battery_level's critical-battery shutdown). The handlers run on the system
 * workqueue and never wait on the BT RX thread, so the wait cannot deadlock; called on the system
 * workqueue itself, neither handler can be running, so it returns at once. The BT RX thread
 * schedules the works; the one handler that arms work (the re-assert retry) arms only itself, with
 * k_work_schedule(), which Zephyr refuses while a cancel is in progress (kernel/work.c
 * k_work_schedule_for_queue schedules only an idle or running item), and a timer it armed before
 * the cancel is removed by the cancel, so nothing starts a handler between the cancel and the
 * clear. A disconnect and a transport_off() may run this at the same time: the
 * atomic clear hands the reference to exactly one of them, so it is dropped once.
 * Never call it from a link-policy handler (cancel_sync would wait for itself). */
static void link_works_release(void)
{
    struct k_work_sync sync;
    struct bt_conn *conn;

    (void)k_work_cancel_delayable_sync(&param_reassert_work, &sync);
    (void)k_work_cancel_delayable_sync(&tx_power_work, &sync);
    conn = atomic_ptr_clear(&link_work_conn);
    if (conn != NULL) {
        bt_conn_unref(conn);
    }
}

/* System workqueue: one re-assert request when the live params still miss the preference, retried
 * after a local send error within the same per-connection budget. */
static void param_reassert_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    struct bt_conn *conn = atomic_ptr_get(&link_work_conn); /* held until link_works_release() has waited for us */
    struct bt_conn_info info;

    if (!conn || link_safe_mode || atomic_get(&link_works_stopped)) {
        return;
    }

    if (bt_conn_get_info(conn, &info) == 0 &&
        link_policy_needs_reassert(info.le.interval, info.le.timeout, link_target_timeout(),
                                   CONFIG_BT_PERIPHERAL_PREF_MAX_INT) &&
        link_policy_reassert_allowed((uint8_t)atomic_get(&link_reasserts_used))) {
        const struct bt_le_conn_param param = link_preferred_params();
        atomic_val_t used = atomic_inc(&link_reasserts_used) + 1;
        int err = bt_conn_le_param_update(conn, &param);

        LOG_INF("Conn params re-assert %d/%d (was interval %u, timeout %u): err %d",
                (int)used, LINK_POLICY_REASSERT_MAX, info.le.interval, info.le.timeout, err);

        /* A local send error (HCI Command Disallowed while another procedure runs, no buffer)
         * brings no le_param_updated callback, so nothing else would retry it. A rejection by the
         * phone does not land here: it comes back through le_param_updated with the unchanged
         * values (link_policy.h). The retry re-reads the live params first, so it sends nothing
         * once they match. k_work_schedule(), never reschedule: see link_works_release(). */
        if (!atomic_get(&link_works_stopped) && link_policy_reassert_retry(err, (uint8_t)used)) {
            int rc = k_work_schedule(&param_reassert_work, K_MSEC(LINK_POLICY_REASSERT_DELAY_MS));

            LOG_INF("Conn params re-assert retry in %d ms (schedule %d)", LINK_POLICY_REASSERT_DELAY_MS,
                    rc);
        }
    }
}

/* Zephyr VS Read TX Power: answers only when the net core has dynamic TX power control;
 * any other controller answers Unknown Command (an error here, never a fault). */
static int read_vs_tx_power(uint16_t handle, int8_t *dbm)
{
    struct bt_hci_cp_vs_read_tx_power_level *cp;
    struct bt_hci_rp_vs_read_tx_power_level *rp;
    struct net_buf *buf;
    struct net_buf *rsp = NULL;
    int err;

    buf = bt_hci_cmd_create(BT_HCI_OP_VS_READ_TX_POWER_LEVEL, sizeof(*cp));
    if (!buf) {
        return -ENOBUFS;
    }
    cp = net_buf_add(buf, sizeof(*cp));
    cp->handle_type = BT_HCI_VS_LL_HANDLE_TYPE_CONN;
    cp->handle = sys_cpu_to_le16(handle);

    err = bt_hci_cmd_send_sync(BT_HCI_OP_VS_READ_TX_POWER_LEVEL, buf, &rsp);
    if (err) {
        return err;
    }
    if (!rsp || rsp->len < sizeof(*rp)) {
        if (rsp) {
            net_buf_unref(rsp);
        }
        return -EIO;
    }
    rp = (void *)rsp->data;
    *dbm = rp->tx_power_level;
    net_buf_unref(rsp);
    return 0;
}

/* System workqueue, once per connection: read the connection TX power (read-only; no write). */
static void tx_power_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    struct bt_conn *conn = atomic_ptr_get(&link_work_conn); /* held until link_works_release() has waited for us */
    struct bt_conn_le_tx_power tx = {.phy = 0};
    uint16_t handle;
    int8_t vs_dbm = 0;
    uint8_t flags = 0;
    int err;

    if (!conn || link_safe_mode || atomic_get(&link_works_stopped)) {
        return;
    }

    err = bt_conn_le_get_tx_power_level(conn, &tx);
    if (!err) {
        flags |= LINK_RADIO_FLAG_TX_POWER_READ;
        atomic_set(&link_tx_power_dbm, tx.current_level);
        LOG_INF("TX power: current %d dBm, max %d dBm", tx.current_level, tx.max_level);
    } else {
        LOG_WRN("TX power read failed (err %d)", err);
    }

    err = bt_hci_get_conn_handle(conn, &handle);
    if (!err) {
        err = read_vs_tx_power(handle, &vs_dbm);
    }
    if (!err) {
        flags |= LINK_RADIO_FLAG_TX_POWER_DYN;
        LOG_INF("TX power dynamic control live (VS read %d dBm)", vs_dbm);
    } else {
        LOG_INF("TX power dynamic control not available (err %d)", err);
    }

    atomic_set(&link_tx_power_flags, flags);
}

/* Save this image's strike count. Telemetry bit5 follows the last save: set by a failed one,
 * cleared by the next one that succeeds (link_policy_strikes_stale_after_save). */
static int link_strikes_save(uint8_t strikes)
{
    int err = app_settings_save_link_strikes(CONFIG_BT_DIS_FW_REV_STR, strikes);

    atomic_set(&link_strikes_unsaved, link_policy_strikes_stale_after_save(err));
    return err;
}

/* GAP PPCP is Zephyr's compile-time CONFIG_BT_PERIPHERAL_PREF_* (20 s) in a const GAP service
 * (gatt.c read_ppcp), so it cannot carry the safe-mode 4 s. A safe-mode boot registers this
 * callback, which refuses reads of the PPCP value (ATT Insufficient Authorization): safe mode
 * never states 20 s, and its own 4 s request is the only parameter set it asks for. A normal
 * boot registers nothing, so its ATT path is unchanged; the GATT database and its hash are the
 * same in both modes. Runs on the BT RX thread; link_safe_mode is latched before bt_enable(). */
static bool link_read_authorize(struct bt_conn *conn, const struct bt_gatt_attr *attr)
{
    ARG_UNUSED(conn);

    return link_policy_ppcp_readable(link_safe_mode, bt_uuid_cmp(attr->uuid, BT_UUID_GAP_PPCP) == 0);
}

static const struct bt_gatt_authorization_cb link_authorization_cb = {
    .read_authorize = link_read_authorize,
};

BUILD_ASSERT(IS_ENABLED(CONFIG_BT_GATT_AUTHORIZATION_CUSTOM),
             "link safe mode refuses GAP PPCP reads through the GATT authorization callback");

/* The count read from flash before this boot's increment, and whether the 5 minute clear has saved:
 * what a deliberate power-off needs to take this boot's strike back (transport_restore_boot_strikes). */
static uint8_t link_strikes_boot_stored;
static atomic_t link_strikes_cleared = ATOMIC_INIT(0);

/* Count this boot as a strike before Bluetooth starts; at the limit run in link safe mode. */
static void link_strikes_on_boot(void)
{
    uint8_t stored = app_settings_get_link_strikes(CONFIG_BT_DIS_FW_REV_STR);
    uint8_t next;

    link_strikes_boot_stored = stored;
    link_safe_mode = link_policy_boot_strikes(stored, &next);
    if (link_safe_mode) {
        LOG_WRN("Link safe mode: %u boots of %s ended within %d s; using the 3.0.23 link behaviour",
                stored, CONFIG_BT_DIS_FW_REV_STR, LINK_POLICY_STRIKE_CLEAR_MS / 1000);
        int err = bt_gatt_authorization_cb_register(&link_authorization_cb);
        if (err) {
            /* Only -EALREADY (this is the one registration; a repeated transport_start() in the same boot
             * also gets it, and the refusal registered first stays in effect) or -ENOSYS (BUILD_ASSERT
             * above) fail it. Bluetooth still starts: a safe-mode pendant without a link would be stranded. */
            LOG_ERR("Safe mode: GAP PPCP read refusal not registered (err %d)", err);
        }
    } else {
        (void)link_strikes_save(next); /* a failed save sets bit5: this boot is not counted */
    }
    k_work_reschedule(&link_strikes_clear_work, K_MSEC(LINK_POLICY_STRIKE_CLEAR_MS));
}

/* After 5 minutes of uptime: clear the strikes, or after a safe-mode boot leave one short of
 * the limit so the next boot tries the link policy once more (link_policy.h). */
static void link_strikes_clear_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    uint8_t keep = link_policy_strikes_after_uptime(link_safe_mode);

    if (link_strikes_save(keep) != 0) {
        return;
    }
    atomic_set(&link_strikes_cleared, 1);
    LOG_INF("Link strikes set to %u after %d s uptime", keep, LINK_POLICY_STRIKE_CLEAR_MS / 1000);
}

void transport_restore_boot_strikes(void)
{
    struct k_work_sync sync;
    uint8_t restore;

    /* Stop a clear that is about to run (and wait for one that is running) so it cannot overwrite the
     * restored count afterwards. */
    (void)k_work_cancel_delayable_sync(&link_strikes_clear_work, &sync);

    if (power_policy_strikes_to_restore(atomic_get(&link_strikes_cleared) != 0, link_safe_mode,
                                        link_strikes_boot_stored, &restore)) {
        if (link_strikes_save(restore) != 0) {
            LOG_WRN("Boot strike not restored before power-off");
        }
    }
}

static void update_phy(struct bt_conn *conn)
{
    int err = 0;
    // Prefer 1M PHY for ~3 dB better receiver sensitivity; 16 kbps Opus needs no 2M bandwidth
    const struct bt_conn_le_phy_param preferred_phy = {
        .options = BT_CONN_LE_PHY_OPT_NONE,
        .pref_rx_phy = BT_GAP_LE_PHY_1M,
        .pref_tx_phy = BT_GAP_LE_PHY_1M,
    };

    LOG_INF("Requesting PHY update...");
    for (int attempt = 1; attempt <= PHY_UPDATE_RETRY_COUNT; attempt++) {
        err = bt_conn_le_phy_update(conn, &preferred_phy);
        if (!err) {
            if (attempt > 1) {
                LOG_INF("PHY update request accepted on retry %d", attempt);
            }
            return;
        }

        if (attempt < PHY_UPDATE_RETRY_COUNT) {
            LOG_WRN("bt_conn_le_phy_update() failed (err %d), retry %d/%d", err, attempt, PHY_UPDATE_RETRY_COUNT);
            k_sleep(K_MSEC(PHY_UPDATE_RETRY_DELAY_MS));
        }
    }

    LOG_ERR("bt_conn_le_phy_update() failed after %d retries (last err %d)", PHY_UPDATE_RETRY_COUNT, err);
}

static void update_data_length(struct bt_conn *conn)
{
    int err;
    // Request maximum data length
    struct bt_conn_le_data_len_param data_len_param = {
        .tx_max_len = BT_GAP_DATA_LEN_MAX,
        .tx_max_time = BT_GAP_DATA_TIME_MAX,
    };
    LOG_INF("Requesting data length update...");
    err = bt_conn_le_data_len_update(conn, &data_len_param);
    if (err) {
        LOG_ERR("bt_conn_le_data_len_update() failed (err %d)", err);
    }
}

static void schedule_mtu_recheck(void)
{
    if (mtu_recheck_attempts >= MTU_RECHECK_MAX_ATTEMPTS) {
        return;
    }

    k_work_reschedule(&mtu_recheck_work, K_MSEC(MTU_RECHECK_DELAY_MS));
}

static void mtu_recheck_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    struct bt_conn *conn = current_connection;
    if (!conn) {
        mtu_recheck_attempts = 0;
        return;
    }

    uint16_t mtu = bt_gatt_get_mtu(conn);
    current_mtu = mtu;
    if (mtu > 23) {
        LOG_INF("MTU recheck success: negotiated MTU is now %u (payload %u)", mtu, mtu - 3);
        mtu_recheck_attempts = 0;
        return;
    }

    mtu_recheck_attempts++;
    LOG_WRN("MTU still %u, re-requesting exchange (%u/%u)", mtu, mtu_recheck_attempts, MTU_RECHECK_MAX_ATTEMPTS);
    update_mtu(conn);

    if (mtu_recheck_attempts < MTU_RECHECK_MAX_ATTEMPTS) {
        schedule_mtu_recheck();
    }
}

static void update_mtu(struct bt_conn *conn)
{
    int err = 0;
    exchange_params.func = exchange_func; // Set the callback function

    LOG_INF("Requesting MTU exchange...");

    for (int attempt = 1; attempt <= MTU_UPDATE_RETRY_COUNT; attempt++) {
        err = bt_gatt_exchange_mtu(conn, &exchange_params);
        if (!err) {
            return;
        }

        if (err == -EALREADY) {
            uint16_t mtu = bt_gatt_get_mtu(conn);
            current_mtu = mtu;
            LOG_INF("MTU exchange already in progress/done (err %d). Using MTU: %u", err, mtu);
            return;
        }

        if ((err == -EBUSY || err == -EAGAIN) && attempt < MTU_UPDATE_RETRY_COUNT) {
            LOG_WRN("bt_gatt_exchange_mtu() busy (err %d), retry %d/%d", err, attempt, MTU_UPDATE_RETRY_COUNT);
            k_sleep(K_MSEC(MTU_UPDATE_RETRY_DELAY_MS));
            continue;
        }

        LOG_ERR("bt_gatt_exchange_mtu() failed (err %d)", err);
        return;
    }

    LOG_ERR("bt_gatt_exchange_mtu() failed after retries (last err %d)", err);
}

static void log_local_ble_addresses(void)
{
    bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
    size_t count = CONFIG_BT_ID_MAX;

    bt_id_get(addrs, &count);

    if (count == 0U) {
        LOG_WRN("No local BLE identity address found");
        printk("BLE_ADDR: unavailable (count=0)\n");
        return;
    }

    for (size_t i = 0; i < count; i++) {
        char addr[BT_ADDR_LE_STR_LEN];

        bt_addr_le_to_str(&addrs[i], addr, sizeof(addr));
        LOG_INF("BLE identity[%u]: %s", (unsigned int) i, addr);
        printk("BLE_ADDR[%u]: %s\n", (unsigned int) i, addr);
    }
}

static int ensure_local_ble_identity(void)
{
#if defined(CONFIG_BT_SETTINGS)
    int err = settings_load();
    if (err && err != -ENOENT) {
        LOG_ERR("Failed to load BT settings (err %d)", err);
        return err;
    }
#endif

    bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
    size_t count = CONFIG_BT_ID_MAX;

    bt_id_get(addrs, &count);
    if (count > 0U) {
        return 0;
    }

    int id = bt_id_create(NULL, NULL);
    if (id < 0) {
        LOG_ERR("Failed to create local BLE identity (err %d)", id);
        return id;
    }

    LOG_INF("Created local BLE identity %d", id);
    return 0;
}

//
// Ring Buffer
//

#define NET_BUFFER_HEADER_SIZE 3
#define RING_BUFFER_HEADER_SIZE 2
static uint8_t tx_queue[NETWORK_RING_BUF_SIZE * (CODEC_OUTPUT_MAX_BYTES + RING_BUFFER_HEADER_SIZE)];
static uint8_t tx_buffer[CODEC_OUTPUT_MAX_BYTES + RING_BUFFER_HEADER_SIZE];
static uint8_t tx_buffer_2[CODEC_OUTPUT_MAX_BYTES + RING_BUFFER_HEADER_SIZE];
static uint32_t tx_buffer_size = 0;
static struct ring_buf ring_buf;
K_SEM_DEFINE(tx_queue_sem, 0, NETWORK_RING_BUF_SIZE);

static bool write_to_tx_queue(uint8_t *data, size_t size)
{
#ifdef CONFIG_OMI_ENABLE_MONITOR
    // Increment the counter
    monitor_inc_tx_queue_write();
#endif

    if (size > CODEC_OUTPUT_MAX_BYTES) {
        return false;
    }

    // Copy data (TODO: Avoid this copy)
    tx_buffer_2[0] = size & 0xFF;
    tx_buffer_2[1] = (size >> 8) & 0xFF;
    memcpy(tx_buffer_2 + RING_BUFFER_HEADER_SIZE, data, size);

    // Write to ring buffer
    int written =
        ring_buf_put(&ring_buf,
                     tx_buffer_2,
                     (CODEC_OUTPUT_MAX_BYTES + RING_BUFFER_HEADER_SIZE)); // It always fits completely or not at all
    if (written != CODEC_OUTPUT_MAX_BYTES + RING_BUFFER_HEADER_SIZE) {
        return false;
    } else {
        k_sem_give(&tx_queue_sem);
        return true;
    }
}

static bool read_from_tx_queue()
{

    // Read from ring buffer
    // memset(tx_buffer, 0, sizeof(tx_buffer));
    uint32_t package_size = CODEC_OUTPUT_MAX_BYTES + RING_BUFFER_HEADER_SIZE;
    tx_buffer_size = ring_buf_get(&ring_buf, tx_buffer, package_size); // It always fits completely or not at all
    if (tx_buffer_size != package_size) {
        // LOG_ERR("Failed to read from ring buffer. not enough data %d", tx_buffer_size);
        return false;
    }

    // Adjust size
    tx_buffer_size = tx_buffer[0] + (tx_buffer[1] << 8);

    return true;
}

//
// Pusher
//

// Called by the BT stack when an audio notification has been sent and its
// TX buffer returned to the pool. Releases the throttle semaphore slot.
static void on_audio_tx_done(struct bt_conn *conn, void *user_data)
{
    ARG_UNUSED(conn);
    ARG_UNUSED(user_data);
    k_sem_give(&audio_tx_sem);
}

// Shared TX-slot reservation. The storage-sync path takes/releases the same
// semaphore as the audio pusher, so audio + sync together never consume the
// last AUDIO_TX_RESERVED_SLOTS buffers -> they stay free for short control
// notifications (battery/charging/status), which were otherwise starved (-ENOMEM)
// during a sync.
int transport_bulk_tx_acquire(k_timeout_t timeout)
{
    return k_sem_take(&audio_tx_sem, timeout);
}

void transport_bulk_tx_release(void)
{
    k_sem_give(&audio_tx_sem);
}

// Thread
K_THREAD_STACK_DEFINE(pusher_stack, 4096);
static struct k_thread pusher_thread;
static uint16_t packet_next_index = 0;

// Define buffer sizes based on configuration and potential MTU
#define MAX_POSSIBLE_MTU 517
static uint8_t pusher_temp_data[MAX_POSSIBLE_MTU];

static bool push_to_gatt(struct bt_conn *conn)
{
    uint8_t *buffer = tx_buffer + RING_BUFFER_HEADER_SIZE;
    uint32_t offset = 0;
    uint8_t index = 0;
    int retry_count = 0;
    const int max_retries = 3;

    while (offset < tx_buffer_size) {
        uint32_t packet_size = MIN(current_mtu - NET_BUFFER_HEADER_SIZE, tx_buffer_size - offset);

        int sem_err = k_sem_take(&audio_tx_sem, K_MSEC(100));
        if (sem_err) {
#ifdef CONFIG_OMI_ENABLE_MONITOR
            monitor_inc_sem_timeout();
#endif
            return false;
        }

        uint32_t id = packet_next_index++;
        pusher_temp_data[0] = id & 0xFF;
        pusher_temp_data[1] = (id >> 8) & 0xFF;
        pusher_temp_data[2] = index;
        memcpy(pusher_temp_data + NET_BUFFER_HEADER_SIZE, buffer + offset, packet_size);

        offset += packet_size;
        index++;

        retry_count = 0;
        while (retry_count < max_retries) {
            // Try send notification with completion callback to release the throttle slot.
            // bt_gatt_notify_cb only invokes the callback when it returns 0 (success),
            // so there is no risk of double-releasing the semaphore in the error path below.
            struct bt_gatt_notify_params params = {
                .attr = &audio_service.attrs[1],
                .data = pusher_temp_data,
                .len = packet_size + NET_BUFFER_HEADER_SIZE,
                .func = on_audio_tx_done,
                .user_data = NULL,
            };
            int err = bt_gatt_notify_cb(conn, &params);

            if (err) {
#ifdef CONFIG_OMI_ENABLE_MONITOR
                monitor_inc_gatt_notify_fail();
#endif
                LOG_DBG("bt_gatt_notify_cb failed (err %d)", err);
                LOG_DBG("MTU: %d, packet_size: %d", current_mtu, packet_size + NET_BUFFER_HEADER_SIZE);
                k_sleep(K_MSEC(1));
                retry_count++;
                continue;
            }

            // Success (slot released in on_audio_tx_done callback)
#ifdef CONFIG_OMI_ENABLE_MONITOR
            monitor_inc_gatt_notify();
#endif
            transport_mark_audio_tx();
            break;
        }

        if (retry_count >= max_retries) {
            LOG_ERR("Failed to send packet after %d retries", max_retries);
            // bt_gatt_notify_cb never succeeded so its callback will never fire;
            // release the throttle slot manually.
            k_sem_give(&audio_tx_sem);
            return false;
        }
    }

    return true;
}

#define OPUS_PREFIX_LENGTH 1
#define OPUS_PADDED_LENGTH 80
static uint32_t offset = 0;
static uint16_t buffer_offset = 0;

#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
static uint8_t storage_temp_data[MAX_WRITE_SIZE];
bool write_to_storage(void)
{
    uint8_t *buffer = tx_buffer + 2;
    uint8_t packet_size = (uint8_t) (tx_buffer_size + OPUS_PREFIX_LENGTH);

    // buffer_offset = buffer_offset+amount_to_fill;
    // check if adding the new packet will cause a overflow
    if (buffer_offset + packet_size > MAX_WRITE_SIZE - 1) {

        storage_temp_data[buffer_offset] = tx_buffer_size;
        uint8_t *write_ptr = storage_temp_data;
        write_to_file(write_ptr, MAX_WRITE_SIZE);

        buffer_offset = packet_size;
        storage_temp_data[0] = tx_buffer_size;
        memcpy(storage_temp_data + 1, buffer, tx_buffer_size);

    } else if (buffer_offset + packet_size == MAX_WRITE_SIZE - 1) {
        // exact frame needed
        storage_temp_data[buffer_offset] = tx_buffer_size;
        memcpy(storage_temp_data + buffer_offset + 1, buffer, tx_buffer_size);
        buffer_offset = 0;
        uint8_t *write_ptr = (uint8_t *) storage_temp_data;
        write_to_file(write_ptr, MAX_WRITE_SIZE);
    } else {
        storage_temp_data[buffer_offset] = tx_buffer_size;
        memcpy(storage_temp_data + buffer_offset + 1, buffer, tx_buffer_size);
        buffer_offset = buffer_offset + packet_size;
    }

#ifdef CONFIG_OMI_ENABLE_MONITOR
    monitor_inc_storage_write();
#endif
    return true;
}
#endif

static bool use_storage = true;
#define MAX_FILES 10
#define MAX_AUDIO_FILE_SIZE 300000
static int recent_file_size_updated = 0;
static uint8_t heartbeat_count = 0;

void test_pusher(void)
{
    uint32_t runs_count = 0;
    while (1) {
        k_sleep(K_MSEC(1));
        struct bt_conn *conn = current_connection;
        if (conn) {
            conn = bt_conn_ref(conn);
        }
        bool valid = true;
        if (current_mtu < MINIMAL_PACKET_SIZE) {
            valid = false;
        } else if (!conn) {
            valid = false;
        } else if (runs_count % 100 == 0) {
            valid = bt_gatt_is_subscribed(conn, &audio_service.attrs[1], BT_GATT_CCC_NOTIFY); // Check if subscribed
        }
        if (valid) {
            // Expected 100 packages per seconds
            bool sent = push_to_gatt(conn);
            if (!sent) {
                // k_sleep(K_MSEC(50));
            }
        }
        if (conn) {
            bt_conn_unref(conn);
        }
        runs_count++;
        k_yield();
    }
}

void pusher(void)
{
    k_msleep(500);
    while (!atomic_get(&pusher_stop_flag)) {
        k_sem_take(&tx_queue_sem, K_FOREVER);
        if (atomic_get(&pusher_stop_flag)) {
            break;
        }

        while (read_from_tx_queue()) {
            struct bt_conn *conn = current_connection;
            bool is_subscribed = false;
            if (conn) {
                conn = bt_conn_ref(conn);
                if (current_mtu >= MINIMAL_PACKET_SIZE) {
                    is_subscribed = bt_gatt_is_subscribed(conn, &audio_service.attrs[1], BT_GATT_CCC_NOTIFY);
                }
            }

            if (conn && is_subscribed) {
                push_to_gatt(conn);
                bt_conn_unref(conn);
            } else if (!conn) {
#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
                if (is_sd_on()) {
                    storage_full_warned = false;
                    write_to_storage();
                } else {
                    if (!storage_full_warned) {
                        LOG_WRN("Offline storage unavailable");
                        storage_full_warned = true;
                    }
                }
#endif
            } else {
                bt_conn_unref(conn);
                k_sleep(K_MSEC(10));
            }
        }
    }
}

static K_SEM_DEFINE(power_notice_sent_sem, 0, 1);

static void power_notice_sent(struct bt_conn *conn, void *user_data)
{
    ARG_UNUSED(conn);
    ARG_UNUSED(user_data);

    k_sem_give(&power_notice_sent_sem);
}

/* Sends the notice on one connection. bt_conn_foreach() takes its own reference on the connection before it calls
 * this and drops it after, so nothing here reads current_connection (a disconnect on the BT RX thread can clear
 * that pointer at any time). The notice, its parameters and the semaphore are static: this runs once, from the one
 * power-off thread, and the data outlives the call whatever the stack does with it on the timeout path. */
static void power_notice_to_conn(struct bt_conn *conn, void *data)
{
    static uint8_t notice[POWER_NOTICE_LEN];
    static struct bt_gatt_notify_params params;
    enum power_cause cause = *(const enum power_cause *)data;
    struct bt_conn_info info;
    uint16_t battery_mv = 0;

    if (bt_conn_get_info(conn, &info) != 0 || info.state != BT_CONN_STATE_CONNECTED) {
        return;
    }
    if (!bt_gatt_is_subscribed(conn, &audio_service.attrs[TELEMETRY_ATTR_INDEX], BT_GATT_CCC_NOTIFY)) {
        return;
    }

#ifdef CONFIG_OMI_ENABLE_BATTERY
    if (battery_get_millivolt(&battery_mv) != 0) {
        battery_mv = 0;
    }
#endif
    power_policy_encode_notice(notice, cause, battery_mv, (uint32_t)(k_uptime_get() / 1000));

    params.attr = &audio_service.attrs[TELEMETRY_ATTR_INDEX];
    params.data = notice;
    params.len = sizeof(notice);
    params.func = power_notice_sent;
    params.user_data = NULL;

    k_sem_reset(&power_notice_sent_sem);
    int err = bt_gatt_notify_cb(conn, &params);
    if (err) {
        LOG_WRN("Power-down notice not sent (err %d)", err);
    } else if (k_sem_take(&power_notice_sent_sem, K_MSEC(300)) == 0) {
        k_msleep(50); /* let the controller put it on air before the disconnect */
    } else {
        LOG_WRN("Power-down notice not confirmed in time");
    }
}

/* Best effort: one 8-byte record on the telemetry characteristic (power_policy.h) so the phone knows the
 * link ends on purpose. Only a subscribed peer gets it; a failure never stops the shutdown. Runs on the
 * power-off thread; the completion callback runs on the system workqueue, which is not blocked here. */
void transport_send_power_down_notice(enum power_cause cause)
{
    bt_conn_foreach(BT_CONN_TYPE_LE, power_notice_to_conn, &cause);
}

int transport_off()
{
    // Stop pusher thread when transport is turned off
    atomic_set(&pusher_stop_flag, 1);
    k_sem_give(&tx_queue_sem);
    int ret = k_thread_join(&pusher_thread, K_MSEC(500));
    if (ret != 0) {
        LOG_WRN("Pusher thread did not terminate in time (err %d)", ret);
        k_thread_abort(&pusher_thread);
        LOG_WRN("Pusher thread aborted during transport_off");
    }

    // The disconnect callback may not run before bt_disable(): stop the link-policy works and drop
    // their reference here so no handler issues HCI commands into a disabled stack. The flag goes
    // first, so a connect callback that publishes after this release drops its reference again and
    // nothing is scheduled or acts from here on.
    atomic_set(&link_works_stopped, 1);
    link_works_release();

    // First disconnect any active connections
    if (current_connection != NULL) {
        bt_conn_disconnect(current_connection, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        bt_conn_unref(current_connection);
        current_connection = NULL;
    }

    // Stop advertising
    int err = bt_le_adv_stop();
    if (err) {
        LOG_ERR("Failed to stop Bluetooth advertising %d", err);
    }

    // Disable Bluetooth
    err = bt_disable();
    if (err) {
        LOG_ERR("Failed to disable Bluetooth %d", err);
    }

    // Pull the rfsw control low
#ifdef CONFIG_OMI_ENABLE_RFSW_CTRL
    err = gpio_pin_set_dt(&rfsw_en, 0);
    if (err) {
        LOG_ERR("Failed to pull the rfsw control low %d", err);
    }
#endif

    // Ensure all Bluetooth resources are cleaned up
    is_connected = false;
    current_mtu = 0;

#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    storage_is_on = false;
#endif

    return 0;
}

// periodic advertising
int transport_start()
{
    int err = 0;

    k_work_init_delayable(&control_action_work, control_action_handler);

    // Pull the nfsw control high
#ifdef CONFIG_OMI_ENABLE_RFSW_CTRL
    err = gpio_pin_configure_dt(&rfsw_en, (GPIO_OUTPUT | NRF_GPIO_DRIVE_S0H1));
    if (err) {
        LOG_ERR("Failed to get the rfsw pin config (err %d)", err);
    } else {
        err = gpio_pin_set_dt(&rfsw_en, 1);
        if (err) {
            LOG_ERR("Failed to pull the rfsw pin control high (err %d)", err);
        }
    }
#endif

    link_strikes_on_boot();

    // Configure callbacks
    bt_conn_cb_register(&_callback_references);

    // Enable Bluetooth
    err = bt_enable(NULL);
    if (err) {
        LOG_ERR("Transport bluetooth init failed (err %d)", err);
        return err;
    }

    LOG_INF("Transport bluetooth initialized");

    err = ensure_local_ble_identity();
    if (err) {
        LOG_WRN("Continuing without confirmed BLE identity (err %d)", err);
    }

    // Production-line helper: emit local BLE addresses on UART for fixture parsing.
    log_local_ble_addresses();

    if (IS_ENABLED(CONFIG_SHELL_BT_NUS)) {
        err = shell_bt_nus_init();
        if (err) {
            LOG_ERR("BT NUS shell init failed (err %d)", err);
            return err;
        }
        LOG_INF("BT NUS shell initialized");
    }

    //  Enable accelerometer
#ifdef CONFIG_OMI_ENABLE_ACCELEROMETER
    err = accel_start();
    if (!err) {
        LOG_INF("Accelerometer failed to activate\n");
    } else {
        LOG_INF("Accelerometer initialized");
        register_accel_service(current_connection);
    }
#endif
    //  Enable button
#ifdef CONFIG_OMI_ENABLE_BUTTON
    button_init();
    register_button_service();
    activate_button_work();
#endif

// Initialize and register Haptic service if enabled
#ifdef CONFIG_OMI_ENABLE_HAPTIC
    // Note: haptic_init() is called in main.c
    register_haptic_service();
    LOG_INF("Haptic service registered via transport");
#endif

#ifdef CONFIG_OMI_ENABLE_SPEAKER
    err = speaker_init();
    if (err) {
        LOG_ERR("Speaker failed to start");
        return 0;
    }
    LOG_INF("Speaker initialized");
    register_speaker_service();

#endif

    // Start advertising
    bt_gatt_service_register(&audio_service);
    bt_gatt_service_register(&settings_service);
    bt_gatt_service_register(&features_service);
    bt_gatt_service_register(&time_sync_service);
    bt_gatt_service_register(&control_service);

#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
    // Register storage service for offline audio
    memset(storage_temp_data, 0, OPUS_PADDED_LENGTH * 4);
    bt_gatt_service_register(&storage_service);
#endif
    err = bt_le_adv_start(BT_LE_ADV_CONN, bt_ad, ARRAY_SIZE(bt_ad), bt_sd, ARRAY_SIZE(bt_sd));
    if (err) {
        LOG_ERR("Transport advertising failed to start (err %d), continuing without BLE", err);
        // Non-fatal: continue with pusher and ring buffer so offline recording works
    } else {
        LOG_INF("Advertising successfully started");
    }

#ifdef CONFIG_OMI_ENABLE_BATTERY
    int battErr = 0;
    battErr |= battery_charge_start();
    if (battErr) {
        LOG_ERR("Battery init failed (err %d)", battErr);
    } else {
        LOG_INF("Battery initialized");
    }

    k_work_schedule(&battery_work, K_MSEC(3000));
#endif

    // Start pusher
    ring_buf_init(&ring_buf, sizeof(tx_queue), tx_queue);
    if (ring_buf_is_empty(&ring_buf)) {
        LOG_INF("Ring buffer successfully initialized");
    } else {
        LOG_ERR("Ring buffer initialization failed");
        return -1;
    }

    struct k_thread *thread = k_thread_create(&pusher_thread,
                                              pusher_stack,
                                              K_THREAD_STACK_SIZEOF(pusher_stack),
                                              (k_thread_entry_t) pusher,
                                              NULL,
                                              NULL,
                                              NULL,
                                              K_PRIO_PREEMPT(7),
                                              0,
                                              K_NO_WAIT);
    if (thread == NULL) {
        LOG_ERR("Failed to create pusher thread");
        return -1;
    }

    LOG_INF("Pusher successfully started");

    return 0;
}

struct bt_conn *get_current_connection()
{
    return current_connection;
}

int broadcast_audio_packets(uint8_t *buffer, size_t size)
{
    if (!write_to_tx_queue(buffer, size)) {
        return -1;
    }
    return 0;
}
