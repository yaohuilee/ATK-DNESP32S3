idf_component_register(SRCS "main.c" "keyboard.c"
                       PRIV_REQUIRES usb esp_psram esp_timer esp_lcd esp_driver_gpio
                                     esp_driver_i2c esp_driver_i2s esp_driver_pcnt esp_driver_spi esp_driver_uart
                                     esp_partition esp_rom nvs_flash)

if(FC_TEST_GAMES)
    include(local_games.cmake)
endif()
