idf_component_register(
    SRCS "src/drv_si14tp.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES bsp_board esp_driver_gpio esp_driver_i2c esp_rom esp_timer
)
