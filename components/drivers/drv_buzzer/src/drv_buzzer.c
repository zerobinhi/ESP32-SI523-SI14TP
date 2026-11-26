/**
 * @file drv_buzzer.c
 * @brief Asynchronous queue-driven buzzer tone player.
 */

#include "drv_buzzer.h"
#include "bsp_board.h"
#include "lock_config.h"
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

static const char *TAG = "drv_buzzer";

#define DRV_BUZZER_QUEUE_LEN         12U
#define DRV_BUZZER_ENQUEUE_WAIT_MS   100U

#define DRV_BUZZER_DUR_KEY_TAP_MS    25U
#define DRV_BUZZER_DUR_KEY_CLR_MS    35U
#define DRV_BUZZER_GAP_KEY_CLR_MS    45U
#define DRV_BUZZER_DUR_ERR_SHORT_MS  120U
#define DRV_BUZZER_DUR_UNLOCK_MS     1000U
#define DRV_BUZZER_DUR_FAIL_MS       200U
#define DRV_BUZZER_GAP_FAIL_MS       100U

static QueueHandle_t s_buzzer_queue = NULL;
static TaskHandle_t s_buzzer_task = NULL;

static void play_pulse(uint32_t on_ms)
{
    (void)bsp_board_gpio_set(LOCK_BUZZER_CTL_PIN, true);
    vTaskDelay(pdMS_TO_TICKS(on_ms));
    (void)bsp_board_gpio_set(LOCK_BUZZER_CTL_PIN, false);
}

static void buzzer_task(void *arg)
{
    (void)arg;
    drv_buzzer_pattern_t pattern;

    while (1)
    {
        if (xQueueReceive(s_buzzer_queue, &pattern, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }

        switch (pattern)
        {
        case DRV_BUZZER_PATTERN_KEY_TAP:
            play_pulse(DRV_BUZZER_DUR_KEY_TAP_MS);
            break;

        case DRV_BUZZER_PATTERN_KEY_CLEAR:
            play_pulse(DRV_BUZZER_DUR_KEY_CLR_MS);
            vTaskDelay(pdMS_TO_TICKS(DRV_BUZZER_GAP_KEY_CLR_MS));
            play_pulse(DRV_BUZZER_DUR_KEY_CLR_MS);
            break;

        case DRV_BUZZER_PATTERN_ERROR_SHORT:
            play_pulse(DRV_BUZZER_DUR_ERR_SHORT_MS);
            break;

        case DRV_BUZZER_PATTERN_UNLOCK_OK:
            play_pulse(DRV_BUZZER_DUR_UNLOCK_MS);
            break;

        case DRV_BUZZER_PATTERN_AUTH_FAIL:
            play_pulse(DRV_BUZZER_DUR_FAIL_MS);
            vTaskDelay(pdMS_TO_TICKS(DRV_BUZZER_GAP_FAIL_MS));
            play_pulse(DRV_BUZZER_DUR_FAIL_MS);
            break;

        default:
            ESP_LOGW(TAG, "Ignoring unknown buzzer pattern %d", (int)pattern);
            break;
        }
    }
}

esp_err_t drv_buzzer_init(void)
{
    if (s_buzzer_task != NULL)
    {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(bsp_board_gpio_config_output(LOCK_BUZZER_CTL_PIN, false, false),
                        TAG, "Buzzer GPIO init failed");

    s_buzzer_queue = xQueueCreate(DRV_BUZZER_QUEUE_LEN, sizeof(drv_buzzer_pattern_t));
    ESP_RETURN_ON_FALSE(s_buzzer_queue != NULL, ESP_ERR_NO_MEM, TAG, "Queue alloc failed");

    BaseType_t ret = xTaskCreate(buzzer_task, "drv_buzzer", LOCK_TASK_STACK_BUZZER,
                                 NULL, LOCK_TASK_PRIO_BUZZER, &s_buzzer_task);
    if (ret != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create drv_buzzer task");
        vQueueDelete(s_buzzer_queue);
        s_buzzer_queue = NULL;
        s_buzzer_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Buzzer driver initialized");
    return ESP_OK;
}

esp_err_t drv_buzzer_deinit(void)
{
    if (s_buzzer_task != NULL)
    {
        vTaskDelete(s_buzzer_task);
        s_buzzer_task = NULL;
    }
    if (s_buzzer_queue != NULL)
    {
        vQueueDelete(s_buzzer_queue);
        s_buzzer_queue = NULL;
    }
    return bsp_board_gpio_set(LOCK_BUZZER_CTL_PIN, false);
}

esp_err_t drv_buzzer_play(drv_buzzer_pattern_t pattern)
{
    ESP_RETURN_ON_FALSE(s_buzzer_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "Buzzer not initialized");
    ESP_RETURN_ON_FALSE(pattern <= DRV_BUZZER_PATTERN_AUTH_FAIL, ESP_ERR_INVALID_ARG, TAG, "Invalid pattern");

    TickType_t wait_ticks = (pattern == DRV_BUZZER_PATTERN_UNLOCK_OK || pattern == DRV_BUZZER_PATTERN_AUTH_FAIL)
                                ? pdMS_TO_TICKS(DRV_BUZZER_ENQUEUE_WAIT_MS)
                                : 0;

    if (xQueueSend(s_buzzer_queue, &pattern, wait_ticks) != pdTRUE)
    {
        ESP_LOGW(TAG, "Buzzer queue full, dropped pattern %d", (int)pattern);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
