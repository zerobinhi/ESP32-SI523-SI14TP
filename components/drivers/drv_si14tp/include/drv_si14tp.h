/**
 * @file drv_si14tp.h
 * @brief Pure Si14TP 14-channel capacitive touch keypad hardware driver.
 *
 * Scans pressed keys on IRQ and dispatches decoded key characters via callback
 * without holding passwords, accessing NVS, or controlling UI/actuators.
 */

#ifndef DRV_SI14TP_H
#define DRV_SI14TP_H

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Callback invoked whenever a valid keypad touch ('0'..'9', '*', '#') is read.
 *
 * @param[in] key      Decoded ASCII key character
 * @param[in] user_ctx Opaque user context passed to drv_si14tp_init()
 */
typedef void (*drv_si14tp_key_cb_t)(char key, void *user_ctx);

/**
 * @brief Initialize Si14TP I2C device, GPIO reset/enable/IRQ, registers, and scan task.
 *
 * @param[in] cb       Key event callback (may be NULL)
 * @param[in] user_ctx User context pointer passed to @p cb
 * @return esp_err_t   ESP_OK on success, or error code on I2C/GPIO/task failure
 */
esp_err_t drv_si14tp_init(drv_si14tp_key_cb_t cb, void *user_ctx);

/**
 * @brief Stop scan task, remove ISR handler, and release I2C/semaphore resources.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_si14tp_deinit(void);

/**
 * @brief Signal driver task that Si14TP INT pin triggered a light-sleep GPIO wakeup.
 */
void drv_si14tp_notify_wakeup(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_SI14TP_H */
