/**
 * @file drv_battery.h
 * @brief Pure ADC battery voltage sampling and level estimation driver.
 *
 * Delivers battery telemetry changes to upper layers via registered callback
 * without any dependency on display or UI components.
 */

#ifndef DRV_BATTERY_H
#define DRV_BATTERY_H

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Coarse battery charge level derived from terminal voltage.
 */
typedef enum
{
    DRV_BAT_LEVEL_UNKNOWN = -1,
    DRV_BAT_LEVEL_EMPTY = 0,
    DRV_BAT_LEVEL_ONE_THIRD = 1,
    DRV_BAT_LEVEL_TWO_THIRD = 2,
    DRV_BAT_LEVEL_FULL = 3,
} drv_battery_level_t;

/**
 * @brief Callback invoked on battery state updates or low-voltage threshold crossings.
 *
 * @param[in] voltage_mv     Measured pack voltage in millivolts
 * @param[in] level          Classified charge tier
 * @param[in] low_triggered  true once on transition into DRV_BAT_LEVEL_EMPTY
 * @param[in] user_ctx       Opaque user pointer registered with drv_battery_init()
 */
typedef void (*drv_battery_cb_t)(int voltage_mv, drv_battery_level_t level,
                                 bool low_triggered, void *user_ctx);

/**
 * @brief Initialize ADC unit + curve-fitting calibration and start battery polling task.
 *
 * @param[in] cb       Optional callback for battery updates (may be NULL for poll-only use)
 * @param[in] user_ctx Context pointer passed back to @p cb
 * @return esp_err_t   ESP_OK on success, ESP_ERR_NO_MEM or ADC init error on failure
 * @note Rolls back ADC unit and calibration handles automatically if task creation fails.
 */
esp_err_t drv_battery_init(drv_battery_cb_t cb, void *user_ctx);

/**
 * @brief Stop battery polling task and release ADC/calibration handles.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_battery_deinit(void);

/**
 * @brief Return the latest measured battery pack voltage in millivolts.
 */
int drv_battery_get_mv(void);

/**
 * @brief Return the latest classified battery level.
 */
drv_battery_level_t drv_battery_get_level(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_BATTERY_H */
