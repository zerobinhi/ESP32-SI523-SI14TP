/**
 * @file net_spiffs.h
 * @brief SPIFFS filesystem mount and chunked HTTP static asset streamer.
 */

#ifndef NET_SPIFFS_H
#define NET_SPIFFS_H

#include <esp_err.h>
#include <esp_http_server.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Mount SPIFFS partition and validate web portal assets exist.
 *
 * Unlike permanent RAM caching, streaming from SPIFFS avoids holding ~31KB of
 * index.html continuously in internal heap.
 *
 * @return esp_err_t ESP_OK on success, or mount/validation error code
 */
esp_err_t net_spiffs_init(void);

/**
 * @brief Stream a SPIFFS file cleanly over HTTP chunked response using bounded stack buffer.
 *
 * @param[in] req           HTTP server request handle
 * @param[in] path          Full VFS path (e.g. LOCK_SPIFFS_INDEX_PATH)
 * @param[in] content_type  MIME Content-Type header string
 * @param[in] cache_control Optional Cache-Control header value (or NULL)
 * @param[in] close_conn    true to append "Connection: close" header
 * @return esp_err_t        ESP_OK on completion
 */
esp_err_t net_spiffs_stream_file(httpd_req_t *req, const char *path,
                                 const char *content_type, const char *cache_control,
                                 bool close_conn);

#ifdef __cplusplus
}
#endif

#endif /* NET_SPIFFS_H */
