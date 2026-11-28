/**
 * @file main.c
 * @brief Top-level Smart Lock system composition root and dependency wiring.
 */

#include "app_lock_mgr.h"
#include "app_ui.h"
#include "lock_config.h"
#include "net_spiffs.h"
#include "net_web_portal.h"
#include "net_wifi.h"
#include "svc_power.h"
#include "svc_storage.h"
#include <esp_err.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "main";

static esp_err_t report_step(const char *name, esp_err_t err, bool required)
{
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "%s initialization failed (%s)", name, esp_err_to_name(err));
        if (required)
        {
            ESP_LOGE(TAG, "Critical initialization failed; aborting system startup");
        }
    }
    else
    {
        ESP_LOGI(TAG, "%s initialization succeeded", name);
    }
    return err;
}

static void on_wifi_sta_changed(uint8_t sta_count, void *ctx)
{
    (void)ctx;
    app_ui_update_wifi(sta_count, net_web_portal_get_client_count());
}

static void on_ws_clients_changed(uint8_t ws_clients, void *ctx)
{
    (void)ctx;
    app_ui_update_wifi(net_wifi_get_sta_count(), ws_clients);
}

static bool pwr_web_clients_busy(void *ctx)
{
    (void)ctx;
    if (svc_power_is_manual_sleep())
    {
        return false;
    }
    /* Keep SoftAP awake while any station is associated or WebSocket session is open */
    return (net_wifi_get_sta_count() > 0U) || net_web_portal_has_clients();
}

static esp_err_t pwr_web_pre_sleep(void *ctx)
{
    (void)ctx;
    if (!svc_power_is_manual_sleep() &&
        (net_wifi_get_sta_count() > 0U || net_web_portal_has_clients()))
    {
        return ESP_ERR_INVALID_STATE;
    }
#if LOCK_WIFI_STOP_ON_SLEEP
    if (svc_power_is_manual_sleep() && net_web_portal_has_clients())
    {
        net_web_portal_disconnect_all();
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    return net_wifi_suspend_ap();
#else
    return ESP_OK;
#endif
}

static void pwr_web_post_wake(bool gpio_triggered, void *ctx)
{
    (void)gpio_triggered;
    (void)ctx;
#if LOCK_WIFI_STOP_ON_SLEEP
    (void)net_wifi_resume_ap();
#endif
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting Smart Lock firmware v%s...", CONFIG_APP_PROJECT_VER);

    if (report_step("Storage (NVS)", svc_storage_init(), true) != ESP_OK ||
        report_step("Power Service", svc_power_init(LOCK_IDLE_SLEEP_SEC), true) != ESP_OK ||
        report_step("Lock Coordinator", app_lock_mgr_init(), true) != ESP_OK)
    {
        return;
    }

    esp_err_t spiffs_err = report_step("SPIFFS", net_spiffs_init(), false);
    esp_err_t wifi_err = report_step("Wi-Fi SoftAP + DNS",
                                     net_wifi_init_softap(on_wifi_sta_changed, NULL), false);
    if (spiffs_err == ESP_OK && wifi_err == ESP_OK)
    {
        if (report_step("Web Portal", net_web_portal_start(on_ws_clients_changed, NULL), false) == ESP_OK)
        {
            app_lock_mgr_register_net_cb(net_web_portal_on_lock_event, NULL);
        }
    }
    else
    {
        ESP_LOGW(TAG, "Skipping Web Portal startup because SPIFFS/Wi-Fi initialization failed");
    }

    if (wifi_err == ESP_OK)
    {
        app_lock_mgr_on_wifi_ready();

        const svc_power_participant_t web_pwr = {
            .name = "net_web_portal",
            .wakeup_gpio = GPIO_NUM_NC,
            .is_busy = pwr_web_clients_busy,
            .on_pre_sleep = pwr_web_pre_sleep,
            .on_post_wake = pwr_web_post_wake,
        };
        (void)report_step("Power Web Hook", svc_power_register(&web_pwr), false);
    }

    ESP_LOGI(TAG, "Smart Lock initialization sequence finished");
}
