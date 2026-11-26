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
#include <freertos/task.h>

static const char *TAG = "drv_battery";

#define DRV_BAT_DECIVOLT_ROUND_MV 50
#define DRV_BAT_DECIVOLT_DIV_MV   100

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static TaskHandle_t s_bat_task = NULL;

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
            ESP_LOGW(TAG, "adc_cali delete failed: %s", esp_err_to_name(err));
        }
        s_cali_handle = NULL;
    }
    if (s_adc_handle != NULL)
    {
        esp_err_t err = adc_oneshot_del_unit(s_adc_handle);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "adc_oneshot delete failed: %s", esp_err_to_name(err));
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
    ESP_GOTO_ON_ERROR(adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle),
                      cleanup, TAG, "ADC calibration init failed");

    return ESP_OK;

cleanup:
    release_adc_resources();
    return ret;
}

static drv_battery_level_t classify_level(float mv)
{
    if (mv >= LOCK_BAT_FULL_MV)
    {
        return DRV_BAT_LEVEL_FULL;
    }
    if (mv >= LOCK_BAT_TWO_THIRD_MV)
    {
        return DRV_BAT_LEVEL_TWO_THIRD;
    }
    if (mv >= LOCK_BAT_ONE_THIRD_MV)
    {
        return DRV_BAT_LEVEL_ONE_THIRD;
    }
    return DRV_BAT_LEVEL_EMPTY;
}

static void battery_task(void *arg)
{
    (void)arg;
    drv_battery_level_t last_level = DRV_BAT_LEVEL_UNKNOWN;
    bool low_warn_sent = false;
    int last_reported_dv = -1;
    const float divider_ratio =
        (LOCK_BAT_DIVIDER_R_UPPER_OHM + LOCK_BAT_DIVIDER_R_LOWER_OHM) / LOCK_BAT_DIVIDER_R_LOWER_OHM;

    while (1)
    {
        int sum = 0;
        int valid = 0;

        for (uint8_t i = 0; i < LOCK_BAT_SAMPLE_COUNT; i++)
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

        if (valid > 0)
        {
            int pin_mv = 0;
            int avg_raw = sum / valid;
            esp_err_t c_err = adc_cali_raw_to_voltage(s_cali_handle, avg_raw, &pin_mv);
            if (c_err == ESP_OK)
            {
                float pack_mv = (float)pin_mv * divider_ratio;
                int rounded_mv = (int)(pack_mv + 0.5f);
                drv_battery_level_t level = classify_level(pack_mv);

                s_battery_mv = rounded_mv;
                s_battery_level = level;

                int dv = (rounded_mv + DRV_BAT_DECIVOLT_ROUND_MV) / DRV_BAT_DECIVOLT_DIV_MV;
                bool low_edge = false;
                if (level == DRV_BAT_LEVEL_EMPTY && !low_warn_sent)
                {
                    low_warn_sent = true;
                    low_edge = true;
                }
                else if (level >= DRV_BAT_LEVEL_ONE_THIRD)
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
                ESP_LOGW(TAG, "ADC cali conversion failed: %s", esp_err_to_name(c_err));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(LOCK_BAT_POLL_INTERVAL_MS));
    }
}

esp_err_t drv_battery_init(drv_battery_cb_t cb, void *user_ctx)
{
    if (s_bat_task != NULL)
    {
        return ESP_OK;
    }

    s_cb = cb;
    s_cb_ctx = user_ctx;

    ESP_RETURN_ON_ERROR(adc_hw_init(), TAG, "ADC hardware init failed");

    BaseType_t ret = xTaskCreate(battery_task, "drv_battery", LOCK_TASK_STACK_BATTERY,
                                 NULL, LOCK_TASK_PRIO_BATTERY, &s_bat_task);
    if (ret != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create drv_battery task");
        s_bat_task = NULL;
        release_adc_resources();
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Battery driver initialized");
    return ESP_OK;
}

esp_err_t drv_battery_deinit(void)
{
    if (s_bat_task != NULL)
    {
        vTaskDelete(s_bat_task);
        s_bat_task = NULL;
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
