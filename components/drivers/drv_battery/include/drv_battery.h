/**
 * @file drv_battery.h
 * @brief Battery voltage ADC sampling and threshold classification driver.
 */

#ifndef DRV_BATTERY_H
#define DRV_BATTERY_H

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Discrete battery charge tiers aligned with OLED status icon indices 0..3. */
typedef enum
{
    DRV_BAT_LEVEL_UNKNOWN  = -1,
    DRV_BAT_LEVEL_CRITICAL = 0,
    DRV_BAT_LEVEL_LOW      = 1,
    DRV_BAT_LEVEL_MID      = 2,
    DRV_BAT_LEVEL_HIGH     = 3
} drv_battery_level_t;

/**
 * @brief Callback invoked on battery level change, 0.1V voltage change, or low-battery entry.
 *
 * @param[in] voltage_mv Filtered battery pack voltage in millivolts.
 * @param[in] level      Discrete charge tier.
 * @param[in] low_edge   true on transition into DRV_BAT_LEVEL_CRITICAL.
 * @param[in] user_ctx   Opaque caller context passed to drv_battery_init().
 */
typedef void (*drv_battery_cb_t)(int voltage_mv, drv_battery_level_t level, bool low_edge, void *user_ctx);

/**
 * @brief Initialize ADC oneshot/calibration hardware and start the sampling task.
 *
 * @param[in] cb       Optional status change callback (may be NULL).
 * @param[in] user_ctx Opaque pointer forwarded to @p cb.
 * @return esp_err_t   ESP_OK on success, or ADC/task error code.
 */
esp_err_t drv_battery_init(drv_battery_cb_t cb, void *user_ctx);

/**
 * @brief Stop battery sampling task and release ADC resources.
 *
 * @return esp_err_t ESP_OK on success.
 */
esp_err_t drv_battery_deinit(void);

/** @brief Return latest measured battery voltage in millivolts (0 if unavailable). */
int drv_battery_get_mv(void);

/** @brief Return latest classified battery charge tier. */
drv_battery_level_t drv_battery_get_level(void);

/** @brief Wake battery sampling task immediately (e.g. after Light Sleep wakeup). */
void drv_battery_request_sample(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_BATTERY_H */
