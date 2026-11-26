/**
 * @file svc_storage.h
 * @brief Non-Volatile Storage (NVS) service layer wrapping partition init,
 *        namespace handle lifecycle, and atomic typed KV/blob persistence.
 */

#ifndef SVC_STORAGE_H
#define SVC_STORAGE_H

#include <esp_err.h>
#include <nvs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize default NVS flash partition (auto-erases once on page/version mismatch).
 * @return esp_err_t ESP_OK on success, or error from nvs_flash_init/erase
 */
esp_err_t svc_storage_init(void);

/**
 * @brief Deinitialize default NVS partition.
 * @return esp_err_t ESP_OK on success, or nvs_flash_deinit() error
 */
esp_err_t svc_storage_deinit(void);

/** @brief Store a uint8_t value and commit to NVS. */
esp_err_t svc_storage_set_u8(const char *part_name, const char *ns_name, const char *key, uint8_t value);
/** @brief Read a uint8_t value from NVS. */
esp_err_t svc_storage_get_u8(const char *part_name, const char *ns_name, const char *key, uint8_t *out_value);

/** @brief Store a uint16_t value and commit to NVS. */
esp_err_t svc_storage_set_u16(const char *part_name, const char *ns_name, const char *key, uint16_t value);
/** @brief Read a uint16_t value from NVS. */
esp_err_t svc_storage_get_u16(const char *part_name, const char *ns_name, const char *key, uint16_t *out_value);

/** @brief Store a uint32_t value and commit to NVS. */
esp_err_t svc_storage_set_u32(const char *part_name, const char *ns_name, const char *key, uint32_t value);
/** @brief Read a uint32_t value from NVS. */
esp_err_t svc_storage_get_u32(const char *part_name, const char *ns_name, const char *key, uint32_t *out_value);

/** @brief Store a uint64_t value and commit to NVS. */
esp_err_t svc_storage_set_u64(const char *part_name, const char *ns_name, const char *key, uint64_t value);
/** @brief Read a uint64_t value from NVS. */
esp_err_t svc_storage_get_u64(const char *part_name, const char *ns_name, const char *key, uint64_t *out_value);

/** @brief Store an int32_t value and commit to NVS. */
esp_err_t svc_storage_set_i32(const char *part_name, const char *ns_name, const char *key, int32_t value);
/** @brief Read an int32_t value from NVS. */
esp_err_t svc_storage_get_i32(const char *part_name, const char *ns_name, const char *key, int32_t *out_value);

/**
 * @brief Store a NUL-terminated string and commit to NVS.
 * @param[in] part_name Partition name (NULL for default "nvs")
 * @param[in] ns_name   Namespace name (must not be NULL)
 * @param[in] key       Key name (must not be NULL)
 * @param[in] value     String value (must not be NULL)
 * @return esp_err_t    ESP_OK on success
 */
esp_err_t svc_storage_set_str(const char *part_name, const char *ns_name, const char *key, const char *value);

/**
 * @brief Read a NUL-terminated string from NVS.
 * @param[in]     part_name Partition name (NULL for default "nvs")
 * @param[in]     ns_name   Namespace name
 * @param[in]     key       Key name
 * @param[out]    out_buf   Output buffer
 * @param[in,out] buf_len   In: buffer byte size; Out: required/read byte length
 * @return esp_err_t        ESP_OK on success, ESP_ERR_NVS_NOT_FOUND if absent
 */
esp_err_t svc_storage_get_str(const char *part_name, const char *ns_name, const char *key, char *out_buf, size_t *buf_len);

/**
 * @brief Store a binary blob and commit to NVS.
 */
esp_err_t svc_storage_set_blob(const char *part_name, const char *ns_name, const char *key, const void *value, size_t value_size);

/**
 * @brief Read a binary blob from NVS.
 */
esp_err_t svc_storage_get_blob(const char *part_name, const char *ns_name, const char *key, void *out_buf, size_t *buf_size);

/**
 * @brief Erase one key from an NVS namespace and commit.
 */
esp_err_t svc_storage_erase_key(const char *part_name, const char *ns_name, const char *key);

/**
 * @brief Erase all keys inside an NVS namespace and commit.
 */
esp_err_t svc_storage_erase_namespace(const char *part_name, const char *ns_name);

/**
 * @brief Erase an entire NVS flash partition (factory reset).
 */
esp_err_t svc_storage_erase_partition(const char *part_name);

/**
 * @brief Check whether a key exists in the specified namespace.
 */
bool svc_storage_key_exists(const char *part_name, const char *ns_name, const char *key);

/**
 * @brief Retrieve entry usage statistics for an NVS partition.
 */
esp_err_t svc_storage_get_stats(const char *part_name, nvs_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* SVC_STORAGE_H */
