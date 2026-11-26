/**
 * @file drv_oled_fonts.h
 * @brief Embedded ASCII, 16x16 Chinese glyph, and battery status bitmaps for SSD1306 OLED.
 */

#ifndef DRV_OLED_FONTS_H
#define DRV_OLED_FONTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t c_chFont1206[95][12];
extern const uint8_t c_chFont1608[95][16];
extern const uint8_t c_chFont1612[95][36];
extern const uint8_t c_chFont3216[95][64];

/*
 * 16x16 汉字字库索引与点阵表（阴码、列行式、逆向 LSB-first，每字连续 32 字节）
 * Hzk_chars 与 Hzk 逐字一一对应，如需自定义字体，按 Hzk_chars 顺序重新取模替换 Hzk 即可。
 */
extern const char Hzk_chars[];
extern const uint8_t Hzk[92][32];
extern const size_t Hzk_char_count;

extern const uint8_t c_chBat816_Full[16];
extern const uint8_t c_chBat816_TwoThird[16];
extern const uint8_t c_chBat816_OneThird[16];
extern const uint8_t c_chBat816_Empty[16];

#ifdef __cplusplus
}
#endif

#endif /* DRV_OLED_FONTS_H */
