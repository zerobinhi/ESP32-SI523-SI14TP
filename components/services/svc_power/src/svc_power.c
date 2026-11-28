/**
 * @file svc_power.c
 * @brief Activity tracking and ESP32 Light Sleep coordinator implementation.
 */

#include "svc_power.h"
#include "bsp_board.h"
#include "lock_config.h"
#include <esp_check.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <inttypes.h>
#include <string.h>

static const char *TAG = "svc_power";

#define SVC_POWER_POLL_PERIOD_MS       500U
#define SVC_POWER_PRE_SLEEP_SETTLE_MS  50U
#define SVC_POWER_MANUAL_BUSY_STEP_MS  100U
#define SVC_POWER_MANUAL_BUSY_STEPS    20U

static SemaphoreHandle_t s_pwr_mutex = NULL;
static SemaphoreHandle_t s_critical_op_mutex = NULL;
static TaskHandle_t s_pwr_task = NULL;
static portMUX_TYPE s_activity_lock = portMUX_INITIALIZER_UNLOCKED;

static int64_t s_last_activity_us = 0;
static uint32_t s_idle_timeout_sec = LOCK_IDLE_SLEEP_SEC;
static volatile bool s_manual_sleep_req = false;
static volatile bool s_manual_sleep_active = false;

static svc_power_participant_t s_participants[LOCK_PWR_MAX_PARTICIPANTS];
static size_t s_participant_count = 0;

void svc_power_touch_activity(void)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_activity_lock);
    s_last_activity_us = now;
    portEXIT_CRITICAL(&s_activity_lock);
}

int64_t svc_power_get_last_activity_us(void)
{
    int64_t ts = 0;
    portENTER_CRITICAL(&s_activity_lock);
    ts = s_last_activity_us;
    portEXIT_CRITICAL(&s_activity_lock);
    return ts;
}

esp_err_t svc_power_request_sleep_now(void)
{
    TaskHandle_t task = s_pwr_task;
    ESP_RETURN_ON_FALSE(task != NULL, ESP_ERR_INVALID_STATE, TAG, "svc_power task not running");

    portENTER_CRITICAL(&s_activity_lock);
    s_manual_sleep_req = true;
    portEXIT_CRITICAL(&s_activity_lock);

    xTaskNotifyGive(task);
    return ESP_OK;
}

bool svc_power_is_manual_sleep(void)
{
    return s_manual_sleep_active;
}

esp_err_t svc_power_critical_op_enter(void)
{
    ESP_RETURN_ON_FALSE(s_critical_op_mutex != NULL, ESP_ERR_INVALID_STATE,
                        TAG, "svc_power not initialized");
    xSemaphoreTake(s_critical_op_mutex, portMAX_DELAY);
    return ESP_OK;
}

void svc_power_critical_op_exit(void)
{
    if (s_critical_op_mutex != NULL)
    {
        xSemaphoreGive(s_critical_op_mutex);
    }
}

static size_t snapshot_participants(svc_power_participant_t *out_list, size_t max_items)
{
    if (s_pwr_mutex == NULL)
    {
        return 0;
    }
    xSemaphoreTake(s_pwr_mutex, portMAX_DELAY);
    size_t cnt = (s_participant_count < max_items) ? s_participant_count : max_items;
    if (cnt > 0U)
    {
        memcpy(out_list, s_participants, cnt * sizeof(svc_power_participant_t));
    }
    xSemaphoreGive(s_pwr_mutex);
    return cnt;
}

static bool any_participant_busy(const svc_power_participant_t *list, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        if (list[i].is_busy != NULL && list[i].is_busy(list[i].ctx))
        {
            return true;
        }
    }
    return false;
}

static void notify_post_wake(const svc_power_participant_t *list, size_t count, const bool *pin_active)
{
    for (size_t i = 0; i < count; i++)
    {
        if (list[i].on_post_wake != NULL)
        {
            bool triggered = (pin_active != NULL) ? pin_active[i] : false;
            list[i].on_post_wake(triggered, list[i].ctx);
        }
    }
}

static void restore_wakeup_pins(const svc_power_participant_t *list, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        if (list[i].wakeup_gpio == GPIO_NUM_NC)
        {
            continue;
        }
        esp_err_t err = gpio_wakeup_disable(list[i].wakeup_gpio);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "gpio_wakeup_disable(%d) failed: %s",
                     (int)list[i].wakeup_gpio, esp_err_to_name(err));
        }
        err = gpio_set_intr_type(list[i].wakeup_gpio, list[i].active_edge);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "gpio_set_intr_type(%d) failed: %s",
                     (int)list[i].wakeup_gpio, esp_err_to_name(err));
        }
        if (list[i].active_edge != GPIO_INTR_DISABLE)
        {
            err = gpio_intr_enable(list[i].wakeup_gpio);
            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "gpio_intr_enable(%d) failed: %s",
                         (int)list[i].wakeup_gpio, esp_err_to_name(err));
            }
        }
    }
}

static void power_task(void *arg)
{
    (void)arg;
    svc_power_participant_t snapshot[LOCK_PWR_MAX_PARTICIPANTS];

    while (1)
    {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SVC_POWER_POLL_PERIOD_MS));

        bool manual_sleep = false;
        portENTER_CRITICAL(&s_activity_lock);
        if (s_manual_sleep_req)
        {
            s_manual_sleep_req = false;
            manual_sleep = true;
        }
        portEXIT_CRITICAL(&s_activity_lock);

        size_t count = snapshot_participants(snapshot, LOCK_PWR_MAX_PARTICIPANTS);
        s_manual_sleep_active = manual_sleep;

        if (manual_sleep)
        {
            for (uint8_t wait_i = 0;
                 wait_i < SVC_POWER_MANUAL_BUSY_STEPS && any_participant_busy(snapshot, count);
                 wait_i++)
            {
                vTaskDelay(pdMS_TO_TICKS(SVC_POWER_MANUAL_BUSY_STEP_MS));
            }
            if (any_participant_busy(snapshot, count))
            {
                ESP_LOGW(TAG, "Manual sleep aborted: subsystem still busy");
                s_manual_sleep_active = false;
                svc_power_touch_activity();
                continue;
            }
            ESP_LOGI(TAG, "Manual sleep requested, preparing light sleep");
        }
        else
        {
            if (any_participant_busy(snapshot, count))
            {
                svc_power_touch_activity();
                continue;
            }

            int64_t now = esp_timer_get_time();
            int64_t last_activity = svc_power_get_last_activity_us();
            if ((now - last_activity) < ((int64_t)s_idle_timeout_sec * 1000000LL))
            {
                continue;
            }

            ESP_LOGI(TAG, "Idle timeout (%lus), preparing light sleep", (unsigned long)s_idle_timeout_sec);
        }

        int64_t sleep_prep_activity_us = svc_power_get_last_activity_us();
        bool pre_sleep_ok = true;
        size_t pre_sleep_ran = 0;
        for (size_t i = 0; i < count; i++)
        {
            if (snapshot[i].on_pre_sleep != NULL)
            {
                esp_err_t err = snapshot[i].on_pre_sleep(snapshot[i].ctx);
                if (err != ESP_OK)
                {
                    ESP_LOGW(TAG, "Participant '%s' aborted sleep (%s)",
                             snapshot[i].name ? snapshot[i].name : "?", esp_err_to_name(err));
                    pre_sleep_ok = false;
                    break;
                }
            }
            pre_sleep_ran = i + 1;
        }

        if (!pre_sleep_ok)
        {
            notify_post_wake(snapshot, pre_sleep_ran, NULL);
            s_manual_sleep_active = false;
            svc_power_touch_activity();
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(SVC_POWER_PRE_SLEEP_SETTLE_MS));

        if (any_participant_busy(snapshot, count) ||
            svc_power_get_last_activity_us() != sleep_prep_activity_us)
        {
            ESP_LOGI(TAG, "Activity detected during pre-sleep window, staying awake");
            notify_post_wake(snapshot, pre_sleep_ran, NULL);
            s_manual_sleep_active = false;
            svc_power_touch_activity();
            continue;
        }

        bool wake_cfg_ok = true;
        bool already_asserted = false;
        size_t wakeup_pin_cnt = 0U;
        for (size_t i = 0; i < count; i++)
        {
            if (snapshot[i].wakeup_gpio == GPIO_NUM_NC)
            {
                continue;
            }
            esp_err_t err = gpio_intr_disable(snapshot[i].wakeup_gpio);
            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "gpio_intr_disable(%d) failed: %s",
                         (int)snapshot[i].wakeup_gpio, esp_err_to_name(err));
            }
            if (!manual_sleep)
            {
                int expected = (snapshot[i].wakeup_level == GPIO_INTR_HIGH_LEVEL) ? 1 : 0;
                if (gpio_get_level(snapshot[i].wakeup_gpio) == expected)
                {
                    already_asserted = true;
                    break;
                }
            }
            err = gpio_wakeup_enable(snapshot[i].wakeup_gpio, snapshot[i].wakeup_level);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "gpio_wakeup_enable(%d) failed: %s",
                         (int)snapshot[i].wakeup_gpio, esp_err_to_name(err));
                wake_cfg_ok = false;
                break;
            }
            wakeup_pin_cnt++;
        }

        if (already_asserted)
        {
            ESP_LOGI(TAG, "Wakeup GPIO already active before sleep, aborting sleep cycle");
            wake_cfg_ok = false;
        }
        else if (wake_cfg_ok && wakeup_pin_cnt == 0U)
        {
            ESP_LOGE(TAG, "No valid wakeup GPIO registered, refusing light sleep");
            wake_cfg_ok = false;
        }

        if (wake_cfg_ok)
        {
            esp_err_t err = esp_sleep_enable_gpio_wakeup();
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "esp_sleep_enable_gpio_wakeup failed: %s", esp_err_to_name(err));
                wake_cfg_ok = false;
            }
        }

        bool pin_active[LOCK_PWR_MAX_PARTICIPANTS] = {false};
        bool critical_op_held = false;
        if (wake_cfg_ok)
        {
            if (svc_power_critical_op_enter() != ESP_OK)
            {
                wake_cfg_ok = false;
            }
            else
            {
                critical_op_held = true;
                if (any_participant_busy(snapshot, count) ||
                    svc_power_get_last_activity_us() != sleep_prep_activity_us)
                {
                    ESP_LOGW(TAG, "Light Sleep commit aborted: busy or new activity");
                    wake_cfg_ok = false;
                    svc_power_critical_op_exit();
                    critical_op_held = false;
                }
            }
        }

        if (wake_cfg_ok)
        {
            bsp_board_gpio_sleep_hold_all(true);
            esp_err_t sleep_err = esp_light_sleep_start();
            uint32_t wakeup_mask = 0;
            if (sleep_err == ESP_OK)
            {
                wakeup_mask = esp_sleep_get_wakeup_causes();
                if ((wakeup_mask & BIT(ESP_SLEEP_WAKEUP_GPIO)) != 0U)
                {
                    bool any_active = false;
                    /* Sample wakeup pins BEFORE UART logging or releasing holds to catch 8ms IRQ pulses */
                    for (size_t i = 0; i < count; i++)
                    {
                        if (snapshot[i].wakeup_gpio != GPIO_NUM_NC)
                        {
                            int expected = (snapshot[i].wakeup_level == GPIO_INTR_HIGH_LEVEL) ? 1 : 0;
                            pin_active[i] = (gpio_get_level(snapshot[i].wakeup_gpio) == expected);
                            if (pin_active[i])
                            {
                                any_active = true;
                            }
                        }
                    }
                    /* If an 8ms pulse IRQ already returned high during crystal/flash wake, trigger pulse participants */
                    if (!any_active)
                    {
                        for (size_t i = 0; i < count; i++)
                        {
                            if (snapshot[i].pulse_wakeup && snapshot[i].wakeup_gpio != GPIO_NUM_NC)
                            {
                                pin_active[i] = true;
                            }
                        }
                    }
                }
            }
            bsp_board_gpio_sleep_hold_all(false);
            svc_power_touch_activity();

            if (sleep_err == ESP_OK)
            {
                ESP_LOGI(TAG, "Woke up from light sleep (cause=0x%08" PRIX32 ")", wakeup_mask);
                if ((wakeup_mask & BIT(ESP_SLEEP_WAKEUP_GPIO)) == 0U)
                {
                    ESP_LOGW(TAG, "Non-GPIO wakeup cause mask=0x%08" PRIX32, wakeup_mask);
                }
            }
            else
            {
                ESP_LOGW(TAG, "esp_light_sleep_start aborted: %s", esp_err_to_name(sleep_err));
            }
        }
        else
        {
            svc_power_touch_activity();
        }

        if (critical_op_held)
        {
            svc_power_critical_op_exit();
        }
        s_manual_sleep_active = false;
        restore_wakeup_pins(snapshot, count);
        notify_post_wake(snapshot, count, pin_active);
    }
}

esp_err_t svc_power_init(uint32_t idle_timeout_sec)
{
    ESP_RETURN_ON_FALSE(idle_timeout_sec > 0, ESP_ERR_INVALID_ARG, TAG, "idle_timeout_sec must be > 0");

    if (s_pwr_mutex == NULL)
    {
        s_pwr_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_pwr_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Failed to create power mutex");
    }
    if (s_critical_op_mutex == NULL)
    {
        s_critical_op_mutex = xSemaphoreCreateMutex();
        if (s_critical_op_mutex == NULL)
        {
            ESP_LOGE(TAG, "Failed to create critical-op mutex");
            vSemaphoreDelete(s_pwr_mutex);
            s_pwr_mutex = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    s_idle_timeout_sec = idle_timeout_sec;
    svc_power_touch_activity();

    if (s_pwr_task == NULL)
    {
        BaseType_t ret = xTaskCreate(power_task, "svc_power", LOCK_TASK_STACK_POWER,
                                     NULL, LOCK_TASK_PRIO_POWER, &s_pwr_task);
        if (ret != pdPASS)
        {
            ESP_LOGE(TAG, "Failed to create svc_power task");
            vSemaphoreDelete(s_critical_op_mutex);
            s_critical_op_mutex = NULL;
            vSemaphoreDelete(s_pwr_mutex);
            s_pwr_mutex = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_LOGI(TAG, "Power service ready (idle timeout=%lus)", (unsigned long)s_idle_timeout_sec);
    return ESP_OK;
}

esp_err_t svc_power_register(const svc_power_participant_t *participant)
{
    ESP_RETURN_ON_FALSE(participant != NULL, ESP_ERR_INVALID_ARG, TAG, "participant is NULL");
    ESP_RETURN_ON_FALSE(s_pwr_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "svc_power not initialized");

    xSemaphoreTake(s_pwr_mutex, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_participant_count >= LOCK_PWR_MAX_PARTICIPANTS)
    {
        ESP_LOGE(TAG, "Participant table full (max=%u)", (unsigned)LOCK_PWR_MAX_PARTICIPANTS);
        ret = ESP_ERR_NO_MEM;
    }
    else
    {
        s_participants[s_participant_count++] = *participant;
        ESP_LOGI(TAG, "Registered sleep participant '%s' (gpio=%d)",
                 participant->name ? participant->name : "anon", (int)participant->wakeup_gpio);
    }
    xSemaphoreGive(s_pwr_mutex);
    return ret;
}
