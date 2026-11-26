/**
 * @file app_lock_mgr.h
 * @brief Central Smart Lock business orchestrator binding sensors, credentials,
 *        actuators, UI animations, power hooks, and upper portal notifications.
 */

#ifndef APP_LOCK_MGR_H
#define APP_LOCK_MGR_H

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Asynchronous downstream portal notifications emitted by lock workflows.
 */
typedef enum
{
    APP_LOCK_NET_EVT_OP_RESULT = 0,   /**< Operation status + message payload */
    APP_LOCK_NET_EVT_CARD_LIST,       /**< RFID card library changed -> push list */
    APP_LOCK_NET_EVT_FINGER_LIST,     /**< Fingerprint library changed -> push list */
    APP_LOCK_NET_EVT_BATTERY,         /**< Battery voltage / tier updated */
} app_lock_net_evt_type_t;

typedef struct
{
    app_lock_net_evt_type_t type;
    const char *message;
    bool success;
    int battery_mv;
    uint8_t battery_level;
} app_lock_net_evt_t;

/**
 * @brief Callback signature for optional presentation layers (e.g. WebSocket portal).
 */
typedef void (*app_lock_net_cb_t)(const app_lock_net_evt_t *evt, void *user_ctx);

/**
 * @brief Bring up credentials, display/UI, battery, buzzer/actuator, touch/RFID/fingerprint
 *        drivers, and register all sleep participants with svc_power.
 *
 * @return esp_err_t ESP_OK when core system is operational (logs per-peripheral errors cleanly)
 */
esp_err_t app_lock_mgr_init(void);

/**
 * @brief Register presentation-layer listener for async operation & inventory sync events.
 */
void app_lock_mgr_register_net_cb(app_lock_net_cb_t cb, void *user_ctx);

/**
 * @brief Execute a remote unlock request originating from the management portal.
 */
esp_err_t app_lock_mgr_remote_unlock(void);

/**
 * @brief Arm card enrollment mode waiting for next RFID card tap.
 */
esp_err_t app_lock_mgr_start_add_card(void);

/**
 * @brief Disarm pending card enrollment mode.
 */
void app_lock_mgr_cancel_add_card(void);

/**
 * @brief Delete a registered RFID card UID and update UI/portal state.
 */
esp_err_t app_lock_mgr_delete_card(const uint8_t *uid, uint8_t uid_len);

/**
 * @brief Delete a registered RFID card by legacy 64-bit decimal ID fallback.
 */
esp_err_t app_lock_mgr_delete_card_legacy(uint64_t legacy_id);

/**
 * @brief Clear all registered RFID cards and update UI/portal state.
 */
esp_err_t app_lock_mgr_clear_cards(void);

/**
 * @brief Begin interactive 5-step ZW111 fingerprint enrollment.
 */
esp_err_t app_lock_mgr_start_enroll_finger(void);

/**
 * @brief Cancel active or pending fingerprint enrollment.
 */
esp_err_t app_lock_mgr_cancel_enroll_finger(void);

/**
 * @brief Delete a single fingerprint template ID (0..99).
 */
esp_err_t app_lock_mgr_delete_finger(uint8_t finger_id);

/**
 * @brief Erase all fingerprint templates on ZW111 sensor.
 */
esp_err_t app_lock_mgr_clear_fingers(void);

/**
 * @brief Snapshot enrolled fingerprint template IDs from sensor driver cache.
 */
size_t app_lock_mgr_get_finger_ids_snapshot(uint8_t *out_ids, size_t max_count);

/**
 * @brief Notify UI that system/Wi-Fi/passcode settings were saved from portal.
 */
void app_lock_mgr_notify_settings_saved(bool success);

/**
 * @brief Return remaining local authentication lockout seconds (0 if not locked out).
 */
uint32_t app_lock_mgr_get_lockout_remain_sec(void);

/**
 * @brief Re-baseline Si523 ACD once Wi-Fi SoftAP TX beacons are active.
 */
void app_lock_mgr_on_wifi_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_LOCK_MGR_H */
