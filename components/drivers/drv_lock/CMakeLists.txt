idf_component_register(
    SRCS "src/drv_lock.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES bsp_board esp_timer
)
