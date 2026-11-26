/**
 * @file net_web_portal.c
 * @brief HTTP Captive Portal & WebSocket JSON controller implementation.
 */

#include "net_web_portal.h"
#include "app_credentials.h"
#include "app_lock_mgr.h"
#include "drv_battery.h"
#include "drv_zw111.h"
#include "lock_config.h"
#include "net_spiffs.h"
#include "net_wifi.h"
#include "svc_power.h"
#include <cJSON.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *TAG = "net_web";

#define NET_WEB_REDIRECT_URI_LEN (9U + LOCK_IPV4_STR_LEN)

static httpd_handle_t s_server = NULL;
static int s_ws_clients[LOCK_WS_MAX_CLIENTS] = {0};
static size_t s_ws_count = 0U;
static SemaphoreHandle_t s_ws_mutex = NULL;

static net_web_ws_count_cb_t s_ws_cb = NULL;
static void *s_ws_ctx = NULL;

static void ws_lock(void)
{
    if (s_ws_mutex != NULL)
    {
        xSemaphoreTake(s_ws_mutex, portMAX_DELAY);
    }
}

static void ws_unlock(void)
{
    if (s_ws_mutex != NULL)
    {
        xSemaphoreGive(s_ws_mutex);
    }
}

static void remove_ws_client_locked(int fd)
{
    for (size_t i = 0; i < s_ws_count; i++)
    {
        if (s_ws_clients[i] == fd)
        {
            s_ws_clients[i] = s_ws_clients[--s_ws_count];
            break;
        }
    }
}

bool net_web_portal_has_clients(void)
{
    ws_lock();
    bool has = (s_ws_count > 0U);
    ws_unlock();
    return has;
}

uint8_t net_web_portal_get_client_count(void)
{
    ws_lock();
    uint8_t count = (uint8_t)s_ws_count;
    ws_unlock();
    return count;
}

static void ws_session_close_cb(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    bool removed = false;
    uint8_t ws_count = 0U;

    ws_lock();
    size_t prev = s_ws_count;
    remove_ws_client_locked(sockfd);
    removed = (s_ws_count != prev);
    ws_count = (uint8_t)s_ws_count;
    ws_unlock();

    if (removed)
    {
        ESP_LOGI(TAG, "Socket closed, evicted WS fd=%d (remaining=%u)", sockfd, ws_count);
        if (s_ws_cb != NULL)
        {
            s_ws_cb(ws_count, s_ws_ctx);
        }
    }
    /* Custom httpd close_fn assumes responsibility for closing the underlying socket FD */
    close(sockfd);
}

static esp_err_t http_404_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    char ip_str[LOCK_IPV4_STR_LEN] = "192.168.4.1";
    (void)net_wifi_get_ap_ip_str(ip_str, sizeof(ip_str));

    char location[NET_WEB_REDIRECT_URI_LEN];
    snprintf(location, sizeof(location), "http://%s/", ip_str);

    ESP_RETURN_ON_ERROR(httpd_resp_set_status(req, "302 Found"), TAG, "Set 302 status failed");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(req, "Location", location), TAG, "Set Location failed");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(req, "Cache-Control", "no-store"), TAG, "Set Cache failed");
    return httpd_resp_send(req, "Redirect to captive portal", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t root_handler(httpd_req_t *req)
{
    return net_spiffs_stream_file(req, LOCK_SPIFFS_INDEX_PATH,
                                  "text/html; charset=utf-8", "no-store", true);
}

static esp_err_t css_handler(httpd_req_t *req)
{
    return net_spiffs_stream_file(req, LOCK_SPIFFS_CSS_PATH,
                                  "text/css; charset=utf-8", "public, max-age=3600", false);
}

static esp_err_t favicon_handler(httpd_req_t *req)
{
    return net_spiffs_stream_file(req, LOCK_SPIFFS_FAVICON_PATH,
                                  "image/x-icon", "public, max-age=86400", false);
}

static esp_err_t ws_send_json_to_fd(int fd, cJSON *json)
{
    ESP_RETURN_ON_FALSE(s_server != NULL && json != NULL, ESP_ERR_INVALID_STATE, TAG, "Invalid WS send");
    char *json_str = cJSON_PrintUnformatted(json);
    ESP_RETURN_ON_FALSE(json_str != NULL, ESP_ERR_NO_MEM, TAG, "cJSON serialize failed");

    httpd_ws_frame_t pkt = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)json_str,
        .len = strlen(json_str),
    };
    esp_err_t ret = httpd_ws_send_frame_async(s_server, fd, &pkt);
    free(json_str);
    return ret;
}

static esp_err_t ws_broadcast_json(cJSON *json)
{
    ESP_RETURN_ON_FALSE(s_server != NULL && json != NULL, ESP_ERR_INVALID_STATE, TAG, "Invalid WS bcast");
    if (!net_web_portal_has_clients())
    {
        return ESP_OK;
    }

    char *json_str = cJSON_PrintUnformatted(json);
    ESP_RETURN_ON_FALSE(json_str != NULL, ESP_ERR_NO_MEM, TAG, "cJSON serialize failed");

    httpd_ws_frame_t pkt = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)json_str,
        .len = strlen(json_str),
    };

    bool removed = false;
    uint8_t ws_count = 0U;

    ws_lock();
    /* Reverse traversal lets swap-with-last removal inspect every remaining client cleanly */
    for (size_t idx = s_ws_count; idx > 0U; idx--)
    {
        size_t i = idx - 1U;
        if (httpd_ws_send_frame_async(s_server, s_ws_clients[i], &pkt) != ESP_OK)
        {
            ESP_LOGW(TAG, "Pruned dead WS client fd=%d", s_ws_clients[i]);
            s_ws_clients[i] = s_ws_clients[--s_ws_count];
            removed = true;
        }
    }
    ws_count = (uint8_t)s_ws_count;
    ws_unlock();

    if (removed && s_ws_cb != NULL)
    {
        s_ws_cb(ws_count, s_ws_ctx);
    }

    free(json_str);
    return ESP_OK;
}

static cJSON *build_cards_array(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL)
    {
        return NULL;
    }
    app_card_record_t cards[LOCK_MAX_CARDS];
    size_t cnt = app_cred_get_cards_snapshot(cards, LOCK_MAX_CARDS);
    for (size_t i = 0; i < cnt; i++)
    {
        char id_hex[LOCK_CARD_HEX_BUF_LEN] = {0};
        if (app_cred_format_card_hex(&cards[i], id_hex, sizeof(id_hex)) != ESP_OK)
        {
            continue;
        }
        cJSON *item = cJSON_CreateObject();
        if (item == NULL)
        {
            continue;
        }
        cJSON_AddStringToObject(item, "cardId", id_hex);
        cJSON_AddStringToObject(item, "cardHex", id_hex);
        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

static cJSON *build_fingers_array(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL)
    {
        return NULL;
    }
    uint8_t ids[DRV_ZW111_MAX_FINGERS];
    size_t cnt = app_lock_mgr_get_finger_ids_snapshot(ids, DRV_ZW111_MAX_FINGERS);
    for (size_t i = 0; i < cnt; i++)
    {
        cJSON *item = cJSON_CreateObject();
        if (item == NULL)
        {
            continue;
        }
        cJSON_AddNumberToObject(item, "templateId", ids[i]);
        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

static cJSON *build_init_data_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *cards = build_cards_array();
    cJSON *fingers = build_fingers_array();
    if (root == NULL || cards == NULL || fingers == NULL)
    {
        cJSON_Delete(root);
        cJSON_Delete(cards);
        cJSON_Delete(fingers);
        return NULL;
    }

    char pwd[LOCK_PASSCODE_BUF_LEN] = {0};
    char ssid[LOCK_AP_SSID_BUF_LEN] = {0};
    (void)app_cred_get_passcode(pwd, sizeof(pwd));
    (void)net_wifi_get_ap_ssid(ssid, sizeof(ssid));

    cJSON_AddStringToObject(root, "type", "init_data");
    cJSON_AddStringToObject(root, "version", CONFIG_APP_PROJECT_VER);
    cJSON_AddStringToObject(root, "password", pwd);
    cJSON_AddStringToObject(root, "wifiSsid", ssid);
    cJSON_AddNumberToObject(root, "batteryMv", drv_battery_get_mv());
    cJSON_AddNumberToObject(root, "batteryLevel", (double)drv_battery_get_level());
    cJSON_AddNumberToObject(root, "maxCards", LOCK_MAX_CARDS);
    cJSON_AddNumberToObject(root, "maxFingers", DRV_ZW111_MAX_FINGERS);
    cJSON_AddNumberToObject(root, "lockedSec", (double)app_lock_mgr_get_lockout_remain_sec());
    cJSON_AddItemToObject(root, "fingers", fingers);
    cJSON_AddItemToObject(root, "cards", cards);
    return root;
}

static void push_card_list(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = build_cards_array();
    if (root == NULL || arr == NULL)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return;
    }
    cJSON_AddStringToObject(root, "type", "card_list");
    cJSON_AddItemToObject(root, "data", arr);
    (void)ws_broadcast_json(root);
    cJSON_Delete(root);
}

static void push_fingerprint_list(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = build_fingers_array();
    if (root == NULL || arr == NULL)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return;
    }
    cJSON_AddStringToObject(root, "type", "fingerprint_list");
    cJSON_AddItemToObject(root, "data", arr);
    (void)ws_broadcast_json(root);
    cJSON_Delete(root);
}

static void push_operation_result(const char *msg, bool ok)
{
    if (msg == NULL)
    {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL)
    {
        return;
    }
    cJSON_AddStringToObject(root, "type", "operation_result");
    cJSON_AddStringToObject(root, "message", msg);
    cJSON_AddBoolToObject(root, "result", ok);
    (void)ws_broadcast_json(root);
    cJSON_Delete(root);
}

static void push_battery_status(int voltage_mv, uint8_t level)
{
    if (!net_web_portal_has_clients())
    {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL)
    {
        return;
    }
    cJSON_AddStringToObject(root, "type", "battery");
    cJSON_AddNumberToObject(root, "mv", voltage_mv);
    cJSON_AddNumberToObject(root, "level", level);
    (void)ws_broadcast_json(root);
    cJSON_Delete(root);
}

static void push_init_data(void)
{
    cJSON *root = build_init_data_json();
    if (root != NULL)
    {
        (void)ws_broadcast_json(root);
        cJSON_Delete(root);
    }
}

void net_web_portal_on_lock_event(const app_lock_net_evt_t *evt, void *user_ctx)
{
    (void)user_ctx;
    if (evt == NULL)
    {
        return;
    }
    switch (evt->type)
    {
    case APP_LOCK_NET_EVT_OP_RESULT:
        push_operation_result(evt->message, evt->success);
        break;
    case APP_LOCK_NET_EVT_CARD_LIST:
        push_card_list();
        break;
    case APP_LOCK_NET_EVT_FINGER_LIST:
        push_fingerprint_list();
        break;
    case APP_LOCK_NET_EVT_BATTERY:
        push_battery_status(evt->battery_mv, evt->battery_level);
        break;
    }
}

static esp_err_t ws_post_handshake_cb(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    bool rejected = false;
    uint8_t ws_count = 0U;

    svc_power_touch_activity();

    ws_lock();
    bool found = false;
    for (size_t i = 0; i < s_ws_count; i++)
    {
        if (s_ws_clients[i] == fd)
        {
            found = true;
            break;
        }
    }
    if (!found)
    {
        if (s_ws_count < LOCK_WS_MAX_CLIENTS)
        {
            s_ws_clients[s_ws_count++] = fd;
            ESP_LOGI(TAG, "WS client joined (fd=%d, total=%zu)", fd, s_ws_count);
        }
        else
        {
            rejected = true;
        }
    }
    ws_count = (uint8_t)s_ws_count;
    ws_unlock();

    if (rejected)
    {
        ESP_LOGW(TAG, "WS client cap reached, rejecting fd=%d", fd);
        return ESP_FAIL;
    }

    if (s_ws_cb != NULL)
    {
        s_ws_cb(ws_count, s_ws_ctx);
    }

    cJSON *init_json = build_init_data_json();
    if (init_json != NULL)
    {
        esp_err_t send_err = ws_send_json_to_fd(fd, init_json);
        if (send_err != ESP_OK)
        {
            ESP_LOGW(TAG, "Initial WS sync failed (fd=%d, %s)", fd, esp_err_to_name(send_err));
        }
        cJSON_Delete(init_json);
    }
    return ESP_OK;
}

static void handle_ws_command(const char *cmd)
{
    svc_power_touch_activity();

    if (strcmp(cmd, "remote_unlock") == 0)
    {
        (void)app_lock_mgr_remote_unlock();
    }
    else if (strcmp(cmd, "add_card") == 0)
    {
        (void)app_lock_mgr_start_add_card();
    }
    else if (strcmp(cmd, "cancel_add_card") == 0)
    {
        app_lock_mgr_cancel_add_card();
    }
    else if (strncmp(cmd, "delete_card:", 12) == 0)
    {
        const char *arg = cmd + 12;
        app_card_record_t rec = {0};
        if (app_cred_parse_card_hex(arg, &rec) == ESP_OK)
        {
            (void)app_lock_mgr_delete_card(rec.uid, rec.uid_len);
            return;
        }

        char *endptr = NULL;
        uint64_t legacy_id = strtoull(arg, &endptr, 10);
        if (*arg == '\0' || endptr == arg || *endptr != '\0')
        {
            ESP_LOGW(TAG, "Invalid delete_card arg (%s)", cmd);
            push_operation_result("card_deleted", false);
            return;
        }
        (void)app_lock_mgr_delete_card_legacy(legacy_id);
    }
    else if (strcmp(cmd, "clear_cards") == 0)
    {
        (void)app_lock_mgr_clear_cards();
    }
    else if (strcmp(cmd, "refresh_cards") == 0)
    {
        push_card_list();
    }
    else if (strcmp(cmd, "add_fingerprint") == 0)
    {
        (void)app_lock_mgr_start_enroll_finger();
    }
    else if (strcmp(cmd, "cancel_add_fingerprint") == 0)
    {
        (void)app_lock_mgr_cancel_enroll_finger();
    }
    else if (strncmp(cmd, "delete_fingerprint:", 19) == 0)
    {
        const char *arg = cmd + 19;
        char *endptr = NULL;
        unsigned long id = strtoul(arg, &endptr, 10);
        if (*arg == '\0' || endptr == arg || *endptr != '\0' || id >= DRV_ZW111_MAX_FINGERS)
        {
            ESP_LOGW(TAG, "Invalid delete_fingerprint arg (%s)", cmd);
            push_operation_result("fingerprint_deleted", false);
            return;
        }
        (void)app_lock_mgr_delete_finger((uint8_t)id);
    }
    else if (strcmp(cmd, "clear_fingerprints") == 0)
    {
        (void)app_lock_mgr_clear_fingers();
    }
    else if (strcmp(cmd, "refresh_fingerprints") == 0)
    {
        push_fingerprint_list();
    }
    else if (strncmp(cmd, "save_settings:", 14) == 0)
    {
        const char *p = cmd + 14;
        const char *c1 = strchr(p, ',');
        const char *c2 = (c1 != NULL) ? strchr(c1 + 1, ',') : NULL;
        if (c1 == NULL || c2 == NULL || strchr(c2 + 1, ',') != NULL)
        {
            push_operation_result("settings_saved", false);
            return;
        }

        char ssid[LOCK_AP_SSID_BUF_LEN] = {0};
        char wifi_pass[LOCK_AP_PASS_BUF_LEN] = {0};
        char passcode[LOCK_PASSCODE_BUF_LEN] = {0};

        size_t ssid_len = (size_t)(c1 - p);
        size_t pass_len = (size_t)(c2 - (c1 + 1));
        size_t code_len = strlen(c2 + 1);
        if (ssid_len > LOCK_AP_MAX_SSID_LEN ||
            pass_len > LOCK_AP_MAX_PASS_LEN ||
            code_len != LOCK_PASSCODE_LEN)
        {
            push_operation_result("settings_saved", false);
            return;
        }

        memcpy(ssid, p, ssid_len);
        memcpy(wifi_pass, c1 + 1, pass_len);
        memcpy(passcode, c2 + 1, code_len);

        if (!net_wifi_is_valid_token(ssid, 1U, LOCK_AP_MAX_SSID_LEN) ||
            !net_wifi_is_valid_token(wifi_pass, LOCK_AP_MIN_PASS_LEN, LOCK_AP_MAX_PASS_LEN) ||
            !app_cred_is_valid_passcode(passcode))
        {
            push_operation_result("settings_saved", false);
            return;
        }

        char prev_passcode[LOCK_PASSCODE_BUF_LEN] = {0};
        (void)app_cred_get_passcode(prev_passcode, sizeof(prev_passcode));

        esp_err_t e1 = app_cred_set_passcode(passcode);
        esp_err_t e2 = (e1 == ESP_OK) ? net_wifi_save_ap_config(ssid, wifi_pass) : ESP_FAIL;
        if (e1 == ESP_OK && e2 != ESP_OK && app_cred_is_valid_passcode(prev_passcode))
        {
            (void)app_cred_set_passcode(prev_passcode);
        }
        bool ok = (e1 == ESP_OK && e2 == ESP_OK);
        app_lock_mgr_notify_settings_saved(ok);
        push_operation_result("settings_saved", ok);
        if (ok)
        {
            push_init_data();
        }
    }
    else
    {
        ESP_LOGW(TAG, "Unknown WS cmd (%s)", cmd);
        push_operation_result("unknown_command", false);
    }
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    httpd_ws_frame_t pkt = {0};
    char rx_buf[LOCK_WS_RECV_BUFFER_SIZE] = {0};
    pkt.payload = (uint8_t *)rx_buf;

    ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(req, &pkt, 0), TAG, "WS header recv failed");
    if (pkt.len >= LOCK_WS_RECV_BUFFER_SIZE)
    {
        ESP_LOGW(TAG, "WS frame exceeds limit (%zu >= %u)", pkt.len, LOCK_WS_RECV_BUFFER_SIZE);
        return ESP_ERR_INVALID_SIZE;
    }

    if (pkt.len > 0U)
    {
        ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(req, &pkt, pkt.len), TAG, "WS payload recv failed");
        rx_buf[pkt.len] = '\0';
    }

    if (pkt.type == HTTPD_WS_TYPE_PING)
    {
        pkt.type = HTTPD_WS_TYPE_PONG;
        return httpd_ws_send_frame(req, &pkt);
    }
    if (pkt.type == HTTPD_WS_TYPE_PONG)
    {
        return ESP_OK;
    }
    if (pkt.type == HTTPD_WS_TYPE_CLOSE)
    {
        int fd = httpd_req_to_sockfd(req);
        ws_lock();
        remove_ws_client_locked(fd);
        uint8_t ws_count = (uint8_t)s_ws_count;
        ws_unlock();
        if (s_ws_cb != NULL)
        {
            s_ws_cb(ws_count, s_ws_ctx);
        }
        ESP_LOGI(TAG, "WS client closed (fd=%d)", fd);
        return ESP_OK;
    }

    if (pkt.type == HTTPD_WS_TYPE_TEXT && pkt.len > 0U)
    {
        ESP_LOGI(TAG, "WS cmd [%zu]: %s", pkt.len, rx_buf);
        handle_ws_command(rx_buf);
    }
    return ESP_OK;
}

esp_err_t net_web_portal_start(net_web_ws_count_cb_t cb, void *user_ctx)
{
    if (s_server != NULL)
    {
        return ESP_OK;
    }

    s_ws_cb = cb;
    s_ws_ctx = user_ctx;

    if (s_ws_mutex == NULL)
    {
        s_ws_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_ws_mutex != NULL, ESP_ERR_NO_MEM, TAG, "WS mutex alloc failed");
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = LOCK_TASK_STACK_HTTPD;
    cfg.max_open_sockets = LOCK_HTTP_MAX_SOCKETS;
    cfg.lru_purge_enable = true;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.close_fn = ws_session_close_cb;

    esp_err_t ret = httpd_start(&s_server, &cfg);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "httpd_start failed (%s)", esp_err_to_name(ret));
        (void)net_web_portal_stop();
        return ret;
    }

    static const httpd_uri_t uris[] = {
        {.uri = "/",            .method = HTTP_GET, .handler = root_handler},
        {.uri = "/style.css",   .method = HTTP_GET, .handler = css_handler},
        {.uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler},
        {.uri = "/ws",          .method = HTTP_GET, .handler = ws_handler,
         .is_websocket = true,  .ws_post_handshake_cb = ws_post_handshake_cb},
    };

    ESP_GOTO_ON_ERROR(httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, http_404_handler),
                      cleanup, TAG, "Register 404 handler failed");
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
    {
        ESP_GOTO_ON_ERROR(httpd_register_uri_handler(s_server, &uris[i]),
                          cleanup, TAG, "Register URI '%s' failed", uris[i].uri);
    }

    ESP_LOGI(TAG, "Web management portal started");
    return ESP_OK;

cleanup:
    (void)net_web_portal_stop();
    return ret;
}

esp_err_t net_web_portal_stop(void)
{
    esp_err_t ret = ESP_OK;
    if (s_server != NULL)
    {
        ret = httpd_stop(s_server);
        s_server = NULL;
    }
    if (s_ws_mutex != NULL)
    {
        ws_lock();
        s_ws_count = 0U;
        ws_unlock();
        vSemaphoreDelete(s_ws_mutex);
        s_ws_mutex = NULL;
    }
    s_ws_cb = NULL;
    s_ws_ctx = NULL;
    return ret;
}
