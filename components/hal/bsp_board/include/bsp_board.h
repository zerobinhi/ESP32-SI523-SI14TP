/**
 * @file bsp_board.h
 * @brief Board Support Package (HAL) owning shared I2C bus, GPIO ISR service,
 *        polarity-aware digital output abstraction, and sleep pad retention.
 */

#ifndef BSP_BOARD_H
#define BSP_BOARD_H

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Lazily initialize and retrieve the shared I2C master bus handle.
 *
 * @param[out] out_bus Destination pointer receiving the I2C bus handle. Must not be NULL.
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if out_bus is NULL
 *      - Other esp_err_t from i2c_new_master_bus() on failure
 * @note Thread-safe; not callable from ISR context.
 */
esp_err_t bsp_board_i2c_bus_get(i2c_master_bus_handle_t *out_bus);

/**
 * @brief Idempotently install the shared GPIO ISR service.
 *
 * @return
 *      - ESP_OK if the ISR service is ready (already installed or newly installed)
 *      - Other esp_err_t on driver error
 * @note Thread-safe; not callable from ISR context.
 */
esp_err_t bsp_board_gpio_isr_ensure(void);

/**
 * @brief Configure a digital output GPIO with optional active-low polarity tracking.
 *
 * Preloads the inactive/initial physical output latch BEFORE enabling the output
 * driver so active-low external stages (lock solenoid, power FET) never glitch LOW.
 *
 * @param[in] pin            Target GPIO number
 * @param[in] active_low     true if logical 1 corresponds to physical LOW
 * @param[in] initial_active Initial logical level (false = inactive/off, true = active/on)
 * @return esp_err_t         ESP_OK on success, or driver error code
 */
esp_err_t bsp_board_gpio_config_output(gpio_num_t pin, bool active_low, bool initial_active);

/**
 * @brief Configure a digital input / interrupt GPIO pin.
 *
 * @param[in] pin       Target GPIO number
 * @param[in] pull_up   Enable internal pull-up resistor
 * @param[in] pull_down Enable internal pull-down resistor
 * @param[in] intr_type Initial interrupt trigger mode (or GPIO_INTR_DISABLE)
 * @return esp_err_t  ESP_OK on success, or driver error code
 */
esp_err_t bsp_board_gpio_config_input(gpio_num_t pin, bool pull_up, bool pull_down, gpio_int_type_t intr_type);

/**
 * @brief Set logical output level on a configured GPIO pin with error checking.
 *
 * @param[in] pin   Target GPIO number
 * @param[in] level Logical state (false = inactive, true = active; physical level inverted if active-low)
 * @return esp_err_t ESP_OK on success, or gpio_set_level() error code
 */
esp_err_t bsp_board_gpio_set(gpio_num_t pin, bool level);

/**
 * @brief Enable or release pad hold across all BSP-configured digital output pins.
 *
 * Retains driven output states while ESP32-C6 digital domains power down in light sleep.
 *
 * @param[in] hold true to latch current output levels before sleep, false to release on wake
 */
void bsp_board_gpio_sleep_hold_all(bool hold);

/**
 * @brief Scrub sensitive memory buffers so the compiler cannot elide zeroing.
 *
 * @param[in,out] ptr Buffer pointer (no-op if NULL)
 * @param[in]     len Byte length to clear
 */
void bsp_board_secure_zero(void *ptr, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* BSP_BOARD_H */
