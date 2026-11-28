/**
 * @file drv_battery.c
 * @brief Battery voltage ADC sampling and reporting driver.
 */

#include "drv_battery.h"
#include "lock_config.h"
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

static const char *TAG = "drv_battery";

#define DRV_BAT_DECIVOLT_ROUND_MV 50
#define DRV_BAT_DECIVOLT_DIV_MV   100
#define DRV_BAT_HYSTERESIS_MV     40.0f
#define DRV_BAT_UNCAL_FULLSCALE   3300.0f
#define DRV_BAT_RAW_MAX           4095.0f
#define DRV_BAT_STOP_WAIT_MS      1000U

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static TaskHandle_t s_bat_task = NULL;
static SemaphoreHandle_t s_done_sem = NULL;
static volatile bool s_running = false;

static drv_battery_cb_t s_cb = NULL;
static void *s_cb_ctx = NULL;
static volatile int s_battery_mv = 0;
static volatile drv_battery_level_t s_battery_level = DRV_BAT_LEVEL_UNKNOWN;

static void release_adc_resources(void)
{
    if (s_cali_handle != NULL)
    {
        esp_err_t err = adc_cali_delete_scheme_curve_fitting(s_cali_handle);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "ADC cali delete failed (%s)", esp_err_to_name(err));
        }
        s_cali_handle = NULL;
    }
    if (s_adc_handle != NULL)
    {
        esp_err_t err = adc_oneshot_del_unit(s_adc_handle);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "ADC unit delete failed (%s)", esp_err_to_name(err));
        }
        s_adc_handle = NULL;
    }
}

static esp_err_t adc_hw_init(void)
{
    esp_err_t ret = ESP_OK;

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = LOCK_BAT_ADC_UNIT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc_handle), TAG, "ADC unit init failed");

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = LOCK_BAT_ADC_ATTEN,
        .bitwidth = LOCK_BAT_ADC_BITWIDTH,
    };
    ESP_GOTO_ON_ERROR(adc_oneshot_config_channel(s_adc_handle, LOCK_BAT_ADC_CHANNEL, &chan_cfg),
                      cleanup, TAG, "ADC channel config failed");

    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = LOCK_BAT_ADC_UNIT,
        .chan = LOCK_BAT_ADC_CHANNEL,
        .atten = LOCK_BAT_ADC_ATTEN,
        .bitwidth = LOCK_BAT_ADC_BITWIDTH,
    };
    esp_err_t cali_err = adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle);
    if (cali_err != ESP_OK)
    {
        s_cali_handle = NULL;
        ESP_LOGW(TAG, "ADC curve fitting cali unavailable (%s), falling back to linear raw scale",
                 esp_err_to_name(cali_err));
    }

    return ESP_OK;

cleanup:
    release_adc_resources();
    return ret;
}

static drv_battery_level_t classify_level(float mv, drv_battery_level_t prev_level)
{
    if (prev_level == DRV_BAT_LEVEL_UNKNOWN)
    {
        if (mv >= LOCK_BAT_HIGH_MV)
        {
            return DRV_BAT_LEVEL_HIGH;
        }
        if (mv >= LOCK_BAT_MID_MV)
        {
            return DRV_BAT_LEVEL_MID;
        }
        if (mv >= LOCK_BAT_LOW_MV)
        {
            return DRV_BAT_LEVEL_LOW;
        }
        return DRV_BAT_LEVEL_CRITICAL;
    }

    float high_up = LOCK_BAT_HIGH_MV + ((prev_level < DRV_BAT_LEVEL_HIGH) ? DRV_BAT_HYSTERESIS_MV : 0.0f);
    float mid_up  = LOCK_BAT_MID_MV  + ((prev_level < DRV_BAT_LEVEL_MID)  ? DRV_BAT_HYSTERESIS_MV : 0.0f);
    float low_up  = LOCK_BAT_LOW_MV  + ((prev_level < DRV_BAT_LEVEL_LOW)  ? DRV_BAT_HYSTERESIS_MV : 0.0f);

    if (mv >= high_up)
    {
        return DRV_BAT_LEVEL_HIGH;
    }
    if (mv >= mid_up)
    {
        return DRV_BAT_LEVEL_MID;
    }
    if (mv >= low_up)
    {
        return DRV_BAT_LEVEL_LOW;
    }
    return DRV_BAT_LEVEL_CRITICAL;
}

static void battery_task(void *arg)
{
    (void)arg;
    drv_battery_level_t last_level = DRV_BAT_LEVEL_UNKNOWN;
    bool low_warn_sent = false;
    int last_reported_dv = -1;
    const float divider_ratio =
        (LOCK_BAT_DIVIDER_R_UPPER_OHM + LOCK_BAT_DIVIDER_R_LOWER_OHM) / LOCK_BAT_DIVIDER_R_LOWER_OHM;

    while (s_running)
    {
        int sum = 0;
        int valid = 0;

        for (uint8_t i = 0; i < LOCK_BAT_SAMPLE_COUNT && s_running; i++)
        {
            int raw = 0;
            esp_err_t r_err = adc_oneshot_read(s_adc_handle, LOCK_BAT_ADC_CHANNEL, &raw);
            if (r_err == ESP_OK)
            {
                sum += raw;
                valid++;
            }
            else
            {
                ESP_LOGD(TAG, "ADC read sample %u failed: %s", i, esp_err_to_name(r_err));
            }
        }

        if (s_running && valid > 0)
        {
            int pin_mv = 0;
            int avg_raw = sum / valid;
            esp_err_t c_err = ESP_OK;
            if (s_cali_handle != NULL)
            {
                c_err = adc_cali_raw_to_voltage(s_cali_handle, avg_raw, &pin_mv);
            }
            else
            {
                pin_mv = (int)(((float)avg_raw * DRV_BAT_UNCAL_FULLSCALE) / DRV_BAT_RAW_MAX + 0.5f);
            }

            if (c_err == ESP_OK)
            {
                float pack_mv = (float)pin_mv * divider_ratio;
                int rounded_mv = (int)(pack_mv + 0.5f);
                drv_battery_level_t level = classify_level(pack_mv, last_level);

                s_battery_mv = rounded_mv;
                s_battery_level = level;

                int dv = (rounded_mv + DRV_BAT_DECIVOLT_ROUND_MV) / DRV_BAT_DECIVOLT_DIV_MV;
                bool low_edge = false;
                if (level == DRV_BAT_LEVEL_CRITICAL && !low_warn_sent)
                {
                    low_warn_sent = true;
                    low_edge = true;
                }
                else if (level >= DRV_BAT_LEVEL_LOW)
                {
                    low_warn_sent = false;
                }

                if ((level != last_level || dv != last_reported_dv || low_edge) && s_cb != NULL)
                {
                    s_cb(rounded_mv, level, low_edge, s_cb_ctx);
                }
                last_level = level;
                last_reported_dv = dv;
            }
            else
            {
                ESP_LOGW(TAG, "ADC cali conversion failed (%s)", esp_err_to_name(c_err));
            }
        }

        if (s_running)
        {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LOCK_BAT_POLL_INTERVAL_MS));
        }
    }

    s_bat_task = NULL;
    if (s_done_sem != NULL)
    {
        xSemaphoreGive(s_done_sem);
    }
    vTaskDelete(NULL);
}

esp_err_t drv_battery_init(drv_battery_cb_t cb, void *user_ctx)
{
    if (s_bat_task != NULL)
    {
        return ESP_OK;
    }

    s_cb = cb;
    s_cb_ctx = user_ctx;
    s_done_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_done_sem != NULL, ESP_ERR_NO_MEM, TAG, "Battery sync sem alloc failed");

    esp_err_t hw_err = adc_hw_init();
    if (hw_err != ESP_OK)
    {
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
        return hw_err;
    }

    s_running = true;
    BaseType_t ret = xTaskCreate(battery_task, "drv_battery", LOCK_TASK_STACK_BATTERY,
                                 NULL, LOCK_TASK_PRIO_BATTERY, &s_bat_task);
    if (ret != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create drv_battery task");
        s_running = false;
        s_bat_task = NULL;
        release_adc_resources();
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Battery driver initialized");
    return ESP_OK;
}

esp_err_t drv_battery_deinit(void)
{
    s_running = false;
    TaskHandle_t t = s_bat_task;
    if (t != NULL)
    {
        xTaskNotifyGive(t);
        (void)xTaskAbortDelay(t);
        if (s_done_sem != NULL &&
            xSemaphoreTake(s_done_sem, pdMS_TO_TICKS(DRV_BAT_STOP_WAIT_MS)) != pdTRUE &&
            s_bat_task != NULL)
        {
            vTaskDelete(s_bat_task);
            s_bat_task = NULL;
        }
    }
    if (s_done_sem != NULL)
    {
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
    }
    release_adc_resources();
    s_cb = NULL;
    s_cb_ctx = NULL;
    s_battery_mv = 0;
    s_battery_level = DRV_BAT_LEVEL_UNKNOWN;
    return ESP_OK;
}

int drv_battery_get_mv(void)
{
    return s_battery_mv;
}

drv_battery_level_t drv_battery_get_level(void)
{
    return s_battery_level;
}

void drv_battery_request_sample(void)
{
    TaskHandle_t t = s_bat_task;
    if (s_running && t != NULL)
    {
        xTaskNotifyGive(t);
    }
}
