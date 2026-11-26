idf_component_register(
    SRCS "src/app_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES drv_oled
    PRIV_REQUIRES bsp_board esp_timer
)
