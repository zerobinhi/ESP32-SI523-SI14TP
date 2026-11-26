/**
 * @file net_wifi.c
 * @brief SoftAP Wi-Fi and Captive Portal DHCP/DNS initialization implementation.
 */

#include "net_wifi.h"
#include "lock_config.h"
#include "net_dns.h"
#include "svc_power.h"
#include "svc_storage.h"
#include <esp_check.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <lwip/inet.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "net_wifi";

static char s_ap_ssid[32] = {0};
static char s_ap_pass[64] = {0};
static char s_ap_ip[16] = "192.168.4.1";
static portMUX_TYPE s_sta_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_sta_count = 0;

static SemaphoreHandle_t s_cfg_mutex = NULL;
static esp_event_handler_instance_t s_evt_inst = NULL;
static net_dns_handle_t s_dns_handle = NULL;

static net_wifi_sta_cb_t s_sta_cb = NULL;
static void *s_sta_ctx = NULL;

static void cfg_lock(void)
{
    if (s_cfg_mutex != NULL)
    {
        xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    }
}

static void cfg_unlock(void)
{
    if (s_cfg_mutex != NULL)
    {
        xSemaphoreGive(s_cfg_mutex);
    }
}

bool net_wifi_is_valid_token(const char *str, size_t min_len, size_t max_len)
{
    if (str == NULL)
    {
        return false;
    }
    size_t len = strlen(str);
    if (len < min_len || len > max_len)
    {
        return false;
    }
    for (size_t i = 0; i < len; i++)
    {
        char c = str[i];
        bool ok = (c >= '0' && c <= '9') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') ||
                  (c == '_') || (c == '-');
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;

    if (event_id == WIFI_EVENT_AP_STACONNECTED)
    {
        wifi_event_ap_staconnected_t *evt = (wifi_event_ap_staconnected_t *)event_data;
        portENTER_CRITICAL(&s_sta_lock);
        if (s_sta_count < LOCK_AP_MAX_STA)
        {
            s_sta_count++;
        }
        uint8_t cur_cnt = s_sta_count;
        portEXIT_CRITICAL(&s_sta_lock);

        svc_power_touch_activity();
        ESP_LOGI(TAG, "STA " MACSTR " connected (AID=%d, count=%u)",
                 MAC2STR(evt->mac), evt->aid, cur_cnt);
        if (s_sta_cb != NULL)
        {
            s_sta_cb(cur_cnt, s_sta_ctx);
        }
    }
    else if (event_id == WIFI_EVENT_AP_STADISCONNECTED)
    {
        wifi_event_ap_stadisconnected_t *evt = (wifi_event_ap_stadisconnected_t *)event_data;
        portENTER_CRITICAL(&s_sta_lock);
        if (s_sta_count > 0U)
        {
            s_sta_count--;
        }
        uint8_t cur_cnt = s_sta_count;
        portEXIT_CRITICAL(&s_sta_lock);

        ESP_LOGI(TAG, "STA " MACSTR " disconnected (AID=%d, count=%u)",
                 MAC2STR(evt->mac), evt->aid, cur_cnt);
        if (s_sta_cb != NULL)
        {
            s_sta_cb(cur_cnt, s_sta_ctx);
        }
    }
}

uint8_t net_wifi_get_sta_count(void)
{
    portENTER_CRITICAL(&s_sta_lock);
    uint8_t cnt = s_sta_count;
    portEXIT_CRITICAL(&s_sta_lock);
    return cnt;
}

esp_err_t net_wifi_get_ap_ssid(char *out_buf, size_t buf_size)
{
    ESP_RETURN_ON_FALSE(out_buf != NULL && buf_size > 0U, ESP_ERR_INVALID_ARG, TAG, "Invalid buffer");
    cfg_lock();
    strncpy(out_buf, s_ap_ssid, buf_size - 1U);
    out_buf[buf_size - 1U] = '\0';
    cfg_unlock();
    return ESP_OK;
}

esp_err_t net_wifi_get_ap_ip_str(char *out_buf, size_t buf_size)
{
    ESP_RETURN_ON_FALSE(out_buf != NULL && buf_size > 0U, ESP_ERR_INVALID_ARG, TAG, "Invalid buffer");
    cfg_lock();
    strncpy(out_buf, s_ap_ip, buf_size - 1U);
    out_buf[buf_size - 1U] = '\0';
    cfg_unlock();
    return ESP_OK;
}

esp_err_t net_wifi_save_ap_config(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(net_wifi_is_valid_token(ssid, 1U, LOCK_AP_MAX_SSID_LEN) &&
                        net_wifi_is_valid_token(password, LOCK_AP_MIN_PASS_LEN, LOCK_AP_MAX_PASS_LEN),
                        ESP_ERR_INVALID_ARG, TAG, "Invalid Wi-Fi credentials");

    char prev_ssid[32] = {0};
    cfg_lock();
    strncpy(prev_ssid, s_ap_ssid, sizeof(prev_ssid) - 1U);
    cfg_unlock();

    ESP_RETURN_ON_ERROR(svc_storage_set_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_SSID, ssid),
                        TAG, "Save SSID to NVS failed");
    esp_err_t pass_err = svc_storage_set_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_PASS, password);
    if (pass_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Save AP pass to NVS failed: %s; rolling back SSID", esp_err_to_name(pass_err));
        if (prev_ssid[0] != '\0')
        {
            (void)svc_storage_set_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_SSID, prev_ssid);
        }
        return pass_err;
    }

    cfg_lock();
    strncpy(s_ap_ssid, ssid, sizeof(s_ap_ssid) - 1U);
    s_ap_ssid[sizeof(s_ap_ssid) - 1U] = '\0';
    strncpy(s_ap_pass, password, sizeof(s_ap_pass) - 1U);
    s_ap_pass[sizeof(s_ap_pass) - 1U] = '\0';
    cfg_unlock();
    return ESP_OK;
}

esp_err_t net_wifi_init_softap(net_wifi_sta_cb_t cb, void *user_ctx)
{
    s_sta_cb = cb;
    s_sta_ctx = user_ctx;

    if (s_cfg_mutex == NULL)
    {
        s_cfg_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_cfg_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Wi-Fi mutex alloc failed");
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "Event loop creation failed: %s", esp_err_to_name(loop_err));
        return loop_err;
    }

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(ap_netif != NULL, ESP_FAIL, TAG, "Create default Wi-Fi AP netif failed");

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            &wifi_event_handler, NULL, &s_evt_inst),
                        TAG, "Register Wi-Fi handler failed");

    size_t ssid_len = sizeof(s_ap_ssid);
    if (svc_storage_get_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_SSID, s_ap_ssid, &ssid_len) != ESP_OK ||
        !net_wifi_is_valid_token(s_ap_ssid, 1U, LOCK_AP_MAX_SSID_LEN))
    {
        strncpy(s_ap_ssid, LOCK_DEFAULT_AP_SSID, sizeof(s_ap_ssid) - 1U);
        s_ap_ssid[sizeof(s_ap_ssid) - 1U] = '\0';
        (void)svc_storage_set_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_SSID, s_ap_ssid);
    }

    size_t pass_len = sizeof(s_ap_pass);
    if (svc_storage_get_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_PASS, s_ap_pass, &pass_len) != ESP_OK ||
        !net_wifi_is_valid_token(s_ap_pass, LOCK_AP_MIN_PASS_LEN, LOCK_AP_MAX_PASS_LEN))
    {
        strncpy(s_ap_pass, LOCK_DEFAULT_AP_PASS, sizeof(s_ap_pass) - 1U);
        s_ap_pass[sizeof(s_ap_pass) - 1U] = '\0';
        (void)svc_storage_set_str(NULL, LOCK_NVS_NS_WIFI, LOCK_NVS_KEY_WIFI_PASS, s_ap_pass);
    }

    wifi_config_t wifi_cfg = {
        .ap = {
            .ssid_len = (uint8_t)strlen(s_ap_ssid),
            .channel = LOCK_AP_CHANNEL,
            .max_connection = LOCK_AP_MAX_STA,
            .authmode = WIFI_AUTH_WPA_WPA2_PSK,
        },
    };
    memcpy(wifi_cfg.ap.ssid, s_ap_ssid, strlen(s_ap_ssid));
    memcpy(wifi_cfg.ap.password, s_ap_pass, strlen(s_ap_pass));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "esp_wifi_set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg), TAG, "esp_wifi_set_config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    ESP_LOGI(TAG, "SoftAP started (SSID=%s, ch=%d)", s_ap_ssid, LOCK_AP_CHANNEL);

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(ap_netif, &ip_info) == ESP_OK)
    {
        char ip_addr[16] = {0};
        inet_ntoa_r(ip_info.ip.addr, ip_addr, sizeof(ip_addr));
        cfg_lock();
        strncpy(s_ap_ip, ip_addr, sizeof(s_ap_ip) - 1U);
        s_ap_ip[sizeof(s_ap_ip) - 1U] = '\0';
        cfg_unlock();

        char portal_uri[36];
        snprintf(portal_uri, sizeof(portal_uri), "http://%s", ip_addr);

        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_stop(ap_netif));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_option(
            ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
            portal_uri, strlen(portal_uri)));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(ap_netif));
        ESP_LOGI(TAG, "SoftAP IP=%s, Captive URI=%s", ip_addr, portal_uri);
    }

    net_dns_config_t dns_cfg = NET_DNS_CONFIG_SINGLE("*", "WIFI_AP_DEF");
    s_dns_handle = net_dns_start(&dns_cfg);
    if (s_dns_handle == NULL)
    {
        ESP_LOGW(TAG, "Captive DNS failed to start; manual IP navigation remains available");
    }

    return ESP_OK;
}
