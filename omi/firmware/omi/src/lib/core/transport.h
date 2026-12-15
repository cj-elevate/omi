#ifndef TRANSPORT_H
#define TRANSPORT_H

#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>

#include "power_policy.h"
#ifdef CONFIG_OMI_ENABLE_BATTERY
extern uint8_t battery_percentage;
#endif
/**
 * @brief Initialize the BLE transport logic
 *
 * Initializes the BLE Logic
 *
 * @return 0 if successful, negative errno code if error
 */
int transport_start();

/**
 * @brief Turn off the BLE transport
 *
 * @return 0 if successful, negative errno code if error
 */
int transport_off();

/**
 * @brief Record how this boot started, for the telemetry record (bytes 20 and 21).
 *
 * @param boot_class enum power_boot_class of the reset reason
 * @param last_shutdown_cause enum power_cause of the power-off before this boot (0 = none)
 */
void transport_set_boot_cause(uint8_t boot_class, uint8_t last_shutdown_cause);

/**
 * @brief Tell a subscribed phone the link ends on purpose (8-byte notice on the telemetry
 *        characteristic). Best effort and bounded (about 350 ms); returns when sent, not subscribed or failed.
 *
 * @param cause enum power_cause (power_policy.h)
 */
void transport_send_power_down_notice(enum power_cause cause);

/**
 * @brief Before a deliberate power-off, write this boot's strike count back to what it was before the
 *        boot (a power-off is not a crash). Skipped once the 5 minute clear ran and in safe mode.
 */
void transport_restore_boot_strikes(void);

/**
 * @brief Broadcast audio packets over BLE
 *
 * @param buffer Buffer containing audio data
 * @param size Size of the audio data
 * @return 0 if successful, negative errno code if error
 */
int broadcast_audio_packets(uint8_t *buffer, size_t size);

/**
 * @brief Get the current BLE connection
 *
 * @return Pointer to current connection, or NULL if not connected
 */
struct bt_conn *get_current_connection();

/**
 * @brief Acquire / release a shared BLE TX-throttle slot.
 *
 * The audio pusher and the storage-sync path both take a slot before each bulk
 * notification, capping their COMBINED in-flight count at
 * (CONFIG_BT_CONN_TX_MAX - reserved) so a couple of TX buffers always stay free
 * for short control notifications (battery / charging / status). The slot is
 * released from the notification's bt_gatt_notify_cb completion callback.
 *
 * @return acquire: 0 on success, negative errno on timeout.
 */
int transport_bulk_tx_acquire(k_timeout_t timeout);
void transport_bulk_tx_release(void);

/**
 * @brief Record that an audio notification was successfully sent.
 *
 * Called from push_to_gatt() on success. The heartbeat work item uses
 * this timestamp to decide whether to emit a keepalive.
 */
void transport_mark_audio_tx(void);

#endif // TRANSPORT_H
