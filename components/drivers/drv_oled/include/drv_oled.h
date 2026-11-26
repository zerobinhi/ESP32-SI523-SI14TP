/**
 * @file drv_oled.h
 * @brief Pure SSD1306 128x64 I2C OLED display driver and offscreen 2D canvas primitives.
 *
 * Encapsulates I2C device handles internally and supports differential dirty-page
 * updates, smooth fade-in/fade-out contrast dimming, and UTF-8 mixed Chinese/ASCII
 * rendering. Contains zero UI state machines or application semantics.
 */

#ifndef DRV_OLED_H
#define DRV_OLED_H

#include "drv_oled_fonts.h"
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DRV_OLED_WIDTH            128
#define DRV_OLED_HEIGHT           64
#define DRV_OLED_PAGES            (DRV_OLED_HEIGHT / 8)
#define DRV_OLED_DEFAULT_CONTRAST 0xCF

/**
 * @brief Initialize shared I2C OLED device handle, mutex, and SSD1306 controller.
 *
 * @return esp_err_t ESP_OK on success, ESP_ERR_NO_MEM or I2C failure otherwise
 * @note Rolls back mutex if I2C device creation fails.
 */
esp_err_t drv_oled_init(void);

/**
 * @brief Re-send full SSD1306 initialization sequence and clear panel RAM.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_oled_reinit_panel(void);

/**
 * @brief Release OLED I2C device handle and mutex.
 *
 * @return esp_err_t ESP_OK on success
 */
esp_err_t drv_oled_deinit(void);

/**
 * @brief Present a caller-owned page-major framebuffer using differential page flush.
 *
 * @param[in] buf        Page-major 8x128 pixel buffer (must not be NULL)
 * @param[in] force_full true to transmit all 8 pages regardless of previous frame
 * @return esp_err_t     ESP_OK on success, ESP_ERR_INVALID_ARG or I2C error
 */
esp_err_t drv_oled_present_buffer(const uint8_t buf[DRV_OLED_PAGES][DRV_OLED_WIDTH], bool force_full);

/** @brief Turn OLED display panel on (true) or off (false). */
esp_err_t drv_oled_set_display_on(bool on);
/** @brief Update hardware contrast register (0x00..0xFF). */
esp_err_t drv_oled_set_contrast(uint8_t contrast);
/** @brief Invert display pixels globally (true) or restore normal polarity (false). */
esp_err_t drv_oled_invert(bool invert);
/** @brief Smoothly fade contrast down to zero and turn display off. */
esp_err_t drv_oled_fade_out(uint32_t duration_ms);
/** @brief Turn display on at minimum contrast and smoothly fade up to target contrast. */
esp_err_t drv_oled_fade_in(uint8_t target_contrast, uint32_t duration_ms);

/* -------------------- Lock-free offscreen canvas drawing primitives -------------------- */
void drv_oled_canvas_clear(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], uint8_t color);
void drv_oled_canvas_draw_point(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint8_t color);
void drv_oled_canvas_draw_hline(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, uint8_t color);
void drv_oled_canvas_draw_vline(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t h, uint8_t color);
void drv_oled_canvas_draw_line(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x1, int16_t y1, int16_t x2, int16_t y2, uint8_t color);
void drv_oled_canvas_draw_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, int16_t h, uint8_t color);
void drv_oled_canvas_fill_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, int16_t h, uint8_t color);
void drv_oled_canvas_draw_round_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint8_t color);
void drv_oled_canvas_fill_round_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint8_t color);
void drv_oled_canvas_draw_circle(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t cx, int16_t cy, int16_t r, uint8_t color);
void drv_oled_canvas_fill_circle(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t cx, int16_t cy, int16_t r, uint8_t color);
void drv_oled_canvas_draw_bitmap(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, const uint8_t *bmp, uint8_t w, uint8_t h, uint8_t color);
void drv_oled_canvas_show_char(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, char chr, uint8_t size, uint8_t color);
void drv_oled_canvas_show_string(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, const char *str, uint8_t size, uint8_t color);
void drv_oled_canvas_show_chinese(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint16_t idx, uint8_t color);

/** @brief Look up a UTF-8 Chinese character in k_oled_hz_glyphs; returns index or -1 if absent. */
int16_t drv_oled_fonts_find_chinese(const char *utf8_char);
/** @brief Measure pixel width of a mixed UTF-8 Chinese/ASCII string. */
uint16_t drv_oled_text_measure_width(const char *utf8_str, uint8_t ascii_size, uint8_t spacing);
/** @brief Render mixed UTF-8 Chinese (16x16) and ASCII text onto an offscreen canvas. */
void drv_oled_canvas_draw_text(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                               const char *utf8_str, uint8_t ascii_size, uint8_t spacing, uint8_t color);
/** @brief Horizontally center mixed UTF-8 text inside [area_x, area_x + area_w). */
void drv_oled_canvas_draw_text_centered(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t area_x, uint16_t area_w,
                                        int16_t y, const char *utf8_str, uint8_t ascii_size, uint8_t spacing, uint8_t color);

#ifdef __cplusplus
}
#endif

#endif /* DRV_OLED_H */
