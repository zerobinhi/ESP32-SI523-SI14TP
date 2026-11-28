/**
 * @file net_wifi.c
 * @brief SoftAP Wi-Fi provisioning and Captive Portal DHCP/DNS initialization implementation.
 */

#include "net_wifi.h"
#include "bsp_board.h"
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

#define NET_WIFI_AP_STORE_MAGIC   0x4E455432UL /* 'NET2' */
#define NET_WIFI_AP_STORE_VERSION 1U
#define NET_WIFI_PORTAL_URI_LEN   (8U + LOCK_IPV4_STR_LEN)

typedef struct
{
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    char ssid[LOCK_AP_SSID_BUF_LEN];
    char password[LOCK_AP_PASS_BUF_LEN];
} net_ap_store_t;

static char s_ap_ssid[LOCK_AP_SSID_BUF_LEN] = {0};
static char s_ap_ip[LOCK_IPV4_STR_LEN] = "192.168.4.1";
static portMUX_TYPE s_sta_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_sta_count = 0U;

static SemaphoreHandle_t s_cfg_mutex = NULL;
static esp_event_handler_instance_t s_evt_inst = NULL;
static bool s_wifi_initialized = false;
static bool s_ap_running = false;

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

static esp_err_t persist_ap_store(const char *ssid, const char *password)
{
    net_ap_store_t store = {
        .magic = NET_WIFI_AP_STORE_MAGIC,
        .version = NET_WIFI_AP_STORE_VERSION,
    };
    strncpy(store.ssid, ssid, LOCK_AP_SSID_BUF_LEN - 1U);
    strncpy(store.password, password, LOCK_AP_PASS_BUF_LEN - 1U);

    esp_err_t ret = svc_storage_set_blob(NULL, LOCK_NVS_NS_NET, LOCK_NVS_KEY_AP_CFG, &store, sizeof(store));
    bsp_board_secure_zero(&store, sizeof(store));
    return ret;
}

bool net_wifi_is_valid_ssid(const char *ssid)
{
    if (ssid == NULL)
    {
        return false;
    }
    size_t len = strlen(ssid);
    if (len < 1U || len > LOCK_AP_MAX_SSID_LEN)
    {
        return false;
    }
    bool has_non_space = false;
    for (size_t i = 0; i < len; i++)
    {
        uint8_t b = (uint8_t)ssid[i];
        if (b < 0x20U || b == 0x7FU)
        {
            return false;
        }
        if (b != (uint8_t)' ')
        {
            has_non_space = true;
        }
    }
    return has_non_space;
}

bool net_wifi_is_valid_password(const char *password)
{
    if (password == NULL)
    {
        return false;
    }
    size_t len = strlen(password);
    if (len < LOCK_AP_MIN_PASS_LEN || len > LOCK_AP_MAX_PASS_LEN)
    {
        return false;
    }
    for (size_t i = 0; i < len; i++)
    {
        uint8_t b = (uint8_t)password[i];
        if (b < 0x20U || b > 0x7EU)
        {
            return false;
        }
    }
    return true;
}

static void clear_sta_count_and_notify(void)
{
    portENTER_CRITICAL(&s_sta_lock);
    uint8_t prev_cnt = s_sta_count;
    s_sta_count = 0U;
    portEXIT_CRITICAL(&s_sta_lock);

    if (prev_cnt > 0U && s_sta_cb != NULL)
    {
        s_sta_cb(0U, s_sta_ctx);
    }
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
    else if (event_id == WIFI_EVENT_AP_STOP)
    {
        clear_sta_count_and_notify();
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
    ESP_RETURN_ON_FALSE(net_wifi_is_valid_ssid(ssid) && net_wifi_is_valid_password(password),
                        ESP_ERR_INVALID_ARG, TAG, "Invalid Wi-Fi credentials");

    ESP_RETURN_ON_ERROR(persist_ap_store(ssid, password), TAG, "Persist AP config failed");

    cfg_lock();
    strncpy(s_ap_ssid, ssid, LOCK_AP_SSID_BUF_LEN - 1U);
    s_ap_ssid[LOCK_AP_SSID_BUF_LEN - 1U] = '\0';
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

    net_ap_store_t store = {0};
    size_t store_len = sizeof(store);
    esp_err_t store_err = svc_storage_get_blob(NULL, LOCK_NVS_NS_NET, LOCK_NVS_KEY_AP_CFG,
                                               &store, &store_len);
    store.ssid[LOCK_AP_SSID_BUF_LEN - 1U] = '\0';
    store.password[LOCK_AP_PASS_BUF_LEN - 1U] = '\0';

    char ap_pass[LOCK_AP_PASS_BUF_LEN] = {0};
    if (store_err == ESP_ERR_NVS_NOT_FOUND)
    {
        cfg_lock();
        strncpy(s_ap_ssid, LOCK_DEFAULT_AP_SSID, LOCK_AP_SSID_BUF_LEN - 1U);
        s_ap_ssid[LOCK_AP_SSID_BUF_LEN - 1U] = '\0';
        cfg_unlock();
        strncpy(ap_pass, LOCK_DEFAULT_AP_PASS, LOCK_AP_PASS_BUF_LEN - 1U);
        ap_pass[LOCK_AP_PASS_BUF_LEN - 1U] = '\0';
        esp_err_t persist_err = persist_ap_store(LOCK_DEFAULT_AP_SSID, ap_pass);
        if (persist_err != ESP_OK)
        {
            bsp_board_secure_zero(ap_pass, sizeof(ap_pass));
            bsp_board_secure_zero(&store, sizeof(store));
            ESP_LOGE(TAG, "Persist default SoftAP config failed (%s)", esp_err_to_name(persist_err));
            return persist_err;
        }
        ESP_LOGW(TAG, "SoftAP config not found in NVS, persisted defaults (SSID=%s)", LOCK_DEFAULT_AP_SSID);
    }
    else if (store_err != ESP_OK)
    {
        bsp_board_secure_zero(&store, sizeof(store));
        ESP_LOGE(TAG, "SoftAP config read failed (%s)", esp_err_to_name(store_err));
        return store_err;
    }
    else if (store_len == sizeof(store) &&
             store.magic == NET_WIFI_AP_STORE_MAGIC &&
             store.version == NET_WIFI_AP_STORE_VERSION &&
             net_wifi_is_valid_ssid(store.ssid) &&
             net_wifi_is_valid_password(store.password))
    {
        cfg_lock();
        strncpy(s_ap_ssid, store.ssid, LOCK_AP_SSID_BUF_LEN - 1U);
        s_ap_ssid[LOCK_AP_SSID_BUF_LEN - 1U] = '\0';
        cfg_unlock();
        strncpy(ap_pass, store.password, LOCK_AP_PASS_BUF_LEN - 1U);
        ap_pass[LOCK_AP_PASS_BUF_LEN - 1U] = '\0';
        ESP_LOGI(TAG, "Loaded SoftAP config from NVS (SSID=%s)", store.ssid);
    }
    else
    {
        bsp_board_secure_zero(&store, sizeof(store));
        ESP_LOGE(TAG, "Stored SoftAP config is invalid or corrupted");
        return ESP_ERR_INVALID_STATE;
    }
    bsp_board_secure_zero(&store, sizeof(store));

    wifi_config_t wifi_cfg = {
        .ap = {
            .ssid_len = (uint8_t)strlen(s_ap_ssid),
            .channel = LOCK_AP_CHANNEL,
            .max_connection = LOCK_AP_MAX_STA,
            .authmode = WIFI_AUTH_WPA_WPA2_PSK,
        },
    };
    memcpy(wifi_cfg.ap.ssid, s_ap_ssid, strlen(s_ap_ssid));
    memcpy(wifi_cfg.ap.password, ap_pass, strlen(ap_pass));
    bsp_board_secure_zero(ap_pass, sizeof(ap_pass));

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE)
    {
        bsp_board_secure_zero(wifi_cfg.ap.password, sizeof(wifi_cfg.ap.password));
        ESP_LOGE(TAG, "Event loop creation failed (%s)", esp_err_to_name(loop_err));
        return loop_err;
    }

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    if (ap_netif == NULL)
    {
        bsp_board_secure_zero(wifi_cfg.ap.password, sizeof(wifi_cfg.ap.password));
        ESP_LOGE(TAG, "Create default Wi-Fi AP netif failed");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t init_ret = esp_wifi_init(&init_cfg);
    if (init_ret == ESP_OK)
    {
        init_ret = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                       &wifi_event_handler, NULL, &s_evt_inst);
    }
    if (init_ret == ESP_OK)
    {
        init_ret = esp_wifi_set_mode(WIFI_MODE_AP);
    }
    if (init_ret == ESP_OK)
    {
        init_ret = esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg);
    }
    bsp_board_secure_zero(wifi_cfg.ap.password, sizeof(wifi_cfg.ap.password));
    ESP_RETURN_ON_ERROR(init_ret, TAG, "SoftAP setup failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    cfg_lock();
    s_wifi_initialized = true;
    s_ap_running = true;
    cfg_unlock();
    ESP_LOGI(TAG, "SoftAP started (SSID=%s, ch=%d)", s_ap_ssid, LOCK_AP_CHANNEL);

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(ap_netif, &ip_info) == ESP_OK)
    {
        char ip_addr[LOCK_IPV4_STR_LEN] = {0};
        inet_ntoa_r(ip_info.ip.addr, ip_addr, sizeof(ip_addr));
        cfg_lock();
        strncpy(s_ap_ip, ip_addr, LOCK_IPV4_STR_LEN - 1U);
        s_ap_ip[LOCK_IPV4_STR_LEN - 1U] = '\0';
        cfg_unlock();

        char portal_uri[NET_WIFI_PORTAL_URI_LEN];
        snprintf(portal_uri, sizeof(portal_uri), "http://%s", ip_addr);

        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_stop(ap_netif));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_option(
            ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
            portal_uri, strlen(portal_uri)));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(ap_netif));
        ESP_LOGI(TAG, "Captive URI ready (%s)", portal_uri);
    }

    net_dns_config_t dns_cfg = NET_DNS_CONFIG_SINGLE("*", "WIFI_AP_DEF");
    if (net_dns_start(&dns_cfg) == NULL)
    {
        ESP_LOGW(TAG, "Captive DNS failed to start; manual IP navigation remains available");
    }

    return ESP_OK;
}

esp_err_t net_wifi_suspend_ap(void)
{
    if (!s_wifi_initialized)
    {
        return ESP_OK;
    }
    cfg_lock();
    bool running = s_ap_running;
    cfg_unlock();
    if (!running)
    {
        return ESP_OK;
    }

    esp_err_t err = esp_wifi_stop();
    if (err == ESP_OK || err == ESP_ERR_WIFI_NOT_INIT || err == ESP_ERR_WIFI_NOT_STARTED)
    {
        cfg_lock();
        s_ap_running = false;
        cfg_unlock();
        clear_sta_count_and_notify();
        if (err == ESP_OK)
        {
            ESP_LOGI(TAG, "SoftAP suspended for light sleep");
        }
        return ESP_OK;
    }
    ESP_LOGW(TAG, "SoftAP suspend failed: %s", esp_err_to_name(err));
    return err;
}

esp_err_t net_wifi_resume_ap(void)
{
    if (!s_wifi_initialized)
    {
        return ESP_OK;
    }
    cfg_lock();
    bool running = s_ap_running;
    cfg_unlock();
    if (running)
    {
        return ESP_OK;
    }

    esp_err_t err = esp_wifi_start();
    if (err == ESP_OK)
    {
        cfg_lock();
        s_ap_running = true;
        cfg_unlock();
        ESP_LOGI(TAG, "SoftAP resumed after wakeup");
    }
    else
    {
        ESP_LOGW(TAG, "SoftAP resume failed: %s", esp_err_to_name(err));
    }
    return err;
}
