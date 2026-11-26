/**
 * @file drv_buzzer.h
 * @brief Pure acoustic pattern driver for the smart lock buzzer.
 *
 * Completely decoupled from door lock actuators and authentication domains.
 */

#ifndef DRV_BUZZER_H
#define DRV_BUZZER_H

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Supported buzzer sound patterns.
 */
typedef enum
{
    DRV_BUZZER_PATTERN_KEY_TAP = 0,     /**< Crisp key press feedback beep */
    DRV_BUZZER_PATTERN_KEY_CLEAR,       /**< Double short tone on PIN clear */
    DRV_BUZZER_PATTERN_ERROR_SHORT,     /**< Short single error tone */
    DRV_BUZZER_PATTERN_UNLOCK_OK,       /**< Long confirmation tone on unlock */
    DRV_BUZZER_PATTERN_AUTH_FAIL,       /**< Double warning tone on auth rejection */
} drv_buzzer_pattern_t;

/**
 * @brief Configure buzzer GPIO, allocate playback queue, and launch worker task.
 *
 * @return esp_err_t ESP_OK on success, ESP_ERR_NO_MEM or GPIO error on failure
 * @note Cleans up allocated queue automatically if task creation fails.
 */
esp_err_t drv_buzzer_init(void);

/**
 * @brief Stop buzzer playback task and release queue resources.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_buzzer_deinit(void);

/**
 * @brief Enqueue an acoustic pattern for asynchronous non-blocking playback.
 *
 * @param[in] pattern Desired buzzer tone pattern
 * @return
 *      - ESP_OK if queued
 *      - ESP_ERR_INVALID_ARG for unknown pattern
 *      - ESP_ERR_INVALID_STATE if not initialized
 *      - ESP_ERR_TIMEOUT if queue is full
 */
esp_err_t drv_buzzer_play(drv_buzzer_pattern_t pattern);

#ifdef __cplusplus
}
#endif

#endif /* DRV_BUZZER_H */
