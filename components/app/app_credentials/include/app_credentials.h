/**
 * @file app_credentials.h
 * @brief Thread-safe credential repository for keypad passcodes and RFID card UIDs.
 */

#ifndef APP_CREDENTIALS_H
#define APP_CREDENTIALS_H

#include "lock_config.h"
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Normalized ISO14443A RFID card UID record (12 bytes aligned for flash storage).
 */
typedef struct
{
    uint8_t uid_len;                    /**< Valid byte count (4, 7, or 10) */
    uint8_t uid[LOCK_CARD_UID_MAX_LEN]; /**< Big-endian UID bytes; trailing bytes zeroed */
    uint8_t reserved;                   /**< Alignment padding (always zero) */
} app_card_record_t;

typedef enum
{
    APP_CRED_ADD_OK = 0,
    APP_CRED_ADD_EXISTS,
    APP_CRED_ADD_FULL,
    APP_CRED_ADD_ERR,
} app_cred_add_res_t;

/**
 * @brief Initialize credential mutex and load passcode and RFID card table from NVS.
 *
 * @return esp_err_t ESP_OK on success, or ESP_ERR_NO_MEM on mutex allocation failure.
 */
esp_err_t app_cred_init(void);

/**
 * @brief Release credential repository mutex and scrub sensitive RAM state.
 */
esp_err_t app_cred_deinit(void);

/**
 * @brief Validate whether @p passcode is exactly LOCK_PASSCODE_LEN ASCII digits ('0'..'9').
 */
bool app_cred_is_valid_passcode(const char *passcode);

/**
 * @brief Verify @p candidate passcode against the stored passcode (thread-safe).
 */
bool app_cred_verify_passcode(const char *candidate);

/**
 * @brief Copy current passcode into caller buffer (thread-safe).
 */
esp_err_t app_cred_get_passcode(char *out_buf, size_t buf_size);

/**
 * @brief Validate, persist to NVS, and update active passcode atomically.
 *
 * NVS write occurs before updating active RAM state so both never diverge on flash failure.
 */
esp_err_t app_cred_set_passcode(const char *new_passcode);

/**
 * @brief Validate whether (@p uid, @p uid_len) represents a valid 4/7/10-byte ISO14443A UID.
 */
bool app_cred_is_valid_card_uid(const uint8_t *uid, uint8_t uid_len);

/**
 * @brief Format an RFID card record as an exact uppercase hexadecimal string.
 *
 * @param[in]  rec      Card record.
 * @param[out] out_hex  Destination string buffer (recommended size LOCK_CARD_HEX_BUF_LEN).
 * @param[in]  out_size Size of @p out_hex.
 */
esp_err_t app_cred_format_card_hex(const app_card_record_t *rec, char *out_hex, size_t out_size);

/**
 * @brief Parse an uppercase/lowercase hexadecimal UID string (8, 14, or 20 hex chars) into @p out_rec.
 */
esp_err_t app_cred_parse_card_hex(const char *hex_str, app_card_record_t *out_rec);

/**
 * @brief Check whether (@p uid, @p uid_len) is registered in the authorized RFID card list.
 */
bool app_cred_verify_card(const uint8_t *uid, uint8_t uid_len);

/**
 * @brief Add a new RFID card UID and persist updated atomic store to NVS.
 */
app_cred_add_res_t app_cred_add_card(const uint8_t *uid, uint8_t uid_len);

/**
 * @brief Remove (@p uid, @p uid_len) from authorized cards and persist to NVS.
 *
 * @param[in]  uid     Raw UID bytes.
 * @param[in]  uid_len Byte count (4, 7, or 10).
 * @param[out] out_err Optional error output (ESP_ERR_NOT_FOUND if absent, or NVS failure).
 * @return true if removed and saved; false if not found or NVS commit failed.
 */
bool app_cred_delete_card(const uint8_t *uid, uint8_t uid_len, esp_err_t *out_err);

/**
 * @brief Remove a registered card matching legacy uint64 big-endian decimal ID fallback.
 */
bool app_cred_delete_card_legacy_u64(uint64_t legacy_id, esp_err_t *out_err);

/**
 * @brief Remove all authorized RFID cards from RAM and NVS.
 */
esp_err_t app_cred_clear_cards(void);

/**
 * @brief Return number of currently enrolled RFID cards.
 */
uint8_t app_cred_get_card_count(void);

/**
 * @brief Copy enrolled RFID card records into caller buffer.
 */
size_t app_cred_get_cards_snapshot(app_card_record_t *out_records, size_t max_count);

#ifdef __cplusplus
}
#endif

#endif /* APP_CREDENTIALS_H */
