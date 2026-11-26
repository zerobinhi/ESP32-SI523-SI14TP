idf_component_register(
    SRCS "src/drv_zw111.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES bsp_board esp_driver_gpio esp_driver_uart esp_timer
)
