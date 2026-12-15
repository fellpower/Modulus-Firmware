# Only the selected host link (Kconfig "Link to the grblHAL controller") is
# compiled in. Both driver components stay in REQUIRES: CONFIG_ values are not
# known yet when IDF expands component requirements.
if(CONFIG_S3_BRIDGE_HOST_I2C)
    set(host_link_srcs "i2c_link.cpp")
else()
    set(host_link_srcs "uart_link.cpp")
endif()

idf_component_register(
    SRCS
        "main.cpp"
        "espnow_link.cpp"
        "s3_ota.cpp"
        "host_link.cpp"
        ${host_link_srcs}
        "halt_gpio.cpp"
        "bridge_board.cpp"
        "status_rgb.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        nvs_flash
        esp_wifi
        esp_event
        esp_netif
        esp_timer
        esp_driver_uart
        esp_driver_i2c
        esp_driver_usb_serial_jtag
        esp_driver_gpio
        app_update
        espcoredump
        freertos
        log
        led_strip
)
