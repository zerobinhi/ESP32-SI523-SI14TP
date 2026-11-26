/**
 * @file net_wifi.h
 * @brief SoftAP Wi-Fi provisioning, NVS credential persistence, and Captive Portal DHCP/DNS bringup.
 */

#ifndef NET_WIFI_H
#define NET_WIFI_H

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Callback invoked whenever SoftAP station count changes.
 */
typedef void (*net_wifi_sta_cb_t)(uint8_t sta_count, void *user_ctx);

/**
 * @brief Initialize network stack, load/save SoftAP credentials, start AP, and launch DNS portal.
 *
 * @param[in] cb       Optional callback notified on station join/leave
 * @param[in] user_ctx User context pointer passed to @p cb
 * @return esp_err_t   ESP_OK on success, or IDF error code on failure
 */
esp_err_t net_wifi_init_softap(net_wifi_sta_cb_t cb, void *user_ctx);

/**
 * @brief Validate ASCII token rules for SSID / AP password.
 */
bool net_wifi_is_valid_token(const char *str, size_t min_len, size_t max_len);

/**
 * @brief Retrieve current SoftAP SSID string safely into caller buffer.
 */
esp_err_t net_wifi_get_ap_ssid(char *out_buf, size_t buf_size);

/**
 * @brief Retrieve current SoftAP IPv4 string safely into caller buffer.
 */
esp_err_t net_wifi_get_ap_ip_str(char *out_buf, size_t buf_size);

/**
 * @brief Validate, persist to NVS, and cache new SoftAP SSID/password (effective after reboot).
 */
esp_err_t net_wifi_save_ap_config(const char *ssid, const char *password);

/**
 * @brief Return number of currently associated Wi-Fi stations.
 */
uint8_t net_wifi_get_sta_count(void);

#ifdef __cplusplus
}
#endif

#endif /* NET_WIFI_H */
