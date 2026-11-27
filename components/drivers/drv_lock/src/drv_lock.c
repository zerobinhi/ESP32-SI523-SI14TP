/**
 * @file drv_lock.c
 * @brief Timer-backed door lock actuator driver implementation.
 */

#include "drv_lock.h"
#include "bsp_board.h"
#include "lock_config.h"
#include <esp_check.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

static const char *TAG = "drv_lock";

#define DRV_LOCK_CB_MUTEX_WAIT_MS 50U
#define DRV_LOCK_DEINIT_WAIT_MS   100U

static SemaphoreHandle_t s_lock_mutex = NULL;
static esp_timer_handle_t s_relock_timer = NULL;
static portMUX_TYPE s_cb_spin = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_relock_deadline_us = 0;
static volatile bool s_unlocked = false;
static volatile bool s_deiniting = false;
static volatile bool s_cb_in_flight = false;

static void relock_timer_cb(void *arg)
{
    (void)arg;
    portENTER_CRITICAL(&s_cb_spin);
    if (s_deiniting)
    {
        portEXIT_CRITICAL(&s_cb_spin);
        return;
    }
    s_cb_in_flight = true;
    int64_t deadline_us = s_relock_deadline_us;
    SemaphoreHandle_t mtx = s_lock_mutex;
    portEXIT_CRITICAL(&s_cb_spin);

    /*
     * Compare against s_relock_deadline_us instead of esp_timer_is_active(), because
     * ESP-IDF sets FL_CALLBACK_IS_RUNNING while this one-shot callback executes.
     */
    if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(DRV_LOCK_CB_MUTEX_WAIT_MS)) == pdTRUE)
    {
        portENTER_CRITICAL(&s_cb_spin);
        deadline_us = s_relock_deadline_us;
        portEXIT_CRITICAL(&s_cb_spin);

        if (!s_deiniting && s_unlocked && esp_timer_get_time() >= deadline_us)
        {
            (void)bsp_board_gpio_set(LOCK_ACTUATOR_PIN, false);
            s_unlocked = false;
            portENTER_CRITICAL(&s_cb_spin);
            s_relock_deadline_us = 0;
            portEXIT_CRITICAL(&s_cb_spin);
            ESP_LOGI(TAG, "Lock actuator re-locked");
        }
        xSemaphoreGive(mtx);
    }
    else
    {
        portENTER_CRITICAL(&s_cb_spin);
        deadline_us = s_relock_deadline_us;
        portEXIT_CRITICAL(&s_cb_spin);

        if (!s_deiniting && s_unlocked && esp_timer_get_time() >= deadline_us)
        {
            /* Fallback fail-safe: always return door latch to locked state even if mutex contended */
            (void)bsp_board_gpio_set(LOCK_ACTUATOR_PIN, false);
            s_unlocked = false;
            portENTER_CRITICAL(&s_cb_spin);
            s_relock_deadline_us = 0;
            portEXIT_CRITICAL(&s_cb_spin);
            ESP_LOGW(TAG, "Lock actuator re-locked (mutex timeout fallback)");
        }
    }

    portENTER_CRITICAL(&s_cb_spin);
    s_cb_in_flight = false;
    portEXIT_CRITICAL(&s_cb_spin);
}

esp_err_t drv_lock_init(void)
{
    portENTER_CRITICAL(&s_cb_spin);
    s_deiniting = false;
    portEXIT_CRITICAL(&s_cb_spin);

    if (s_lock_mutex == NULL)
    {
        s_lock_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_lock_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Mutex alloc failed");
    }

    esp_err_t err = bsp_board_gpio_config_output(LOCK_ACTUATOR_PIN, true, false);
    if (err != ESP_OK)
    {
        vSemaphoreDelete(s_lock_mutex);
        s_lock_mutex = NULL;
        return err;
    }

    if (s_relock_timer == NULL)
    {
        const esp_timer_create_args_t timer_args = {
            .callback = relock_timer_cb,
            .name = "drv_lock_tmr",
        };
        err = esp_timer_create(&timer_args, &s_relock_timer);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to create relock timer: %s", esp_err_to_name(err));
            vSemaphoreDelete(s_lock_mutex);
            s_lock_mutex = NULL;
            return err;
        }
    }

    s_unlocked = false;
    ESP_LOGI(TAG, "Lock actuator driver initialized (pin=%d, active-low)", LOCK_ACTUATOR_PIN);
    return ESP_OK;
}

esp_err_t drv_lock_deinit(void)
{
    esp_err_t ret = drv_lock_force_lock();

    portENTER_CRITICAL(&s_cb_spin);
    s_deiniting = true;
    portEXIT_CRITICAL(&s_cb_spin);

    if (s_relock_timer != NULL)
    {
        (void)esp_timer_stop(s_relock_timer);
    }

    for (uint32_t waited = 0; waited < DRV_LOCK_DEINIT_WAIT_MS; waited += 5U)
    {
        portENTER_CRITICAL(&s_cb_spin);
        bool busy = s_cb_in_flight;
        portEXIT_CRITICAL(&s_cb_spin);
        if (!busy)
        {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    if (s_relock_timer != NULL)
    {
        esp_err_t del_err = esp_timer_delete(s_relock_timer);
        if (del_err != ESP_OK && ret == ESP_OK)
        {
            ret = del_err;
        }
        s_relock_timer = NULL;
    }
    if (s_lock_mutex != NULL)
    {
        SemaphoreHandle_t mtx = s_lock_mutex;
        s_lock_mutex = NULL;
        vSemaphoreDelete(mtx);
    }
    return ret;
}

esp_err_t drv_lock_unlock(uint32_t hold_ms)
{
    ESP_RETURN_ON_FALSE(hold_ms > 0, ESP_ERR_INVALID_ARG, TAG, "hold_ms must be > 0");
    ESP_RETURN_ON_FALSE(s_relock_timer != NULL && s_lock_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "Lock actuator not initialized");

    xSemaphoreTake(s_lock_mutex, portMAX_DELAY);

    esp_err_t stop_err = esp_timer_stop(s_relock_timer);
    if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGW(TAG, "Stop timer returned %s", esp_err_to_name(stop_err));
    }

    esp_err_t ret = bsp_board_gpio_set(LOCK_ACTUATOR_PIN, true);
    if (ret == ESP_OK)
    {
        s_unlocked = true;
        portENTER_CRITICAL(&s_cb_spin);
        s_relock_deadline_us = esp_timer_get_time() + ((int64_t)hold_ms * 1000LL);
        portEXIT_CRITICAL(&s_cb_spin);
        ret = esp_timer_start_once(s_relock_timer, (uint64_t)hold_ms * 1000ULL);
        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start relock timer (%s), locking immediately", esp_err_to_name(ret));
            portENTER_CRITICAL(&s_cb_spin);
            s_relock_deadline_us = 0;
            portEXIT_CRITICAL(&s_cb_spin);
            (void)bsp_board_gpio_set(LOCK_ACTUATOR_PIN, false);
            s_unlocked = false;
        }
        else
        {
            ESP_LOGI(TAG, "Lock actuator opened (%lums)", (unsigned long)hold_ms);
        }
    }

    xSemaphoreGive(s_lock_mutex);
    return ret;
}

esp_err_t drv_lock_force_lock(void)
{
    if (s_lock_mutex == NULL)
    {
        return ESP_OK;
    }
    xSemaphoreTake(s_lock_mutex, portMAX_DELAY);
    if (s_relock_timer != NULL)
    {
        esp_err_t stop_err = esp_timer_stop(s_relock_timer);
        if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGW(TAG, "Stop timer returned %s", esp_err_to_name(stop_err));
        }
    }
    portENTER_CRITICAL(&s_cb_spin);
    s_relock_deadline_us = 0;
    portEXIT_CRITICAL(&s_cb_spin);
    esp_err_t ret = bsp_board_gpio_set(LOCK_ACTUATOR_PIN, false);
    s_unlocked = false;
    xSemaphoreGive(s_lock_mutex);
    return ret;
}

bool drv_lock_is_unlocked(void)
{
    return s_unlocked;
}
