/**
 * @file app_ui.h
 * @brief Animated smart-lock OLED scene engine and status bar manager.
 */

#ifndef APP_UI_H
#define APP_UI_H

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    APP_UI_AUTH_FINGERPRINT = 0,
    APP_UI_AUTH_CARD,
    APP_UI_AUTH_PASSWORD,
    APP_UI_AUTH_APP,
} app_ui_auth_src_t;

typedef enum
{
    APP_UI_ENROLL_FINGER = 0,
    APP_UI_ENROLL_CARD,
} app_ui_enroll_kind_t;

typedef enum
{
    APP_UI_ENROLL_WAIT = 0,
    APP_UI_ENROLL_STEP,
    APP_UI_ENROLL_SUCCESS,
    APP_UI_ENROLL_FAIL,
    APP_UI_ENROLL_FULL,
    APP_UI_ENROLL_EXISTS,
    APP_UI_ENROLL_CANCELED,
} app_ui_enroll_stage_t;

typedef enum
{
    APP_UI_MANAGE_DEL_FINGER = 0,
    APP_UI_MANAGE_CLEAR_FINGER,
    APP_UI_MANAGE_DEL_CARD,
    APP_UI_MANAGE_CLEAR_CARD,
    APP_UI_MANAGE_SAVE_SETTINGS,
} app_ui_manage_op_t;

/**
 * @brief Initialize UI synchronization primitives and launch animation render task.
 *
 * @return esp_err_t ESP_OK on success, ESP_ERR_NO_MEM on allocation/task failure
 */
esp_err_t app_ui_init(void);

/**
 * @brief Stop UI task and free queue/mutex/semaphore handles.
 */
esp_err_t app_ui_deinit(void);

/* Persistent top status bar updaters (thread-safe, non-blocking) */
void app_ui_update_battery(int voltage_mv, uint8_t level);
void app_ui_update_wifi(uint8_t sta_count, uint8_t ws_clients);

/* Screen transitions & interactive notifications (thread-safe, non-blocking) */
void app_ui_show_idle(void);
void app_ui_show_pin_input(uint8_t entered_len);
void app_ui_show_pin_cleared(void);
void app_ui_show_pin_too_short(uint8_t entered_len);
void app_ui_show_fp_verifying(void);
void app_ui_show_fp_timeout(void);
void app_ui_show_unlock_result(app_ui_auth_src_t src, bool success, int16_t detail_id);
void app_ui_show_auth_locked(uint32_t remain_sec);
void app_ui_show_enroll_state(app_ui_enroll_kind_t kind, app_ui_enroll_stage_t stage,
                              uint8_t step, uint8_t total_steps, int16_t detail_id);
void app_ui_show_manage_result(app_ui_manage_op_t op, bool success, int16_t detail_id);
void app_ui_show_low_battery_warning(void);

/**
 * @brief Show sleep prompt, smoothly dim/power off OLED panel, and pause UI rendering.
 */
void app_ui_enter_sleep(void);

/**
 * @brief Restore idle screen and smoothly fade OLED backlight back up.
 */
void app_ui_wake_up(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_UI_H */
