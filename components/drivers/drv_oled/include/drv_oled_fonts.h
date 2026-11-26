/**
 * @file drv_oled_fonts.h
 * @brief Monochrome OLED ASCII fonts, 16x16 Chinese glyph table, and battery icons.
 */

#ifndef DRV_OLED_FONTS_H
#define DRV_OLED_FONTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Battery icon array indices corresponding to drv_battery_level_t tiers (0..3). */
#define DRV_OLED_BAT_ICON_COUNT 4U

extern const uint8_t k_oled_font_1206[95][12];
extern const uint8_t k_oled_font_1608[95][16];
extern const uint8_t k_oled_font_1612[95][36];
extern const uint8_t k_oled_font_3216[95][64];

/**
 * @brief 16x16 UTF-8 glyph lookup string paired 1:1 with k_oled_hz_glyphs[].
 * @note Preserve glyph order when updating bitmaps so UI prompts render identically.
 */
extern const char k_oled_hz_chars[];
extern const uint8_t k_oled_hz_glyphs[92][32];
extern const size_t k_oled_hz_count;

/** @brief 16x8 horizontal battery indicator bitmaps indexed [0]=Empty .. [3]=Full. */
extern const uint8_t k_oled_bat_icons[DRV_OLED_BAT_ICON_COUNT][16];

#ifdef __cplusplus
}
#endif

#endif /* DRV_OLED_FONTS_H */
