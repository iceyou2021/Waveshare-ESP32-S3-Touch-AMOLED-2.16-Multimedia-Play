file(GLOB UI_FONT_SOURCES "fonts/ui_font_*.c")
idf_component_register(SRCS "app_main.c" "home_ui.c" "usb_storage_mode.c" "ui_transition.c" "ui_nav.c" "board_status.c" "media_ui.c" "media_image.c"
    "media_video.c" "media_music_info.c" "media_music_seek.c" "media_settings.c" "media_transfer.c"
    "assistant_ui.c" "assistant_scene.c" "assistant_wifi.c" "assistant_portal.c" "assistant_cloud.c" "assistant_voice.c" "assistant_mqtt.c" "time_sync.c"
    "tools_ui.c" "ui_input.c" "clock_ui.c" "charge_ui.c" "reader_ui.c" "game_ui.c" "weather_places.c" "weather_places_ui.c"
    "files_ui.c" "recorder_ui.c" "toy_ui.c" "boot_anim.c"
    "wallpaper.c" "battery_ui.c" "file_server.c" "transfer_ui.c"
    ${UI_FONT_SOURCES} INCLUDE_DIRS "."
    REQUIRES esp_timer esp_psram nvs_flash esp_driver_usb_serial_jtag espressif__esp_tinyusb espressif__esp_new_jpeg espressif__libpng espressif__zlib
    PRIV_REQUIRES esp_wifi esp_event esp_netif esp_http_client esp_ringbuf mbedtls esp_app_format espressif__cjson
    esp_driver_gpio esp_driver_sdspi esp_driver_spi fatfs esp_http_server lwip espressif__esp_lcd_co5300
    EMBED_FILES "assets/companion/neutral.png" "assets/companion/speaking.png" "assets/companion/happy.png"
    "assets/companion/sad.png" "assets/companion/thinking.png" "assets/companion/surprised.png"
    "assets/companion/angry.png" "assets/companion/blink.png" "assets/companion/room-morning.png"
    "assets/companion/room-day.png" "assets/companion/room-evening.png" "assets/companion/room-night.png"
    EMBED_TXTFILES "wifi_setup.html" "file_server.html")
if("$ENV{AMOLED_SILENT_QA}" STREQUAL "1")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AMOLED_SILENT_QA=1)
endif()

