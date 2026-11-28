/**
 * @file drv_zw111.h
 * @brief Pure ZW111 optical fingerprint UART protocol & power-control driver.
 *
 * Encapsulates frame checksums, 0x55 boot-handshake fallback, dynamic UART
 * lifecycle, and finger-library command sequencing. Upper business layers subscribe
 * to structured events via drv_zw111_event_cb_t without driver coupling to UI, buzzer,
 * or Web portal handlers.
 */

#ifndef DRV_ZW111_H
#define DRV_ZW111_H

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DRV_ZW111_MAX_FINGERS    100U
#define DRV_ZW111_ENROLL_STEPS   5U

typedef enum
{
    DRV_ZW111_EVT_TOUCH_WAKEUP = 0,   /**< Touch INT woke sensor into verify flow */
    DRV_ZW111_EVT_INDEX_SYNCED,       /**< Boot index table parsed; data.index holds snapshot */
    DRV_ZW111_EVT_VERIFY_RESULT,      /**< 1:N identification finished */
    DRV_ZW111_EVT_VERIFY_TIMEOUT,     /**< Capture or identify timed out */
    DRV_ZW111_EVT_ENROLL_WAIT,        /**< Enroll started, waiting for finger placement */
    DRV_ZW111_EVT_ENROLL_STEP,        /**< Enroll press/retry progress step */
    DRV_ZW111_EVT_ENROLL_DONE,        /**< Enroll completed/failed/duplicate/full/canceled */
    DRV_ZW111_EVT_DELETE_DONE,        /**< Single template deletion completed */
    DRV_ZW111_EVT_CLEAR_DONE,         /**< Full template library clear completed */
} drv_zw111_evt_type_t;

typedef enum
{
    DRV_ZW111_ENROLL_OK = 0,
    DRV_ZW111_ENROLL_FAIL,
    DRV_ZW111_ENROLL_FULL,
    DRV_ZW111_ENROLL_EXISTS,
    DRV_ZW111_ENROLL_CANCELED,
} drv_zw111_enroll_status_t;

typedef struct
{
    drv_zw111_evt_type_t type;
    union
    {
        struct
        {
            uint8_t count;
            uint8_t ids[DRV_ZW111_MAX_FINGERS];
        } index;
        struct
        {
            bool matched;
            int16_t finger_id;
            uint16_t score;
        } verify;
        struct
        {
            drv_zw111_enroll_status_t status;
            uint8_t step;
            uint8_t total_steps;
            int16_t finger_id;
        } enroll;
        struct
        {
            bool success;
            int16_t finger_id;
        } manage;
    };
} drv_zw111_event_t;

/**
 * @brief Callback invoked outside internal mutex when ZW111 state or commands complete.
 */
typedef void (*drv_zw111_event_cb_t)(const drv_zw111_event_t *evt, void *user_ctx);

/**
 * @brief Initialize ZW111 GPIOs, sleep timer, synchronization primitives, and power-on index sync.
 *
 * @param[in] cb       Event callback (may be NULL)
 * @param[in] user_ctx Opaque pointer passed to @p cb
 * @return esp_err_t   ESP_OK on success, or error code with rollback
 */
esp_err_t drv_zw111_init(drv_zw111_event_cb_t cb, void *user_ctx);

/**
 * @brief Shut down sensor, stop tasks/timers, and free driver handles.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_zw111_deinit(void);

/**
 * @brief Query whether sensor is currently powered on / executing a command.
 */
bool drv_zw111_is_active(void);

/**
 * @brief Query whether interactive fingerprint enrollment is currently active.
 */
bool drv_zw111_is_enrolling(void);

/**
 * @brief Copy sorted enrolled fingerprint IDs into caller buffer.
 *
 * @param[out] out_ids   Destination buffer
 * @param[in]  max_count Capacity of @p out_ids
 * @return size_t        Number of IDs copied
 */
size_t drv_zw111_get_finger_ids_snapshot(uint8_t *out_ids, size_t max_count);

/**
 * @brief Request interactive 5-step fingerprint enrollment in next free slot.
 *
 * @return ESP_OK, ESP_ERR_NO_MEM (library full), ESP_ERR_TIMEOUT, or driver error
 */
esp_err_t drv_zw111_request_enroll(void);

/**
 * @brief Cancel any pending/active fingerprint enrollment.
 */
esp_err_t drv_zw111_request_cancel_enroll(void);

/**
 * @brief Request deletion of one fingerprint template ID (0..99).
 */
esp_err_t drv_zw111_request_delete(uint8_t finger_id);

/**
 * @brief Request erasing the entire fingerprint library inside ZW111.
 */
esp_err_t drv_zw111_request_clear_all(void);

/**
 * @brief Power down / cancel active operations prior to system Light Sleep.
 */
void drv_zw111_force_shutdown_for_sleep(void);

/**
 * @brief Force immediate UART teardown and power-off if graceful sleep handshake timed out.
 */
void drv_zw111_power_off_now(void);

/**
 * @brief Notify fingerprint wakeup task that touch INT woke the MCU from Light Sleep.
 */
void drv_zw111_notify_wakeup(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_ZW111_H */
