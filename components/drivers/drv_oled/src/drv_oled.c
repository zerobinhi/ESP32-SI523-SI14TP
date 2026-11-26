/**
 * @file drv_oled.c
 * @brief SSD1306 I2C OLED display driver and offscreen 2D canvas renderer.
 */

#include "drv_oled.h"
#include "bsp_board.h"
#include "lock_config.h"
#include <driver/i2c_master.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "drv_oled";

#define DRV_OLED_CTRL_CMD          0x00U
#define DRV_OLED_CTRL_DAT          0x40U
#define DRV_OLED_FADE_STEPS        8U
#define DRV_OLED_FADE_MIN_STEP_MS  10U
#define DRV_OLED_DIM_START_LEVEL   0x04U

static uint8_t s_oled_buffer[DRV_OLED_PAGES][DRV_OLED_WIDTH];
static uint8_t s_flushed_buffer[DRV_OLED_PAGES][DRV_OLED_WIDTH];
static bool s_has_flushed = false;
static SemaphoreHandle_t s_oled_mutex = NULL;
static i2c_master_dev_handle_t s_oled_handle = NULL;

static void oled_lock(void)
{
    if (s_oled_mutex != NULL)
    {
        xSemaphoreTake(s_oled_mutex, portMAX_DELAY);
    }
}

static void oled_unlock(void)
{
    if (s_oled_mutex != NULL)
    {
        xSemaphoreGive(s_oled_mutex);
    }
}

static esp_err_t oled_write_bytes(uint8_t ctrl, const uint8_t *data, size_t len)
{
    if (s_oled_handle == NULL || data == NULL || len == 0)
    {
        return ESP_ERR_INVALID_STATE;
    }

    i2c_master_transmit_multi_buffer_info_t buffers[2] = {
        {.write_buffer = &ctrl, .buffer_size = 1},
        {.write_buffer = (uint8_t *)data, .buffer_size = len},
    };

    esp_err_t err = i2c_master_multi_buffer_transmit(s_oled_handle, buffers, 2, LOCK_I2C_TIMEOUT_MS);
    if (err == ESP_ERR_TIMEOUT)
    {
        /* Yield one tick so another shared-bus task can finish cleanly, then retry once */
        vTaskDelay(1);
        err = i2c_master_multi_buffer_transmit(s_oled_handle, buffers, 2, LOCK_I2C_TIMEOUT_MS);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "I2C write (ctrl=0x%02X, len=%zu) failed: %s", ctrl, len, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t oled_flush_locked(bool force_full)
{
    bool full = force_full || !s_has_flushed;

    for (uint8_t page = 0; page < DRV_OLED_PAGES; page++)
    {
        if (!full && memcmp(s_oled_buffer[page], s_flushed_buffer[page], DRV_OLED_WIDTH) == 0)
        {
            continue;
        }

        uint8_t cmd[3] = {(uint8_t)(0xB0U | page), 0x00U, 0x10U};
        ESP_RETURN_ON_ERROR(oled_write_bytes(DRV_OLED_CTRL_CMD, cmd, sizeof(cmd)), TAG, "Set page failed");
        ESP_RETURN_ON_ERROR(oled_write_bytes(DRV_OLED_CTRL_DAT, s_oled_buffer[page], DRV_OLED_WIDTH),
                            TAG, "Write page failed");

        memcpy(s_flushed_buffer[page], s_oled_buffer[page], DRV_OLED_WIDTH);
    }

    s_has_flushed = true;
    return ESP_OK;
}

static uint8_t ascii_glyph_metrics(char chr, uint8_t size, const uint8_t **out_font,
                                   uint8_t *out_w, uint8_t *out_h)
{
    if (chr < ' ' || chr > '~')
    {
        chr = '?';
    }
    size_t idx = (size_t)(chr - ' ');

    switch (size)
    {
    case 12:
        *out_font = k_oled_font_1206[idx];
        *out_w = 6;
        *out_h = 12;
        return 12;
    case 16:
        *out_font = k_oled_font_1608[idx];
        *out_w = 8;
        *out_h = 16;
        return 16;
    case 24:
        *out_font = k_oled_font_1612[idx];
        *out_w = 12;
        *out_h = 16;
        return 16;
    case 32:
        *out_font = k_oled_font_3216[idx];
        *out_w = 16;
        *out_h = 32;
        return 32;
    default:
        *out_font = NULL;
        *out_w = 0;
        *out_h = 0;
        return 0;
    }
}

void drv_oled_canvas_clear(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], uint8_t color)
{
    if (canvas == NULL)
    {
        return;
    }
    memset(canvas, color ? 0xFF : 0x00, DRV_OLED_PAGES * DRV_OLED_WIDTH);
}

void drv_oled_canvas_draw_point(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint8_t color)
{
    if (canvas == NULL || x < 0 || x >= DRV_OLED_WIDTH || y < 0 || y >= DRV_OLED_HEIGHT)
    {
        return;
    }
    uint8_t page = (uint8_t)(y >> 3);
    uint8_t bit = (uint8_t)(y & 0x07);
    if (color)
    {
        canvas[page][x] |= (uint8_t)(1U << bit);
    }
    else
    {
        canvas[page][x] &= (uint8_t)~(1U << bit);
    }
}

void drv_oled_canvas_draw_hline(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, uint8_t color)
{
    if (canvas == NULL || w <= 0 || y < 0 || y >= DRV_OLED_HEIGHT)
    {
        return;
    }
    int16_t x_end = x + w - 1;
    if (x_end < 0 || x >= DRV_OLED_WIDTH)
    {
        return;
    }
    if (x < 0)
    {
        x = 0;
    }
    if (x_end >= DRV_OLED_WIDTH)
    {
        x_end = DRV_OLED_WIDTH - 1;
    }

    uint8_t page = (uint8_t)(y >> 3);
    uint8_t mask = (uint8_t)(1U << (y & 0x07));
    if (color)
    {
        for (int16_t cx = x; cx <= x_end; cx++)
        {
            canvas[page][cx] |= mask;
        }
    }
    else
    {
        mask = (uint8_t)~mask;
        for (int16_t cx = x; cx <= x_end; cx++)
        {
            canvas[page][cx] &= mask;
        }
    }
}

void drv_oled_canvas_draw_vline(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t h, uint8_t color)
{
    if (canvas == NULL || h <= 0 || x < 0 || x >= DRV_OLED_WIDTH)
    {
        return;
    }
    int16_t y_end = y + h - 1;
    if (y_end < 0 || y >= DRV_OLED_HEIGHT)
    {
        return;
    }
    if (y < 0)
    {
        y = 0;
    }
    if (y_end >= DRV_OLED_HEIGHT)
    {
        y_end = DRV_OLED_HEIGHT - 1;
    }
    for (int16_t cy = y; cy <= y_end; cy++)
    {
        drv_oled_canvas_draw_point(canvas, x, cy, color);
    }
}

void drv_oled_canvas_draw_line(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x1, int16_t y1, int16_t x2, int16_t y2, uint8_t color)
{
    if (canvas == NULL)
    {
        return;
    }
    if (y1 == y2)
    {
        int16_t sx = (x1 < x2) ? x1 : x2;
        int16_t w = (int16_t)(abs(x2 - x1) + 1);
        drv_oled_canvas_draw_hline(canvas, sx, y1, w, color);
        return;
    }
    if (x1 == x2)
    {
        int16_t sy = (y1 < y2) ? y1 : y2;
        int16_t h = (int16_t)(abs(y2 - y1) + 1);
        drv_oled_canvas_draw_vline(canvas, x1, sy, h, color);
        return;
    }

    int16_t dx = abs(x2 - x1);
    int16_t dy = abs(y2 - y1);
    int16_t sx = (x1 < x2) ? 1 : -1;
    int16_t sy = (y1 < y2) ? 1 : -1;
    int16_t err = dx - dy;

    while (1)
    {
        drv_oled_canvas_draw_point(canvas, x1, y1, color);
        if (x1 == x2 && y1 == y2)
        {
            break;
        }
        int16_t e2 = err << 1;
        if (e2 > -dy)
        {
            err -= dy;
            x1 += sx;
        }
        if (e2 < dx)
        {
            err += dx;
            y1 += sy;
        }
    }
}

void drv_oled_canvas_draw_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, int16_t h, uint8_t color)
{
    if (w <= 0 || h <= 0)
    {
        return;
    }
    drv_oled_canvas_draw_hline(canvas, x, y, w, color);
    drv_oled_canvas_draw_hline(canvas, x, y + h - 1, w, color);
    drv_oled_canvas_draw_vline(canvas, x, y, h, color);
    drv_oled_canvas_draw_vline(canvas, x + w - 1, y, h, color);
}

void drv_oled_canvas_fill_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, int16_t w, int16_t h, uint8_t color)
{
    if (canvas == NULL || w <= 0 || h <= 0)
    {
        return;
    }
    for (int16_t cy = y; cy < y + h; cy++)
    {
        drv_oled_canvas_draw_hline(canvas, x, cy, w, color);
    }
}

static void draw_circle_helper(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x0, int16_t y0,
                               int16_t r, uint8_t corner_mask, uint8_t color)
{
    int16_t f = 1 - r;
    int16_t ddf_x = 1;
    int16_t ddf_y = -2 * r;
    int16_t x = 0;
    int16_t y = r;

    while (x < y)
    {
        if (f >= 0)
        {
            y--;
            ddf_y += 2;
            f += ddf_y;
        }
        x++;
        ddf_x += 2;
        f += ddf_x;

        if (corner_mask & 0x04U)
        {
            drv_oled_canvas_draw_point(canvas, x0 + x, y0 + y, color);
            drv_oled_canvas_draw_point(canvas, x0 + y, y0 + x, color);
        }
        if (corner_mask & 0x02U)
        {
            drv_oled_canvas_draw_point(canvas, x0 + x, y0 - y, color);
            drv_oled_canvas_draw_point(canvas, x0 + y, y0 - x, color);
        }
        if (corner_mask & 0x08U)
        {
            drv_oled_canvas_draw_point(canvas, x0 - y, y0 + x, color);
            drv_oled_canvas_draw_point(canvas, x0 - x, y0 + y, color);
        }
        if (corner_mask & 0x01U)
        {
            drv_oled_canvas_draw_point(canvas, x0 - y, y0 - x, color);
            drv_oled_canvas_draw_point(canvas, x0 - x, y0 - y, color);
        }
    }
}

static void fill_circle_helper(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x0, int16_t y0,
                               int16_t r, uint8_t corners, int16_t delta, uint8_t color)
{
    int16_t f = 1 - r;
    int16_t ddf_x = 1;
    int16_t ddf_y = -2 * r;
    int16_t x = 0;
    int16_t y = r;
    int16_t px = x;
    int16_t py = y;

    delta++;
    while (x < y)
    {
        if (f >= 0)
        {
            y--;
            ddf_y += 2;
            f += ddf_y;
        }
        x++;
        ddf_x += 2;
        f += ddf_x;

        if (x < (y + 1))
        {
            if (corners & 1U)
            {
                drv_oled_canvas_draw_vline(canvas, x0 + x, y0 - y, 2 * y + delta, color);
            }
            if (corners & 2U)
            {
                drv_oled_canvas_draw_vline(canvas, x0 - x, y0 - y, 2 * y + delta, color);
            }
        }
        if (y != py)
        {
            if (corners & 1U)
            {
                drv_oled_canvas_draw_vline(canvas, x0 + py, y0 - px, 2 * px + delta, color);
            }
            if (corners & 2U)
            {
                drv_oled_canvas_draw_vline(canvas, x0 - py, y0 - px, 2 * px + delta, color);
            }
            py = y;
        }
        px = x;
    }
}

void drv_oled_canvas_draw_round_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                                     int16_t w, int16_t h, int16_t r, uint8_t color)
{
    if (w <= 0 || h <= 0)
    {
        return;
    }
    int16_t max_r = ((w < h) ? w : h) / 2;
    if (r > max_r)
    {
        r = max_r;
    }
    if (r <= 0)
    {
        drv_oled_canvas_draw_rect(canvas, x, y, w, h, color);
        return;
    }

    drv_oled_canvas_draw_hline(canvas, x + r, y, w - 2 * r, color);
    drv_oled_canvas_draw_hline(canvas, x + r, y + h - 1, w - 2 * r, color);
    drv_oled_canvas_draw_vline(canvas, x, y + r, h - 2 * r, color);
    drv_oled_canvas_draw_vline(canvas, x + w - 1, y + r, h - 2 * r, color);

    draw_circle_helper(canvas, x + r, y + r, r, 0x01, color);
    draw_circle_helper(canvas, x + w - r - 1, y + r, r, 0x02, color);
    draw_circle_helper(canvas, x + w - r - 1, y + h - r - 1, r, 0x04, color);
    draw_circle_helper(canvas, x + r, y + h - r - 1, r, 0x08, color);
}

void drv_oled_canvas_fill_round_rect(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                                     int16_t w, int16_t h, int16_t r, uint8_t color)
{
    if (w <= 0 || h <= 0)
    {
        return;
    }
    int16_t max_r = ((w < h) ? w : h) / 2;
    if (r > max_r)
    {
        r = max_r;
    }
    if (r <= 0)
    {
        drv_oled_canvas_fill_rect(canvas, x, y, w, h, color);
        return;
    }

    drv_oled_canvas_fill_rect(canvas, x + r, y, w - 2 * r, h, color);
    fill_circle_helper(canvas, x + w - r - 1, y + r, r, 1, h - 2 * r - 1, color);
    fill_circle_helper(canvas, x + r, y + r, r, 2, h - 2 * r - 1, color);
}

void drv_oled_canvas_draw_circle(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t cx, int16_t cy, int16_t r, uint8_t color)
{
    if (canvas == NULL || r < 0)
    {
        return;
    }
    if (r == 0)
    {
        drv_oled_canvas_draw_point(canvas, cx, cy, color);
        return;
    }
    drv_oled_canvas_draw_point(canvas, cx, cy + r, color);
    drv_oled_canvas_draw_point(canvas, cx, cy - r, color);
    drv_oled_canvas_draw_point(canvas, cx + r, cy, color);
    drv_oled_canvas_draw_point(canvas, cx - r, cy, color);
    draw_circle_helper(canvas, cx, cy, r, 0x0F, color);
}

void drv_oled_canvas_fill_circle(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t cx, int16_t cy, int16_t r, uint8_t color)
{
    if (canvas == NULL || r < 0)
    {
        return;
    }
    drv_oled_canvas_draw_vline(canvas, cx, cy - r, 2 * r + 1, color);
    fill_circle_helper(canvas, cx, cy, r, 3, 0, color);
}

void drv_oled_canvas_draw_bitmap(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                                 const uint8_t *bmp, uint8_t w, uint8_t h, uint8_t color)
{
    if (canvas == NULL || bmp == NULL || w == 0 || h == 0)
    {
        return;
    }
    uint8_t block_cnt = (uint8_t)((h + 7) / 8);
    for (uint8_t block = 0; block < block_cnt; block++)
    {
        for (uint8_t col = 0; col < w; col++)
        {
            int16_t px = x + col;
            if (px < 0 || px >= DRV_OLED_WIDTH)
            {
                continue;
            }
            uint8_t data = bmp[(uint16_t)block * w + col];
            for (uint8_t bit = 0; bit < 8; bit++)
            {
                uint8_t row = (uint8_t)(block * 8 + bit);
                if (row >= h)
                {
                    break;
                }
                if (data & (1U << bit))
                {
                    drv_oled_canvas_draw_point(canvas, px, y + row, color);
                }
            }
        }
    }
}

void drv_oled_canvas_show_char(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                               char chr, uint8_t size, uint8_t color)
{
    if (canvas == NULL)
    {
        return;
    }

    const uint8_t *font = NULL;
    uint8_t width = 0;
    uint8_t height = 0;
    if (ascii_glyph_metrics(chr, size, &font, &width, &height) == 0 || font == NULL)
    {
        return;
    }

    uint8_t pages = (uint8_t)((height + 7) / 8);
    for (uint8_t i = 0; i < width; i++)
    {
        int16_t px = x + i;
        if (px < 0 || px >= DRV_OLED_WIDTH)
        {
            continue;
        }
        for (uint8_t p = 0; p < pages; p++)
        {
            uint8_t data = font[p * width + i];
            for (uint8_t bit = 0; bit < 8; bit++)
            {
                uint8_t row = (uint8_t)(p * 8 + bit);
                if (row >= height)
                {
                    break;
                }
                if (data & (1U << bit))
                {
                    drv_oled_canvas_draw_point(canvas, px, y + row, color);
                }
            }
        }
    }
}

void drv_oled_canvas_show_string(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                                 const char *str, uint8_t size, uint8_t color)
{
    if (canvas == NULL || str == NULL)
    {
        return;
    }

    const uint8_t *font = NULL;
    uint8_t char_width = 0;
    uint8_t line_height = 0;
    if (ascii_glyph_metrics(' ', size, &font, &char_width, &line_height) == 0)
    {
        return;
    }

    int16_t cx = x;
    while (*str != '\0')
    {
        if (cx + char_width > DRV_OLED_WIDTH)
        {
            cx = 0;
            y += line_height;
            if (y + line_height > DRV_OLED_HEIGHT)
            {
                break;
            }
        }
        drv_oled_canvas_show_char(canvas, cx, y, *str++, size, color);
        cx += char_width;
    }
}

void drv_oled_canvas_show_chinese(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                                  uint16_t idx, uint8_t color)
{
    if (canvas == NULL || idx >= k_oled_hz_count)
    {
        return;
    }

    const uint8_t *glyph = k_oled_hz_glyphs[idx];
    for (uint8_t block = 0; block < 2; block++)
    {
        const uint8_t *data_ptr = glyph + (block * 16);
        for (uint8_t col = 0; col < 16; col++)
        {
            int16_t px = x + col;
            if (px < 0 || px >= DRV_OLED_WIDTH)
            {
                continue;
            }
            uint8_t data = data_ptr[col];
            for (uint8_t bit = 0; bit < 8; bit++)
            {
                if (data & (1U << bit))
                {
                    drv_oled_canvas_draw_point(canvas, px, y + (block * 8) + bit, color);
                }
            }
        }
    }
}

static size_t utf8_char_byte_len(uint8_t lead)
{
    if (lead < 0x80)
    {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0)
    {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0)
    {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0)
    {
        return 4;
    }
    return 1;
}

int16_t drv_oled_fonts_find_chinese(const char *utf8_char)
{
    if (utf8_char == NULL)
    {
        return -1;
    }

    size_t target_len = utf8_char_byte_len((uint8_t)utf8_char[0]);
    const char *p = k_oled_hz_chars;
    int16_t idx = 0;

    while (*p != '\0' && (size_t)idx < k_oled_hz_count)
    {
        size_t len = utf8_char_byte_len((uint8_t)*p);
        if (len == target_len && memcmp(p, utf8_char, len) == 0)
        {
            return idx;
        }
        p += len;
        idx++;
    }
    return -1;
}

uint16_t drv_oled_text_measure_width(const char *utf8_str, uint8_t ascii_size, uint8_t spacing)
{
    if (utf8_str == NULL || *utf8_str == '\0')
    {
        return 0;
    }

    const uint8_t *font = NULL;
    uint8_t ascii_w = 0;
    uint8_t ascii_h = 0;
    if (ascii_glyph_metrics(' ', ascii_size, &font, &ascii_w, &ascii_h) == 0)
    {
        ascii_w = 8;
    }

    uint16_t total_w = 0;
    size_t count = 0;
    const char *p = utf8_str;
    while (*p != '\0')
    {
        uint8_t lead = (uint8_t)*p;
        size_t clen = utf8_char_byte_len(lead);
        if (count > 0)
        {
            total_w += spacing;
        }
        total_w += (lead < 0x80) ? ascii_w : 16;
        p += clen;
        count++;
    }
    return total_w;
}

void drv_oled_canvas_draw_text(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y,
                               const char *utf8_str, uint8_t ascii_size, uint8_t spacing, uint8_t color)
{
    if (canvas == NULL || utf8_str == NULL)
    {
        return;
    }

    const uint8_t *font = NULL;
    uint8_t ascii_w = 0;
    uint8_t ascii_h = 0;
    if (ascii_glyph_metrics(' ', ascii_size, &font, &ascii_w, &ascii_h) == 0)
    {
        ascii_size = 16;
        ascii_w = 8;
        ascii_h = 16;
    }

    int16_t cx = x;
    const char *p = utf8_str;
    while (*p != '\0')
    {
        uint8_t lead = (uint8_t)*p;
        size_t clen = utf8_char_byte_len(lead);

        if (lead < 0x80)
        {
            int16_t ay = y + (16 - (int16_t)ascii_h) / 2;
            drv_oled_canvas_show_char(canvas, cx, ay, (char)lead, ascii_size, color);
            cx += ascii_w + spacing;
        }
        else
        {
            int16_t hz_idx = drv_oled_fonts_find_chinese(p);
            if (hz_idx >= 0)
            {
                drv_oled_canvas_show_chinese(canvas, cx, y, (uint16_t)hz_idx, color);
            }
            else
            {
                drv_oled_canvas_draw_rect(canvas, cx + 1, y + 1, 14, 14, color);
            }
            cx += 16 + spacing;
        }
        p += clen;
    }
}

void drv_oled_canvas_draw_text_centered(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t area_x, uint16_t area_w,
                                        int16_t y, const char *utf8_str, uint8_t ascii_size, uint8_t spacing, uint8_t color)
{
    uint16_t w = drv_oled_text_measure_width(utf8_str, ascii_size, spacing);
    int16_t x = area_x + ((int16_t)area_w - (int16_t)w) / 2;
    drv_oled_canvas_draw_text(canvas, x, y, utf8_str, ascii_size, spacing, color);
}

esp_err_t drv_oled_reinit_panel(void)
{
    static const uint8_t init_cmds[] = {
        0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00,
        0x40, 0x8D, 0x14, 0x20, 0x02, 0xA1, 0xC8,
        0xDA, 0x12, 0x81, DRV_OLED_DEFAULT_CONTRAST, 0xD9, 0xF1, 0xDB,
        0x40, 0xA4, 0xA6, 0xAF};

    oled_lock();
    esp_err_t ret = oled_write_bytes(DRV_OLED_CTRL_CMD, init_cmds, sizeof(init_cmds));
    if (ret == ESP_OK)
    {
        memset(s_oled_buffer, 0x00, sizeof(s_oled_buffer));
        s_has_flushed = false;
        ret = oled_flush_locked(true);
    }
    oled_unlock();

    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Panel init failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t drv_oled_init(void)
{
    if (s_oled_mutex == NULL)
    {
        s_oled_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_oled_mutex != NULL, ESP_ERR_NO_MEM, TAG, "OLED mutex alloc failed");
    }

    i2c_master_bus_handle_t bus_handle = NULL;
    esp_err_t ret = bsp_board_i2c_bus_get(&bus_handle);
    if (ret != ESP_OK)
    {
        goto cleanup;
    }

    if (s_oled_handle == NULL)
    {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = LOCK_OLED_I2C_ADDR,
            .scl_speed_hz = LOCK_I2C_FREQ_HZ,
        };
        ret = i2c_master_bus_add_device(bus_handle, &dev_cfg, &s_oled_handle);
        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to add OLED I2C device: %s", esp_err_to_name(ret));
            goto cleanup;
        }
    }

    ret = drv_oled_reinit_panel();
    if (ret != ESP_OK)
    {
        goto cleanup;
    }

    ESP_LOGI(TAG, "OLED display driver ready");
    return ESP_OK;

cleanup:
    (void)drv_oled_deinit();
    return ret;
}

esp_err_t drv_oled_deinit(void)
{
    esp_err_t ret = ESP_OK;
    if (s_oled_handle != NULL)
    {
        ret = i2c_master_bus_rm_device(s_oled_handle);
        s_oled_handle = NULL;
    }
    if (s_oled_mutex != NULL)
    {
        vSemaphoreDelete(s_oled_mutex);
        s_oled_mutex = NULL;
    }
    s_has_flushed = false;
    return ret;
}

esp_err_t drv_oled_present_buffer(const uint8_t buf[DRV_OLED_PAGES][DRV_OLED_WIDTH], bool force_full)
{
    ESP_RETURN_ON_FALSE(buf != NULL, ESP_ERR_INVALID_ARG, TAG, "buf is NULL");

    oled_lock();
    memcpy(s_oled_buffer, buf, sizeof(s_oled_buffer));
    esp_err_t ret = oled_flush_locked(force_full);
    oled_unlock();
    return ret;
}

esp_err_t drv_oled_set_display_on(bool on)
{
    uint8_t cmd = on ? 0xAF : 0xAE;
    oled_lock();
    esp_err_t ret = oled_write_bytes(DRV_OLED_CTRL_CMD, &cmd, 1);
    oled_unlock();
    return ret;
}

esp_err_t drv_oled_set_contrast(uint8_t contrast)
{
    uint8_t cmd[2] = {0x81, contrast};
    oled_lock();
    esp_err_t ret = oled_write_bytes(DRV_OLED_CTRL_CMD, cmd, sizeof(cmd));
    oled_unlock();
    return ret;
}

esp_err_t drv_oled_invert(bool invert)
{
    uint8_t cmd = invert ? 0xA7 : 0xA6;
    oled_lock();
    esp_err_t ret = oled_write_bytes(DRV_OLED_CTRL_CMD, &cmd, 1);
    oled_unlock();
    return ret;
}

esp_err_t drv_oled_fade_out(uint32_t duration_ms)
{
    uint32_t step_ms = (duration_ms >= DRV_OLED_FADE_STEPS)
                           ? (duration_ms / DRV_OLED_FADE_STEPS)
                           : DRV_OLED_FADE_MIN_STEP_MS;
    if (step_ms < DRV_OLED_FADE_MIN_STEP_MS)
    {
        step_ms = DRV_OLED_FADE_MIN_STEP_MS;
    }

    for (uint8_t i = DRV_OLED_FADE_STEPS; i > 0; i--)
    {
        uint8_t c = (uint8_t)((uint16_t)DRV_OLED_DEFAULT_CONTRAST * (i - 1) / DRV_OLED_FADE_STEPS);
        (void)drv_oled_set_contrast(c);
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
    return drv_oled_set_display_on(false);
}

esp_err_t drv_oled_fade_in(uint8_t target_contrast, uint32_t duration_ms)
{
    uint32_t step_ms = (duration_ms >= DRV_OLED_FADE_STEPS)
                           ? (duration_ms / DRV_OLED_FADE_STEPS)
                           : DRV_OLED_FADE_MIN_STEP_MS;
    if (step_ms < DRV_OLED_FADE_MIN_STEP_MS)
    {
        step_ms = DRV_OLED_FADE_MIN_STEP_MS;
    }

    (void)drv_oled_set_contrast(DRV_OLED_DIM_START_LEVEL);
    ESP_RETURN_ON_ERROR(drv_oled_set_display_on(true), TAG, "Display turn-on failed");

    for (uint8_t i = 1; i <= DRV_OLED_FADE_STEPS; i++)
    {
        uint8_t c = (uint8_t)((uint16_t)target_contrast * i / DRV_OLED_FADE_STEPS);
        ESP_RETURN_ON_ERROR(drv_oled_set_contrast(c), TAG, "Fade-in contrast step failed");
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
    return ESP_OK;
}
