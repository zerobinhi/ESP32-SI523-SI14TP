/**
 * @file net_web_portal.h
 * @brief HTTP asset server and WebSocket management API for Smart Lock Captive Portal.
 */

#ifndef NET_WEB_PORTAL_H
#define NET_WEB_PORTAL_H

#include "app_lock_mgr.h"
#include <esp_err.h>
#include <esp_http_server.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Callback invoked whenever connected WebSocket client count changes.
 */
typedef void (*net_web_ws_count_cb_t)(uint8_t ws_clients, void *user_ctx);

/**
 * @brief Start HTTP server, static SPIFFS routes, Captive 404 redirect, and /ws endpoint.
 *
 * @param[in] cb       Optional callback when WebSocket client count changes
 * @param[in] user_ctx Opaque user pointer forwarded to @p cb
 * @return esp_err_t   ESP_OK on success, or ESP_ERR_NO_MEM / HTTPD error with rollback
 */
esp_err_t net_web_portal_start(net_web_ws_count_cb_t cb, void *user_ctx);

/**
 * @brief Stop HTTP server and release WebSocket client tracking resources.
 */
esp_err_t net_web_portal_stop(void);

/**
 * @brief Return true if one or more WebSocket clients are currently connected.
 */
bool net_web_portal_has_clients(void);

/**
 * @brief Return active connected WebSocket client count.
 */
uint8_t net_web_portal_get_client_count(void);

/**
 * @brief Trigger graceful close of all active WebSocket client sessions before SoftAP suspend.
 */
void net_web_portal_disconnect_all(void);

/**
 * @brief Forward business/sensor domain notifications from app_lock_mgr to WebSocket clients.
 */
void net_web_portal_on_lock_event(const app_lock_net_evt_t *evt, void *user_ctx);

#ifdef __cplusplus
}
#endif

#endif /* NET_WEB_PORTAL_H */
