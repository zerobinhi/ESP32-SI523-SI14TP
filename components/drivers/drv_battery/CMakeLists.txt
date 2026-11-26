idf_component_register(
    SRCS "src/drv_battery.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_adc
    PRIV_REQUIRES bsp_board
)
