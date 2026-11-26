idf_component_register(
    SRCS "src/app_lock_mgr.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES app_credentials app_ui drv_battery drv_buzzer drv_lock drv_oled drv_si14tp drv_si523 drv_zw111 svc_power bsp_board esp_driver_gpio esp_timer
)
