/**
 * @file drv_si523.h
 * @brief Pure Si523 13.56MHz RFID reader + ACD low-power card-detection driver.
 *
 * Manages RF Type-A anticollision, noise-adaptive ACD calibration, and shared I2C
 * yielding polling. Decoded UIDs are reported upstream via callback; contains zero
 * NVS persistence, UI, buzzer, or web server coupling.
 */

#ifndef DRV_SI523_H
#define DRV_SI523_H

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DRV_SI523_UID_MAX_LEN 10U

/**
 * @brief Callback invoked after a valid ISO14443A UID is read and Si523 has re-entered ACD.
 *
 * @param[in] uid      Raw UID bytes
 * @param[in] uid_len  Byte length of UID (4, 7, or 10)
 * @param[in] user_ctx Opaque user pointer registered with drv_si523_init()
 */
typedef void (*drv_si523_card_cb_t)(const uint8_t *uid, uint8_t uid_len, void *user_ctx);

/**
 * @brief Initialize Si523 I2C/GPIO, run ACD noise calibration, and start reader task.
 *
 * @param[in] cb       Callback receiving detected UID events (may be NULL)
 * @param[in] user_ctx Context pointer forwarded to @p cb
 * @return esp_err_t   ESP_OK on success, or error code on I2C/GPIO/memory failure
 */
esp_err_t drv_si523_init(drv_si523_card_cb_t cb, void *user_ctx);

/**
 * @brief Stop Si523 reader task and release hardware/OS handles cleanly.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_si523_deinit(void);

/**
 * @brief Query whether Si523 is currently executing an active RF transaction or recalibration.
 *
 * @return true if busy reading/calibrating; false while polling silently in low-power ACD
 */
bool drv_si523_is_busy(void);

/**
 * @brief Notify reader task that Si523 INT pin woke the chip from light sleep.
 */
void drv_si523_notify_wakeup(void);

/**
 * @brief Request an asynchronous ACD noise-floor & baseline recalibration.
 *
 * Typically called after Wi-Fi SoftAP startup so RF beacon load is baked into baseline.
 */
esp_err_t drv_si523_recalibrate(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_SI523_H */
