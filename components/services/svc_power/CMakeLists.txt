idf_component_register(
    SRCS "src/svc_power.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_gpio bsp_board
    PRIV_REQUIRES esp_timer esp_hw_support
)
