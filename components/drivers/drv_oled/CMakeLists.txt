idf_component_register(
    SRCS "src/drv_oled.c" "src/drv_oled_fonts.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES bsp_board esp_driver_i2c
)
