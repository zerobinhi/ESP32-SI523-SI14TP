/**
 * @file svc_power.h
 * @brief Activity tracking and hook-driven Light Sleep coordination service.
 *
 * Peripheral drivers and upper modules register lightweight sleep/wake hooks and
 * optional GPIO wakeup sources instead of svc_power depending directly on drivers.
 */

#ifndef SVC_POWER_H
#define SVC_POWER_H

#include <driver/gpio.h>
#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Query callback returning true when a subsystem prevents light sleep.
 */
typedef bool (*svc_power_busy_fn_t)(void *ctx);

/**
 * @brief Pre-sleep preparation hook (returning non-OK aborts entering light sleep).
 */
typedef esp_err_t (*svc_power_pre_sleep_fn_t)(void *ctx);

/**
 * @brief Post-wake recovery hook.
 * @param[in] gpio_triggered true if light sleep exited on this participant's wakeup GPIO level.
 * @param[in] ctx            Participant context pointer.
 */
typedef void (*svc_power_post_wake_fn_t)(bool gpio_triggered, void *ctx);

/**
 * @brief Registration descriptor for a power-managed peripheral or application service.
 */
typedef struct
{
    const char *name;                       /**< Short diagnostic name (string literal) */
    gpio_num_t wakeup_gpio;                 /**< GPIO_NUM_NC if no wakeup pin */
    gpio_int_type_t wakeup_level;           /**< Light sleep wakeup level (LOW_LEVEL / HIGH_LEVEL) */
    gpio_int_type_t active_edge;            /**< Normal runtime edge interrupt mode */
    bool pulse_wakeup;                      /**< True if IRQ is a brief pulse (~8ms) that may return idle before wake sampling */
    svc_power_busy_fn_t is_busy;            /**< Optional activity/busy blocker */
    svc_power_pre_sleep_fn_t on_pre_sleep;  /**< Optional suspend hook before sleep */
    svc_power_post_wake_fn_t on_post_wake;  /**< Optional resume hook after sleep */
    void *ctx;                              /**< Opaque caller context */
} svc_power_participant_t;

/**
 * @brief Initialize activity timestamp tracking and launch the power management task.
 *
 * @param[in] idle_timeout_sec Inactivity duration in seconds before entering light sleep.
 * @return esp_err_t ESP_OK on success, ESP_ERR_INVALID_ARG if timeout is 0, or ESP_ERR_NO_MEM.
 */
esp_err_t svc_power_init(uint32_t idle_timeout_sec);

/**
 * @brief Register a participant module with optional GPIO wakeup and sleep/wake hooks.
 *
 * @param[in] participant Descriptor to register (must not be NULL).
 * @return esp_err_t ESP_OK on success, ESP_ERR_INVALID_STATE if uninitialized, ESP_ERR_NO_MEM if full.
 */
esp_err_t svc_power_register(const svc_power_participant_t *participant);

/**
 * @brief Update the latest user/device activity timestamp (thread-safe).
 */
void svc_power_touch_activity(void);

/**
 * @brief Retrieve the latest activity timestamp in microseconds since boot (thread-safe).
 */
int64_t svc_power_get_last_activity_us(void);

/**
 * @brief Request immediate entry into Light Sleep without waiting for the idle timeout.
 *
 * @return esp_err_t ESP_OK if the power task was signaled, ESP_ERR_INVALID_STATE if not running.
 */
esp_err_t svc_power_request_sleep_now(void);

/**
 * @brief Return true while processing a manual immediate sleep transition.
 */
bool svc_power_is_manual_sleep(void);

/**
 * @brief Serialize a short critical operation (e.g. door unlock) with Light Sleep entry.
 */
esp_err_t svc_power_critical_op_enter(void);

/**
 * @brief Release a critical operation lock acquired by svc_power_critical_op_enter().
 */
void svc_power_critical_op_exit(void);

#ifdef __cplusplus
}
#endif

#endif /* SVC_POWER_H */
