/**
 * @file app_lock_mgr.c
 * @brief Central Smart Lock business state machine and coordination service.
 */

#include "app_lock_mgr.h"
#include "app_credentials.h"
#include "app_ui.h"
#include "drv_battery.h"
#include "drv_buzzer.h"
#include "drv_lock.h"
#include "drv_oled.h"
#include "drv_si14tp.h"
#include "drv_si523.h"
#include "drv_zw111.h"
#include "lock_config.h"
#include "svc_power.h"
#include <esp_check.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <inttypes.h>
#include <string.h>

static const char *TAG = "app_lock_mgr";

#define LOCK_MGR_ZW_SLEEP_WAIT_STEP_MS 50U
#define LOCK_MGR_ZW_SLEEP_WAIT_STEPS   20U

static SemaphoreHandle_t s_mgr_mutex = NULL;
static esp_timer_handle_t s_card_enroll_timer = NULL;

static char s_pin_buf[LOCK_PASSCODE_BUF_LEN] = {0};
static uint8_t s_pin_len = 0;
static int64_t s_pin_last_ms = 0;
static bool s_card_enroll_active = false;
static uint8_t s_auth_fail_count = 0;
static int64_t s_lockout_until_us = 0;

static app_lock_net_cb_t s_net_cb = NULL;
static void *s_net_ctx = NULL;

static void mgr_lock(void)
{
    if (s_mgr_mutex != NULL)
    {
        xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    }
}

static void mgr_unlock(void)
{
    if (s_mgr_mutex != NULL)
    {
        xSemaphoreGive(s_mgr_mutex);
    }
}

static void emit_net_op(const char *msg, bool ok)
{
    if (s_net_cb != NULL && msg != NULL)
    {
        app_lock_net_evt_t evt = {
            .type = APP_LOCK_NET_EVT_OP_RESULT,
            .message = msg,
            .success = ok,
        };
        s_net_cb(&evt, s_net_ctx);
    }
}

static void emit_net_sync(app_lock_net_evt_type_t type)
{
    if (s_net_cb != NULL)
    {
        app_lock_net_evt_t evt = {.type = type};
        s_net_cb(&evt, s_net_ctx);
    }
}

static const char *auth_src_name(app_ui_auth_src_t src)
{
    switch (src)
    {
    case APP_UI_AUTH_FINGERPRINT: return "Fingerprint";
    case APP_UI_AUTH_CARD:        return "RFID Card";
    case APP_UI_AUTH_PASSWORD:    return "Passcode";
    case APP_UI_AUTH_APP:         return "Remote Portal";
    default:                      return "Unknown";
    }
}

static uint32_t get_lockout_remain_sec_locked(void)
{
    int64_t now_us = esp_timer_get_time();
    if (s_lockout_until_us <= now_us)
    {
        s_lockout_until_us = 0;
        return 0U;
    }
    int64_t rem_us = s_lockout_until_us - now_us;
    return (uint32_t)((rem_us + 999999LL) / 1000000LL);
}

static void stop_card_enroll_timer(void)
{
    if (s_card_enroll_timer != NULL)
    {
        esp_err_t err = esp_timer_stop(s_card_enroll_timer);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGW(TAG, "Stop card enroll timer failed (%s)", esp_err_to_name(err));
        }
    }
}

static void card_enroll_timeout_cb(void *arg)
{
    (void)arg;
    bool expired = false;
    mgr_lock();
    if (s_card_enroll_active)
    {
        s_card_enroll_active = false;
        expired = true;
    }
    mgr_unlock();

    if (expired)
    {
        ESP_LOGW(TAG, "RFID card enrollment timed out (%us)",
                 (unsigned)(LOCK_CARD_ENROLL_TIMEOUT_MS / 1000U));
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_CANCELED, 0, 1, -1);
        emit_net_op("card_timeout", false);
    }
}

static esp_err_t execute_unlock_feedback(app_ui_auth_src_t src, bool ok, bool track_fail, int16_t detail_id)
{
    if (ok)
    {
        mgr_lock();
        s_auth_fail_count = 0U;
        s_lockout_until_us = 0;
        mgr_unlock();

        ESP_LOGI(TAG, "%s verified -> unlocking door (%ums)", auth_src_name(src), LOCK_UNLOCK_HOLD_MS);
        esp_err_t lock_err = drv_lock_unlock(LOCK_UNLOCK_HOLD_MS);
        if (lock_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Lock actuator open failed (%s)", esp_err_to_name(lock_err));
            app_ui_show_unlock_result(src, false, -1);
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_AUTH_FAIL);
            return lock_err;
        }
        app_ui_show_unlock_result(src, true, detail_id);
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_UNLOCK_OK);
        return ESP_OK;
    }

    uint32_t lockout_sec = 0U;
    uint8_t fail_cnt = 0U;
    if (track_fail)
    {
        mgr_lock();
        if (s_auth_fail_count < UINT8_MAX)
        {
            s_auth_fail_count++;
        }
        fail_cnt = s_auth_fail_count;
        if (s_auth_fail_count >= LOCK_AUTH_MAX_FAILS)
        {
            s_auth_fail_count = 0U;
            s_lockout_until_us = esp_timer_get_time() + ((int64_t)LOCK_AUTH_LOCKOUT_SEC * 1000000LL);
            lockout_sec = LOCK_AUTH_LOCKOUT_SEC;
        }
        mgr_unlock();
    }

    (void)drv_buzzer_play(DRV_BUZZER_PATTERN_AUTH_FAIL);
    if (lockout_sec > 0U)
    {
        ESP_LOGW(TAG, "%s verification failed (%u/%u) -> auth lockout %lus",
                 auth_src_name(src), fail_cnt, (unsigned)LOCK_AUTH_MAX_FAILS, (unsigned long)lockout_sec);
        app_ui_show_auth_locked(lockout_sec);
        emit_net_op("auth_locked", false);
    }
    else
    {
        ESP_LOGW(TAG, "%s verification failed", auth_src_name(src));
        app_ui_show_unlock_result(src, false, detail_id);
    }
    return ESP_OK;
}

static void reset_pin_buffer(void)
{
    mgr_lock();
    s_pin_len = 0U;
    s_pin_last_ms = 0;
    memset(s_pin_buf, 0, sizeof(s_pin_buf));
    mgr_unlock();
}

/* -------------------- Hardware Driver Event Callbacks -------------------- */

static void on_battery_update(int voltage_mv, drv_battery_level_t level, bool low_triggered, void *ctx)
{
    (void)ctx;
    app_ui_update_battery(voltage_mv, (uint8_t)level);

    if (s_net_cb != NULL)
    {
        app_lock_net_evt_t evt = {
            .type = APP_LOCK_NET_EVT_BATTERY,
            .battery_mv = voltage_mv,
            .battery_level = (uint8_t)level,
        };
        s_net_cb(&evt, s_net_ctx);
    }

    if (low_triggered)
    {
        ESP_LOGW(TAG, "Low battery threshold crossed (%d mV)", voltage_mv);
        app_ui_show_low_battery_warning();
    }
}

static void on_keypad_key(char key, void *ctx)
{
    (void)ctx;
    svc_power_touch_activity();
    ESP_LOGI(TAG, "Keypad input '%c'", key);

    if (key == '*')
    {
        reset_pin_buffer();
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_KEY_CLEAR);
        app_ui_show_pin_cleared();
        return;
    }

    uint32_t remain_sec = app_lock_mgr_get_lockout_remain_sec();
    if (remain_sec > 0U)
    {
        reset_pin_buffer();
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_auth_locked(remain_sec);
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000LL;

    if (key >= '0' && key <= '9')
    {
        bool appended = false;
        uint8_t cur_len = 0U;

        mgr_lock();
        if (s_pin_len > 0U && (now_ms - s_pin_last_ms) >= (int64_t)LOCK_PIN_INPUT_TIMEOUT_MS)
        {
            s_pin_len = 0U;
            memset(s_pin_buf, 0, sizeof(s_pin_buf));
        }
        if (s_pin_len < LOCK_PASSCODE_LEN)
        {
            s_pin_buf[s_pin_len++] = key;
            s_pin_buf[s_pin_len] = '\0';
            s_pin_last_ms = now_ms;
            appended = true;
        }
        cur_len = s_pin_len;
        mgr_unlock();

        (void)drv_buzzer_play(appended ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_pin_input(cur_len);
    }
    else if (key == '#')
    {
        char submitted[LOCK_PASSCODE_BUF_LEN] = {0};
        uint8_t prev_len = 0U;

        mgr_lock();
        if (s_pin_len > 0U && (now_ms - s_pin_last_ms) >= (int64_t)LOCK_PIN_INPUT_TIMEOUT_MS)
        {
            s_pin_len = 0U;
            memset(s_pin_buf, 0, sizeof(s_pin_buf));
        }
        prev_len = s_pin_len;
        if (s_pin_len == LOCK_PASSCODE_LEN)
        {
            memcpy(submitted, s_pin_buf, sizeof(submitted));
        }
        s_pin_len = 0U;
        s_pin_last_ms = 0;
        memset(s_pin_buf, 0, sizeof(s_pin_buf));
        mgr_unlock();

        if (prev_len == LOCK_PASSCODE_LEN)
        {
            bool matched = app_cred_verify_passcode(submitted);
            (void)execute_unlock_feedback(APP_UI_AUTH_PASSWORD, matched, true, -1);
        }
        else
        {
            ESP_LOGW(TAG, "Submitted incomplete passcode (%u digits)", prev_len);
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_pin_too_short(prev_len);
        }
    }
}

static void on_card_scanned(const uint8_t *uid, uint8_t uid_len, void *ctx)
{
    (void)ctx;
    svc_power_touch_activity();

    if (!app_cred_is_valid_card_uid(uid, uid_len))
    {
        ESP_LOGW(TAG, "Ignoring invalid RFID UID (len=%u)", uid_len);
        return;
    }

    char hex_buf[LOCK_CARD_HEX_BUF_LEN] = {0};
    app_card_record_t tmp = {.uid_len = uid_len};
    memcpy(tmp.uid, uid, uid_len);
    (void)app_cred_format_card_hex(&tmp, hex_buf, sizeof(hex_buf));
    ESP_LOGI(TAG, "Card UID scanned (%uB): %s", uid_len, hex_buf);

    mgr_lock();
    bool enrolling = s_card_enroll_active;
    if (enrolling)
    {
        s_card_enroll_active = false;
    }
    mgr_unlock();

    if (enrolling)
    {
        stop_card_enroll_timer();
        app_cred_add_res_t res = app_cred_add_card(uid, uid_len);
        switch (res)
        {
        case APP_CRED_ADD_OK:
            ESP_LOGI(TAG, "Added RFID card %s", hex_buf);
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_KEY_CLEAR);
            app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_SUCCESS, 1, 1, -1);
            emit_net_op("card_added", true);
            emit_net_sync(APP_LOCK_NET_EVT_CARD_LIST);
            break;
        case APP_CRED_ADD_EXISTS:
            ESP_LOGW(TAG, "Card %s already enrolled", hex_buf);
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_EXISTS, 0, 1, -1);
            emit_net_op("card_added", false);
            break;
        case APP_CRED_ADD_FULL:
            ESP_LOGW(TAG, "Card storage full");
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_FULL, 0, 1, -1);
            emit_net_op("card_limit", false);
            break;
        default:
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_FAIL, 0, 1, -1);
            emit_net_op("card_added", false);
            break;
        }
        return;
    }

    uint32_t remain_sec = app_lock_mgr_get_lockout_remain_sec();
    if (remain_sec > 0U)
    {
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_auth_locked(remain_sec);
        return;
    }

    bool recognized = app_cred_verify_card(uid, uid_len);
    (void)execute_unlock_feedback(APP_UI_AUTH_CARD, recognized, true, -1);
}

static void on_zw111_event(const drv_zw111_event_t *evt, void *ctx)
{
    (void)ctx;
    if (evt == NULL)
    {
        return;
    }

    switch (evt->type)
    {
    case DRV_ZW111_EVT_TOUCH_WAKEUP:
    {
        svc_power_touch_activity();
        uint32_t remain_sec = app_lock_mgr_get_lockout_remain_sec();
        if (remain_sec > 0U)
        {
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_auth_locked(remain_sec);
        }
        else
        {
            app_ui_show_fp_verifying();
        }
        break;
    }

    case DRV_ZW111_EVT_INDEX_SYNCED:
        ESP_LOGI(TAG, "Fingerprint sensor index synced (%u templates)", evt->index.count);
        emit_net_sync(APP_LOCK_NET_EVT_FINGER_LIST);
        break;

    case DRV_ZW111_EVT_VERIFY_RESULT:
    {
        svc_power_touch_activity();
        uint32_t remain_sec = app_lock_mgr_get_lockout_remain_sec();
        if (remain_sec > 0U)
        {
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_auth_locked(remain_sec);
            break;
        }
        bool has_templates = (drv_zw111_get_finger_count() > 0U);
        (void)execute_unlock_feedback(APP_UI_AUTH_FINGERPRINT, evt->verify.matched,
                                      has_templates, evt->verify.finger_id);
        break;
    }

    case DRV_ZW111_EVT_VERIFY_TIMEOUT:
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_fp_timeout();
        break;

    case DRV_ZW111_EVT_ENROLL_WAIT:
        svc_power_touch_activity();
        app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_WAIT,
                                 evt->enroll.step, evt->enroll.total_steps, evt->enroll.finger_id);
        break;

    case DRV_ZW111_EVT_ENROLL_STEP:
        svc_power_touch_activity();
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_KEY_TAP);
        app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_STEP,
                                 evt->enroll.step, evt->enroll.total_steps, evt->enroll.finger_id);
        break;

    case DRV_ZW111_EVT_ENROLL_DONE:
        svc_power_touch_activity();
        switch (evt->enroll.status)
        {
        case DRV_ZW111_ENROLL_OK:
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_KEY_CLEAR);
            app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_SUCCESS,
                                     evt->enroll.total_steps, evt->enroll.total_steps, evt->enroll.finger_id);
            emit_net_op("fingerprint_added", true);
            emit_net_sync(APP_LOCK_NET_EVT_FINGER_LIST);
            break;
        case DRV_ZW111_ENROLL_EXISTS:
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_EXISTS,
                                     0, evt->enroll.total_steps, -1);
            emit_net_op("fingerprint_exists", false);
            break;
        case DRV_ZW111_ENROLL_FULL:
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_FULL,
                                     0, evt->enroll.total_steps, -1);
            emit_net_op("fingerprint_limit", false);
            break;
        case DRV_ZW111_ENROLL_CANCELED:
            app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_CANCELED,
                                     0, evt->enroll.total_steps, -1);
            break;
        default:
            (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
            app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_FAIL,
                                     0, evt->enroll.total_steps, -1);
            emit_net_op("fingerprint_added", false);
            break;
        }
        break;

    case DRV_ZW111_EVT_DELETE_DONE:
        (void)drv_buzzer_play(evt->manage.success ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_manage_result(APP_UI_MANAGE_DEL_FINGER, evt->manage.success, evt->manage.finger_id);
        emit_net_op("fingerprint_deleted", evt->manage.success);
        if (evt->manage.success)
        {
            emit_net_sync(APP_LOCK_NET_EVT_FINGER_LIST);
        }
        break;

    case DRV_ZW111_EVT_CLEAR_DONE:
        (void)drv_buzzer_play(evt->manage.success ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_manage_result(APP_UI_MANAGE_CLEAR_FINGER, evt->manage.success, -1);
        emit_net_op("fingerprint_cleared", evt->manage.success);
        if (evt->manage.success)
        {
            emit_net_sync(APP_LOCK_NET_EVT_FINGER_LIST);
        }
        break;
    }
}

/* -------------------- Light Sleep Participant Hooks -------------------- */

static bool pwr_lock_mgr_busy(void *ctx)
{
    (void)ctx;
    mgr_lock();
    bool enrolling = s_card_enroll_active;
    mgr_unlock();
    return enrolling || drv_lock_is_unlocked();
}

static esp_err_t pwr_ui_pre_sleep(void *ctx)
{
    (void)ctx;
    reset_pin_buffer();
    app_ui_enter_sleep();
    return ESP_OK;
}

static void pwr_ui_post_wake(bool triggered, void *ctx)
{
    (void)triggered;
    (void)ctx;
    app_ui_wake_up();
}

static void pwr_si14tp_post_wake(bool triggered, void *ctx)
{
    (void)ctx;
    if (triggered)
    {
        ESP_LOGI(TAG, "Sleep wakeup source: SI14TP");
        drv_si14tp_notify_wakeup();
    }
}

static bool pwr_si523_busy(void *ctx)
{
    (void)ctx;
    return drv_si523_is_busy();
}

static void pwr_si523_post_wake(bool triggered, void *ctx)
{
    (void)ctx;
    if (triggered)
    {
        ESP_LOGI(TAG, "Sleep wakeup source: SI523");
        drv_si523_notify_wakeup();
    }
}

static bool pwr_zw111_busy(void *ctx)
{
    (void)ctx;
    return drv_zw111_is_active();
}

static esp_err_t pwr_zw111_pre_sleep(void *ctx)
{
    (void)ctx;
    if (drv_zw111_is_active())
    {
        drv_zw111_force_shutdown_for_sleep();
        for (uint8_t i = 0; i < LOCK_MGR_ZW_SLEEP_WAIT_STEPS && drv_zw111_is_active(); i++)
        {
            vTaskDelay(pdMS_TO_TICKS(LOCK_MGR_ZW_SLEEP_WAIT_STEP_MS));
        }
    }
    return ESP_OK;
}

static void pwr_zw111_post_wake(bool triggered, void *ctx)
{
    (void)ctx;
    if (triggered)
    {
        ESP_LOGI(TAG, "Sleep wakeup source: ZW111");
        drv_zw111_notify_wakeup();
    }
}

/* -------------------- Public Coordinator API -------------------- */

esp_err_t app_lock_mgr_init(void)
{
    if (s_mgr_mutex == NULL)
    {
        s_mgr_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_mgr_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Mgr mutex alloc failed");
    }

    if (s_card_enroll_timer == NULL)
    {
        const esp_timer_create_args_t timer_args = {
            .callback = card_enroll_timeout_cb,
            .name = "card_enroll_tmr",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &s_card_enroll_timer),
                            TAG, "Card enroll timer create failed");
    }

    ESP_RETURN_ON_ERROR(app_cred_init(), TAG, "Credential repository init failed");

    esp_err_t oled_err = drv_oled_init();
    if (oled_err != ESP_OK)
    {
        ESP_LOGE(TAG, "drv_oled init failed (%s)", esp_err_to_name(oled_err));
    }

    esp_err_t ui_err = app_ui_init();
    if (ui_err != ESP_OK)
    {
        ESP_LOGE(TAG, "app_ui init failed (%s)", esp_err_to_name(ui_err));
    }

    esp_err_t bat_err = drv_battery_init(on_battery_update, NULL);
    if (bat_err != ESP_OK)
    {
        ESP_LOGE(TAG, "drv_battery init failed (%s)", esp_err_to_name(bat_err));
    }

    ESP_RETURN_ON_ERROR(drv_lock_init(), TAG, "drv_lock init failed");
    ESP_RETURN_ON_ERROR(drv_buzzer_init(), TAG, "drv_buzzer init failed");

    esp_err_t zw_err = drv_zw111_init(on_zw111_event, NULL);
    if (zw_err != ESP_OK)
    {
        ESP_LOGE(TAG, "drv_zw111 init failed (%s)", esp_err_to_name(zw_err));
    }

    esp_err_t tp_err = drv_si14tp_init(on_keypad_key, NULL);
    if (tp_err != ESP_OK)
    {
        ESP_LOGE(TAG, "drv_si14tp init failed (%s)", esp_err_to_name(tp_err));
    }

    esp_err_t rf_err = drv_si523_init(on_card_scanned, NULL);
    if (rf_err != ESP_OK)
    {
        ESP_LOGE(TAG, "drv_si523 init failed (%s)", esp_err_to_name(rf_err));
    }

    /* Register power participants in wake-up restore order (UI wakes first, then active sensors) */
    if (ui_err == ESP_OK)
    {
        const svc_power_participant_t ui_pwr = {
            .name = "app_ui",
            .wakeup_gpio = GPIO_NUM_NC,
            .on_pre_sleep = pwr_ui_pre_sleep,
            .on_post_wake = pwr_ui_post_wake,
        };
        (void)svc_power_register(&ui_pwr);
    }

    const svc_power_participant_t mgr_pwr = {
        .name = "lock_mgr",
        .wakeup_gpio = GPIO_NUM_NC,
        .is_busy = pwr_lock_mgr_busy,
    };
    (void)svc_power_register(&mgr_pwr);

    if (tp_err == ESP_OK)
    {
        const svc_power_participant_t tp_pwr = {
            .name = "drv_si14tp",
            .wakeup_gpio = LOCK_SI14TP_INT_PIN,
            .wakeup_level = GPIO_INTR_LOW_LEVEL,
            .active_edge = GPIO_INTR_NEGEDGE,
            .on_post_wake = pwr_si14tp_post_wake,
        };
        (void)svc_power_register(&tp_pwr);
    }

    if (rf_err == ESP_OK)
    {
        const svc_power_participant_t rf_pwr = {
            .name = "drv_si523",
            .wakeup_gpio = LOCK_SI523_INT_PIN,
            .wakeup_level = GPIO_INTR_LOW_LEVEL,
            .active_edge = GPIO_INTR_NEGEDGE,
            .is_busy = pwr_si523_busy,
            .on_post_wake = pwr_si523_post_wake,
        };
        (void)svc_power_register(&rf_pwr);
    }

    if (zw_err == ESP_OK)
    {
        const svc_power_participant_t zw_pwr = {
            .name = "drv_zw111",
            .wakeup_gpio = LOCK_ZW111_INT_PIN,
            .wakeup_level = GPIO_INTR_HIGH_LEVEL,
            .active_edge = GPIO_INTR_POSEDGE,
            .is_busy = pwr_zw111_busy,
            .on_pre_sleep = pwr_zw111_pre_sleep,
            .on_post_wake = pwr_zw111_post_wake,
        };
        (void)svc_power_register(&zw_pwr);
    }

    ESP_LOGI(TAG, "Smart lock coordinator initialized");
    return ESP_OK;
}

void app_lock_mgr_register_net_cb(app_lock_net_cb_t cb, void *user_ctx)
{
    s_net_cb = cb;
    s_net_ctx = user_ctx;
}

esp_err_t app_lock_mgr_remote_unlock(void)
{
    svc_power_touch_activity();
    esp_err_t err = execute_unlock_feedback(APP_UI_AUTH_APP, true, false, -1);
    emit_net_op("remote_unlock", (err == ESP_OK));
    return err;
}

esp_err_t app_lock_mgr_start_add_card(void)
{
    svc_power_touch_activity();
    if (app_cred_get_card_count() >= LOCK_MAX_CARDS)
    {
        mgr_lock();
        s_card_enroll_active = false;
        mgr_unlock();
        stop_card_enroll_timer();
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_FULL, 0, 1, -1);
        emit_net_op("card_limit", false);
        return ESP_ERR_NO_MEM;
    }

    stop_card_enroll_timer();
    mgr_lock();
    s_card_enroll_active = true;
    mgr_unlock();
    if (s_card_enroll_timer != NULL)
    {
        (void)esp_timer_start_once(s_card_enroll_timer, (uint64_t)LOCK_CARD_ENROLL_TIMEOUT_MS * 1000ULL);
    }
    app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_WAIT, 0, 1, -1);
    return ESP_OK;
}

void app_lock_mgr_cancel_add_card(void)
{
    mgr_lock();
    bool prev = s_card_enroll_active;
    s_card_enroll_active = false;
    mgr_unlock();
    stop_card_enroll_timer();
    if (prev)
    {
        app_ui_show_enroll_state(APP_UI_ENROLL_CARD, APP_UI_ENROLL_CANCELED, 0, 1, -1);
    }
}

esp_err_t app_lock_mgr_delete_card(const uint8_t *uid, uint8_t uid_len)
{
    esp_err_t err = ESP_OK;
    bool deleted = app_cred_delete_card(uid, uid_len, &err);
    (void)drv_buzzer_play(deleted ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
    app_ui_show_manage_result(APP_UI_MANAGE_DEL_CARD, deleted, -1);
    emit_net_op("card_deleted", deleted);
    if (deleted)
    {
        emit_net_sync(APP_LOCK_NET_EVT_CARD_LIST);
        return ESP_OK;
    }
    return (err == ESP_OK) ? ESP_FAIL : err;
}

esp_err_t app_lock_mgr_delete_card_legacy(uint64_t legacy_id)
{
    esp_err_t err = ESP_OK;
    bool deleted = app_cred_delete_card_legacy_u64(legacy_id, &err);
    (void)drv_buzzer_play(deleted ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
    app_ui_show_manage_result(APP_UI_MANAGE_DEL_CARD, deleted, -1);
    emit_net_op("card_deleted", deleted);
    if (deleted)
    {
        emit_net_sync(APP_LOCK_NET_EVT_CARD_LIST);
        return ESP_OK;
    }
    return (err == ESP_OK) ? ESP_FAIL : err;
}

esp_err_t app_lock_mgr_clear_cards(void)
{
    esp_err_t err = app_cred_clear_cards();
    bool ok = (err == ESP_OK);
    (void)drv_buzzer_play(ok ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
    app_ui_show_manage_result(APP_UI_MANAGE_CLEAR_CARD, ok, -1);
    emit_net_op("card_cleared", ok);
    emit_net_sync(APP_LOCK_NET_EVT_CARD_LIST);
    return err;
}

esp_err_t app_lock_mgr_start_enroll_finger(void)
{
    svc_power_touch_activity();
    esp_err_t err = drv_zw111_request_enroll();
    if (err == ESP_ERR_NO_MEM)
    {
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_FULL, 0, DRV_ZW111_ENROLL_STEPS, -1);
        emit_net_op("fingerprint_limit", false);
    }
    else if (err != ESP_OK)
    {
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_enroll_state(APP_UI_ENROLL_FINGER, APP_UI_ENROLL_FAIL, 0, DRV_ZW111_ENROLL_STEPS, -1);
        emit_net_op("fingerprint_added", false);
    }
    return err;
}

esp_err_t app_lock_mgr_cancel_enroll_finger(void)
{
    return drv_zw111_request_cancel_enroll();
}

esp_err_t app_lock_mgr_delete_finger(uint8_t finger_id)
{
    esp_err_t err = drv_zw111_request_delete(finger_id);
    if (err != ESP_OK)
    {
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_manage_result(APP_UI_MANAGE_DEL_FINGER, false, (int16_t)finger_id);
        emit_net_op("fingerprint_deleted", false);
    }
    return err;
}

esp_err_t app_lock_mgr_clear_fingers(void)
{
    esp_err_t err = drv_zw111_request_clear_all();
    if (err != ESP_OK)
    {
        (void)drv_buzzer_play(DRV_BUZZER_PATTERN_ERROR_SHORT);
        app_ui_show_manage_result(APP_UI_MANAGE_CLEAR_FINGER, false, -1);
        emit_net_op("fingerprint_cleared", false);
    }
    return err;
}

size_t app_lock_mgr_get_finger_ids_snapshot(uint8_t *out_ids, size_t max_count)
{
    return drv_zw111_get_finger_ids_snapshot(out_ids, max_count);
}

void app_lock_mgr_notify_settings_saved(bool success)
{
    (void)drv_buzzer_play(success ? DRV_BUZZER_PATTERN_KEY_TAP : DRV_BUZZER_PATTERN_ERROR_SHORT);
    app_ui_show_manage_result(APP_UI_MANAGE_SAVE_SETTINGS, success, -1);
}

uint32_t app_lock_mgr_get_lockout_remain_sec(void)
{
    mgr_lock();
    uint32_t rem = get_lockout_remain_sec_locked();
    mgr_unlock();
    return rem;
}

void app_lock_mgr_on_wifi_ready(void)
{
    esp_err_t err = drv_si523_recalibrate();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGW(TAG, "Deferred RF recalibration trigger failed (%s)", esp_err_to_name(err));
    }
}
