if(SDKCONFIG MATCHES "sdkconfig[.]relay-paired$")
    set(camera_deps usb_host_uvc esp_psram)
endif()
idf_component_register(SRCS "main.c" "display.c" INCLUDE_DIRS "." PRIV_REQUIRES ${camera_deps} usb esp_wifi esp_http_server nvs_flash json esp_driver_i2c esp_driver_gpio esp_driver_spi lwip mbedtls esp_hw_support)
