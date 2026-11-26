/**
 * @file drv_lock.h
 * @brief Door lock actuator GPIO driver with hardware-timed automatic relock.
 */

#ifndef DRV_LOCK_H
#define DRV_LOCK_H

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize lock actuator GPIO (active-low via bsp_board) and auto-relock timer.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_lock_init(void);

/**
 * @brief Force immediate lock state and release timer resources.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_lock_deinit(void);

/**
 * @brief Activate door unlock output and schedule automatic relock after @p hold_ms.
 *
 * @param[in] hold_ms Unlock duration in milliseconds (must be > 0)
 * @return esp_err_t  ESP_OK on success, ESP_ERR_INVALID_STATE if uninitialized
 */
esp_err_t drv_lock_unlock(uint32_t hold_ms);

/**
 * @brief Immediately return lock actuator to locked state and cancel pending timer.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_lock_force_lock(void);

/**
 * @brief Query whether the lock actuator is currently held in the unlocked state.
 */
bool drv_lock_is_unlocked(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_LOCK_H */
