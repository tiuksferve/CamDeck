idf_component_register(SRCS "main.c" "link.c" "cam.c" "mic.c" "solo.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_usb_serial_jtag esp_driver_i2s esp_driver_tsens esp_timer json esp_rom
                                nvs_flash fatfs sdmmc esp_driver_sdmmc esp_driver_sdspi esp_driver_spi esp_driver_gpio esp_ringbuf)
