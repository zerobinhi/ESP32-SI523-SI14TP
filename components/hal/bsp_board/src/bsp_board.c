/**
 * @file bsp_board.c
 * @brief Board Support Package implementation for shared hardware resources.
 */

#include "bsp_board.h"
#include "lock_config.h"
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "bsp_board";

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static bool s_gpio_isr_installed = false;
static SemaphoreHandle_t s_bsp_mutex = NULL;
static portMUX_TYPE s_gpio_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t s_active_low_mask = 0ULL;
static uint64_t s_output_pins_mask = 0ULL;

static void ensure_bsp_mutex(void)
{
    static portMUX_TYPE s_init_lock = portMUX_INITIALIZER_UNLOCKED;
    if (s_bsp_mutex == NULL)
    {
        SemaphoreHandle_t created = xSemaphoreCreateMutex();
        portENTER_CRITICAL(&s_init_lock);
        if (s_bsp_mutex == NULL)
        {
            s_bsp_mutex = created;
            created = NULL;
        }
        portEXIT_CRITICAL(&s_init_lock);
        if (created != NULL)
        {
            vSemaphoreDelete(created);
        }
    }
}

esp_err_t bsp_board_i2c_bus_get(i2c_master_bus_handle_t *out_bus)
{
    ESP_RETURN_ON_FALSE(out_bus != NULL, ESP_ERR_INVALID_ARG, TAG, "out_bus is NULL");

    ensure_bsp_mutex();
    ESP_RETURN_ON_FALSE(s_bsp_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Failed to allocate BSP mutex");

    if (xSemaphoreTake(s_bsp_mutex, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;
    if (s_i2c_bus == NULL)
    {
        i2c_master_bus_config_t i2c_cfg = {
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .i2c_port = LOCK_I2C_PORT,
            .scl_io_num = LOCK_I2C_SCL_PIN,
            .sda_io_num = LOCK_I2C_SDA_PIN,
            .glitch_ignore_cnt = LOCK_I2C_GLITCH_FILTER_CNT,
            .flags.enable_internal_pullup = true,
        };
        ret = i2c_new_master_bus(&i2c_cfg, &s_i2c_bus);
        if (ret == ESP_OK)
        {
            ESP_LOGI(TAG, "Shared I2C bus initialized (port=%d, SCL=%d, SDA=%d, freq=%dHz)",
                     LOCK_I2C_PORT, LOCK_I2C_SCL_PIN, LOCK_I2C_SDA_PIN, LOCK_I2C_FREQ_HZ);
        }
        else
        {
            ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(ret));
        }
    }

    if (ret == ESP_OK)
    {
        *out_bus = s_i2c_bus;
    }

    xSemaphoreGive(s_bsp_mutex);
    return ret;
}

esp_err_t bsp_board_gpio_isr_ensure(void)
{
    ensure_bsp_mutex();
    ESP_RETURN_ON_FALSE(s_bsp_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Failed to allocate BSP mutex");

    if (xSemaphoreTake(s_bsp_mutex, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;
    if (!s_gpio_isr_installed)
    {
        ret = gpio_install_isr_service(0);
        if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE)
        {
            s_gpio_isr_installed = true;
            ret = ESP_OK;
            ESP_LOGI(TAG, "GPIO ISR service installed");
        }
        else
        {
            ESP_LOGE(TAG, "Failed to install GPIO ISR service: %s", esp_err_to_name(ret));
        }
    }

    xSemaphoreGive(s_bsp_mutex);
    return ret;
}

esp_err_t bsp_board_gpio_config_output(gpio_num_t pin, bool active_low, bool initial_active)
{
    ESP_RETURN_ON_FALSE(GPIO_IS_VALID_OUTPUT_GPIO(pin) && (uint32_t)pin < 64U,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid output GPIO %d", (int)pin);

    ensure_bsp_mutex();
    ESP_RETURN_ON_FALSE(s_bsp_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Failed to allocate BSP mutex");
    xSemaphoreTake(s_bsp_mutex, portMAX_DELAY);

    uint64_t bit = 1ULL << (uint32_t)pin;
    uint32_t phys_level = (initial_active != active_low) ? 1U : 0U;

    portENTER_CRITICAL(&s_gpio_lock);
    if (active_low)
    {
        s_active_low_mask |= bit;
    }
    else
    {
        s_active_low_mask &= ~bit;
    }
    s_output_pins_mask |= bit;
    portEXIT_CRITICAL(&s_gpio_lock);

    /* Release any prior sleep hold and preload physical output latch BEFORE enabling output driver */
    (void)gpio_hold_dis(pin);
    esp_err_t ret = gpio_set_level(pin, phys_level);
    if (ret == ESP_OK)
    {
        gpio_config_t cfg = {
            .pin_bit_mask = bit,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ret = gpio_config(&cfg);
    }

    xSemaphoreGive(s_bsp_mutex);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Output GPIO %d config failed: %s", (int)pin, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t bsp_board_gpio_config_input(gpio_num_t pin, bool pull_up, bool pull_down, gpio_int_type_t intr_type)
{
    ESP_RETURN_ON_FALSE(GPIO_IS_VALID_GPIO(pin) && (uint32_t)pin < 64U,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid input GPIO %d", (int)pin);

    ensure_bsp_mutex();
    ESP_RETURN_ON_FALSE(s_bsp_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Failed to allocate BSP mutex");
    xSemaphoreTake(s_bsp_mutex, portMAX_DELAY);

    uint64_t bit = 1ULL << (uint32_t)pin;
    portENTER_CRITICAL(&s_gpio_lock);
    s_output_pins_mask &= ~bit;
    s_active_low_mask &= ~bit;
    portEXIT_CRITICAL(&s_gpio_lock);

    gpio_config_t cfg = {
        .pin_bit_mask = bit,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = pull_down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = intr_type,
    };
    esp_err_t ret = gpio_config(&cfg);
    xSemaphoreGive(s_bsp_mutex);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Input GPIO %d config failed: %s", (int)pin, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t bsp_board_gpio_set(gpio_num_t pin, bool level)
{
    ESP_RETURN_ON_FALSE(GPIO_IS_VALID_OUTPUT_GPIO(pin) && (uint32_t)pin < 64U,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid output GPIO %d", (int)pin);

    uint64_t bit = 1ULL << (uint32_t)pin;
    portENTER_CRITICAL(&s_gpio_lock);
    bool active_low = ((s_active_low_mask & bit) != 0ULL);
    portEXIT_CRITICAL(&s_gpio_lock);

    uint32_t phys_level = (level != active_low) ? 1U : 0U;
    esp_err_t ret = gpio_set_level(pin, phys_level);
    if (ret != ESP_OK)
    {
        ESP_LOGW(TAG, "gpio_set_level(%d, %lu) failed: %s",
                 (int)pin, (unsigned long)phys_level, esp_err_to_name(ret));
    }
    return ret;
}

void bsp_board_gpio_sleep_hold_all(bool hold)
{
    ensure_bsp_mutex();
    bool locked = (s_bsp_mutex != NULL && xSemaphoreTake(s_bsp_mutex, portMAX_DELAY) == pdTRUE);

    portENTER_CRITICAL(&s_gpio_lock);
    uint64_t mask = s_output_pins_mask;
    portEXIT_CRITICAL(&s_gpio_lock);

    for (uint32_t pin = 0; pin < (uint32_t)GPIO_NUM_MAX && pin < 64U; pin++)
    {
        if ((mask & (1ULL << pin)) == 0ULL)
        {
            continue;
        }
        esp_err_t err = hold ? gpio_hold_en((gpio_num_t)pin) : gpio_hold_dis((gpio_num_t)pin);
        if (err != ESP_OK)
        {
            ESP_LOGD(TAG, "gpio_hold_%s(%lu) failed: %s",
                     hold ? "en" : "dis", (unsigned long)pin, esp_err_to_name(err));
        }
    }

    if (locked)
    {
        xSemaphoreGive(s_bsp_mutex);
    }
}

void bsp_board_secure_zero(void *ptr, size_t len)
{
    if (ptr == NULL)
    {
        return;
    }
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len-- > 0U)
    {
        *p++ = 0U;
    }
}
