/**
 * @file lock_config.h
 * @brief Unified compile-time configuration layer backed by Kconfig defaults.
 *
 * All hardware pinouts, bus timeouts, protocol capacities, security limits,
 * NVS keys, and FreeRTOS task sizing live here so lower drivers and upper
 * services share a single contract with zero magic numbers or upward coupling.
 */

#ifndef LOCK_CONFIG_H
#define LOCK_CONFIG_H

#include "sdkconfig.h"

#ifdef CONFIG_LOCK_I2C_PORT
#define LOCK_HAS_LOCK_KCONFIG 1
#endif

/* ---------------- Fallback guards for standalone static analysis ---------------- */
#ifndef CONFIG_LOCK_I2C_PORT
#define CONFIG_LOCK_I2C_PORT 0
#endif
#ifndef CONFIG_LOCK_I2C_SCL_GPIO
#define CONFIG_LOCK_I2C_SCL_GPIO 7
#endif
#ifndef CONFIG_LOCK_I2C_SDA_GPIO
#define CONFIG_LOCK_I2C_SDA_GPIO 6
#endif
#ifndef CONFIG_LOCK_I2C_FREQ_HZ
#define CONFIG_LOCK_I2C_FREQ_HZ 400000
#endif
#ifndef CONFIG_LOCK_I2C_TIMEOUT_MS
#define CONFIG_LOCK_I2C_TIMEOUT_MS 300
#endif
#ifndef CONFIG_LOCK_SI523_I2C_ADDR
#define CONFIG_LOCK_SI523_I2C_ADDR 0x28
#endif
#ifndef CONFIG_LOCK_OLED_I2C_ADDR
#define CONFIG_LOCK_OLED_I2C_ADDR 0x3C
#endif
#ifndef CONFIG_LOCK_SI14TP_I2C_ADDR
#define CONFIG_LOCK_SI14TP_I2C_ADDR 0x68
#endif
#ifndef CONFIG_LOCK_SI523_RST_GPIO
#define CONFIG_LOCK_SI523_RST_GPIO 10
#endif
#ifndef CONFIG_LOCK_SI523_INT_GPIO
#define CONFIG_LOCK_SI523_INT_GPIO 0
#endif
#ifndef CONFIG_LOCK_SI14TP_IIC_EN_GPIO
#define CONFIG_LOCK_SI14TP_IIC_EN_GPIO 21
#endif
#ifndef CONFIG_LOCK_SI14TP_RST_GPIO
#define CONFIG_LOCK_SI14TP_RST_GPIO 19
#endif
#ifndef CONFIG_LOCK_SI14TP_INT_GPIO
#define CONFIG_LOCK_SI14TP_INT_GPIO 3
#endif
#ifndef CONFIG_LOCK_ZW111_UART_PORT
#define CONFIG_LOCK_ZW111_UART_PORT 1
#endif
#ifndef CONFIG_LOCK_ZW111_UART_RX_GPIO
#define CONFIG_LOCK_ZW111_UART_RX_GPIO 22
#endif
#ifndef CONFIG_LOCK_ZW111_UART_TX_GPIO
#define CONFIG_LOCK_ZW111_UART_TX_GPIO 23
#endif
#ifndef CONFIG_LOCK_ZW111_CTL_GPIO
#define CONFIG_LOCK_ZW111_CTL_GPIO 20
#endif
#ifndef CONFIG_LOCK_ZW111_INT_GPIO
#define CONFIG_LOCK_ZW111_INT_GPIO 2
#endif
#ifndef CONFIG_LOCK_BUZZER_CTL_GPIO
#define CONFIG_LOCK_BUZZER_CTL_GPIO 18
#endif
#ifndef CONFIG_LOCK_ACTUATOR_GPIO
#define CONFIG_LOCK_ACTUATOR_GPIO 11
#endif
#ifndef CONFIG_LOCK_MAX_CARDS
#define CONFIG_LOCK_MAX_CARDS 32
#endif
#ifndef CONFIG_LOCK_DEFAULT_PASSCODE
#define CONFIG_LOCK_DEFAULT_PASSCODE "123456"
#endif
#ifndef CONFIG_LOCK_UNLOCK_HOLD_MS
#define CONFIG_LOCK_UNLOCK_HOLD_MS 1000
#endif
#ifndef CONFIG_LOCK_IDLE_SLEEP_SEC
#define CONFIG_LOCK_IDLE_SLEEP_SEC 120
#endif
#if !defined(LOCK_HAS_LOCK_KCONFIG) && !defined(CONFIG_LOCK_WIFI_STOP_ON_SLEEP)
#define CONFIG_LOCK_WIFI_STOP_ON_SLEEP 1
#endif
#ifndef CONFIG_LOCK_DEFAULT_AP_SSID
#define CONFIG_LOCK_DEFAULT_AP_SSID "ESP32SmartLock"
#endif
#ifndef CONFIG_LOCK_DEFAULT_AP_PASS
#define CONFIG_LOCK_DEFAULT_AP_PASS "12345678"
#endif
#ifndef CONFIG_LOCK_AP_CHANNEL
#define CONFIG_LOCK_AP_CHANNEL 6
#endif
#ifndef CONFIG_LOCK_AP_MAX_STA
#define CONFIG_LOCK_AP_MAX_STA 5
#endif
#ifndef CONFIG_APP_PROJECT_VER
#define CONFIG_APP_PROJECT_VER "2.0.0"
#endif

/* ---------------- Shared I2C Bus & Peripheral Addresses ---------------- */
#define LOCK_I2C_PORT                 CONFIG_LOCK_I2C_PORT
#define LOCK_I2C_SCL_PIN              CONFIG_LOCK_I2C_SCL_GPIO
#define LOCK_I2C_SDA_PIN              CONFIG_LOCK_I2C_SDA_GPIO
#define LOCK_I2C_FREQ_HZ              CONFIG_LOCK_I2C_FREQ_HZ
#define LOCK_I2C_TIMEOUT_MS           CONFIG_LOCK_I2C_TIMEOUT_MS
#define LOCK_I2C_GLITCH_FILTER_CNT    7

#define LOCK_SI523_I2C_ADDR           CONFIG_LOCK_SI523_I2C_ADDR
#define LOCK_OLED_I2C_ADDR            CONFIG_LOCK_OLED_I2C_ADDR
#define LOCK_SI14TP_I2C_ADDR          CONFIG_LOCK_SI14TP_I2C_ADDR
#define LOCK_SI14TP_I2C_FREQ_HZ       100000U

/* ---------------- Peripheral GPIO Mapping (MCU-Perspective Pins) ---------------- */
#define LOCK_SI523_RST_PIN            CONFIG_LOCK_SI523_RST_GPIO
#define LOCK_SI523_INT_PIN            CONFIG_LOCK_SI523_INT_GPIO

#define LOCK_SI14TP_IIC_EN_PIN        CONFIG_LOCK_SI14TP_IIC_EN_GPIO
#define LOCK_SI14TP_RST_PIN           CONFIG_LOCK_SI14TP_RST_GPIO
#define LOCK_SI14TP_INT_PIN           CONFIG_LOCK_SI14TP_INT_GPIO

#define LOCK_ZW111_UART_PORT          CONFIG_LOCK_ZW111_UART_PORT
#define LOCK_ZW111_BAUD_RATE          115200
#define LOCK_ZW111_UART_RX_PIN        CONFIG_LOCK_ZW111_UART_RX_GPIO /* ESP32 RX <- Module TX */
#define LOCK_ZW111_UART_TX_PIN        CONFIG_LOCK_ZW111_UART_TX_GPIO /* ESP32 TX -> Module RX */
#define LOCK_ZW111_CTL_PIN            CONFIG_LOCK_ZW111_CTL_GPIO
#define LOCK_ZW111_INT_PIN            CONFIG_LOCK_ZW111_INT_GPIO
#define LOCK_ZW111_MAX_FINGERS        100U

#define LOCK_BUZZER_CTL_PIN           CONFIG_LOCK_BUZZER_CTL_GPIO
#define LOCK_ACTUATOR_PIN             CONFIG_LOCK_ACTUATOR_GPIO

/* ---------------- Battery ADC & Thresholds ---------------- */
#define LOCK_BAT_ADC_UNIT             ADC_UNIT_1
#define LOCK_BAT_ADC_CHANNEL          ADC_CHANNEL_1
#define LOCK_BAT_ADC_ATTEN            ADC_ATTEN_DB_12
#define LOCK_BAT_ADC_BITWIDTH         ADC_BITWIDTH_DEFAULT
#define LOCK_BAT_DIVIDER_R_UPPER_OHM  470000.0f
#define LOCK_BAT_DIVIDER_R_LOWER_OHM  470000.0f
#define LOCK_BAT_HIGH_MV              4100.0f
#define LOCK_BAT_MID_MV               3800.0f
#define LOCK_BAT_LOW_MV               3500.0f
#define LOCK_BAT_SAMPLE_COUNT         8U
#define LOCK_BAT_POLL_INTERVAL_MS     5000U

/* ---------------- Credential, Security, Buffer & Timing Limits ---------------- */
#define LOCK_MAX_CARDS                CONFIG_LOCK_MAX_CARDS
#define LOCK_CARD_UID_MAX_LEN         10U
#define LOCK_CARD_HEX_BUF_LEN         24U
#define LOCK_PASSCODE_LEN             6U
#define LOCK_PASSCODE_BUF_LEN         (LOCK_PASSCODE_LEN + 1U)
#define LOCK_DEFAULT_PASSCODE         CONFIG_LOCK_DEFAULT_PASSCODE
#define LOCK_UNLOCK_HOLD_MS           CONFIG_LOCK_UNLOCK_HOLD_MS
#define LOCK_IDLE_SLEEP_SEC           CONFIG_LOCK_IDLE_SLEEP_SEC
#define LOCK_PIN_INPUT_TIMEOUT_MS         8000U
#define LOCK_MANUAL_SLEEP_STAR_TAPS       3U
#define LOCK_MANUAL_SLEEP_TAP_WINDOW_MS   1500LL
#define LOCK_CARD_ENROLL_TIMEOUT_MS       30000U
#define LOCK_PWR_MAX_PARTICIPANTS         8U

/* ---------------- Network & Web Portal Limits ---------------- */
#define LOCK_DEFAULT_AP_SSID          CONFIG_LOCK_DEFAULT_AP_SSID
#define LOCK_DEFAULT_AP_PASS          CONFIG_LOCK_DEFAULT_AP_PASS
#define LOCK_AP_CHANNEL               CONFIG_LOCK_AP_CHANNEL
#define LOCK_AP_MAX_STA               CONFIG_LOCK_AP_MAX_STA
#ifdef CONFIG_LOCK_WIFI_STOP_ON_SLEEP
#define LOCK_WIFI_STOP_ON_SLEEP       1
#else
#define LOCK_WIFI_STOP_ON_SLEEP       0
#endif
#define LOCK_AP_MAX_SSID_LEN          31U
#define LOCK_AP_SSID_BUF_LEN          32U
#define LOCK_AP_MIN_PASS_LEN          8U
#define LOCK_AP_MAX_PASS_LEN          63U
#define LOCK_AP_PASS_BUF_LEN          64U
#define LOCK_IPV4_STR_LEN             16U

#define LOCK_SPIFFS_BASE_PATH         "/spiffs"
#define LOCK_SPIFFS_INDEX_PATH        "/spiffs/index.html"
#define LOCK_SPIFFS_CSS_PATH          "/spiffs/style.css"
#define LOCK_SPIFFS_FAVICON_PATH      "/spiffs/favicon.ico"
#define LOCK_SPIFFS_MAX_FILES         5
#define LOCK_INDEX_HTML_MAX_SIZE      65536U

#define LOCK_WS_RECV_BUFFER_SIZE      512U
#define LOCK_WS_MAX_CLIENTS           5U
#define LOCK_HTTP_STREAM_CHUNK_SIZE   1024U
#define LOCK_HTTP_MAX_SOCKETS         13U

/* ---------------- NVS Namespaces & Keys ---------------- */
#define LOCK_NVS_NS_AUTH              "lock_auth"
#define LOCK_NVS_KEY_PIN              "pin"
#define LOCK_NVS_KEY_CARDS            "cards"

#define LOCK_NVS_NS_NET               "lock_net"
#define LOCK_NVS_KEY_AP_CFG           "ap_cfg"

/* ---------------- FreeRTOS Task Stacks & Priorities ---------------- */
#define LOCK_TASK_STACK_BATTERY       3072U
#define LOCK_TASK_PRIO_BATTERY        4U

#define LOCK_TASK_STACK_UI            4096U
#define LOCK_TASK_PRIO_UI             5U

#define LOCK_TASK_STACK_DNS           4096U
#define LOCK_TASK_PRIO_DNS            5U

#define LOCK_TASK_STACK_POWER         4096U
#define LOCK_TASK_PRIO_POWER          6U

#define LOCK_TASK_STACK_SI523         6144U
#define LOCK_TASK_PRIO_SI523          6U

#define LOCK_TASK_STACK_SI14TP        4096U
#define LOCK_TASK_PRIO_SI14TP         10U

#define LOCK_TASK_STACK_ZW111_MAIN    4096U
#define LOCK_TASK_PRIO_ZW111_MAIN     10U
#define LOCK_TASK_STACK_ZW111_UART    6144U
#define LOCK_TASK_PRIO_ZW111_UART     10U

#define LOCK_TASK_STACK_BUZZER        3072U
#define LOCK_TASK_PRIO_BUZZER         11U

#define LOCK_TASK_STACK_HTTPD         10240U

#endif /* LOCK_CONFIG_H */
