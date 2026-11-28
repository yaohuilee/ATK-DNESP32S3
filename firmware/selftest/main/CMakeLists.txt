idf_component_register(SRCS "selftest.c" "screen.c" "board_checks.c" "external_temp.c" "radio_check.c"
                            "net_radio.c" "wifi_station.c" "video_bench.c"
                       EMBED_FILES "font16.bin" "motion_mjpeg.bin"
                       PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_i2s
                                     esp_driver_spi esp_lcd esp_timer esp_adc
                                     esp_driver_rmt esp_driver_sdspi sdmmc esp_psram spi_flash
                                     bt esp_event esp_netif esp_wifi nvs_flash esp_http_client
                                     esp_driver_usb_serial_jtag)
