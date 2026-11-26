/**
 * @file net_spiffs.c
 * @brief SPIFFS partition mounting and HTTP asset streaming implementation.
 */

#include "net_spiffs.h"
#include "lock_config.h"
#include <esp_check.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <stdio.h>
#include <sys/stat.h>

static const char *TAG = "net_spiffs";

esp_err_t net_spiffs_init(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = LOCK_SPIFFS_BASE_PATH,
        .partition_label = NULL,
        .max_files = LOCK_SPIFFS_MAX_FILES,
        .format_if_mount_failed = true,
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "SPIFFS register failed: %s", esp_err_to_name(ret));
        return ret;
    }

    struct stat st;
    if (stat(LOCK_SPIFFS_INDEX_PATH, &st) != 0)
    {
        ESP_LOGE(TAG, "Portal asset missing: %s", LOCK_SPIFFS_INDEX_PATH);
        return ESP_ERR_NOT_FOUND;
    }
    if (st.st_size <= 0 || (size_t)st.st_size >= LOCK_INDEX_HTML_MAX_SIZE)
    {
        ESP_LOGE(TAG, "Portal index.html size invalid (%ld bytes)", (long)st.st_size);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t total = 0;
    size_t used = 0;
    if (esp_spiffs_info(NULL, &total, &used) == ESP_OK)
    {
        ESP_LOGI(TAG, "SPIFFS ready (%zu/%zu B used, index.html=%ld B)",
                 used, total, (long)st.st_size);
    }
    return ESP_OK;
}

esp_err_t net_spiffs_stream_file(httpd_req_t *req, const char *path,
                                 const char *content_type, const char *cache_control,
                                 bool close_conn)
{
    ESP_RETURN_ON_FALSE(req != NULL && path != NULL && content_type != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid stream arg");

    struct stat st;
    if (stat(path, &st) != 0)
    {
        ESP_LOGW(TAG, "Asset not found: %s", path);
        return httpd_resp_send_404(req);
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        ESP_LOGE(TAG, "Open asset failed: %s", path);
        return httpd_resp_send_500(req);
    }

    esp_err_t err = httpd_resp_set_type(req, content_type);
    if (err == ESP_OK && cache_control != NULL)
    {
        err = httpd_resp_set_hdr(req, "Cache-Control", cache_control);
    }
    if (err == ESP_OK && close_conn)
    {
        err = httpd_resp_set_hdr(req, "Connection", "close");
    }
    if (err != ESP_OK)
    {
        fclose(fp);
        ESP_LOGE(TAG, "Failed setting headers for %s: %s", path, esp_err_to_name(err));
        return err;
    }

    char chunk[LOCK_HTTP_STREAM_CHUNK_SIZE];
    size_t n = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0U)
    {
        err = httpd_resp_send_chunk(req, chunk, (ssize_t)n);
        if (err != ESP_OK)
        {
            fclose(fp);
            ESP_LOGW(TAG, "Send chunk failed for %s: %s", path, esp_err_to_name(err));
            return err;
        }
    }

    fclose(fp);
    return httpd_resp_send_chunk(req, NULL, 0);
}
