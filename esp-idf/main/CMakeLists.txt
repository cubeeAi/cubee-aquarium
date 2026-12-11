# 固件嵌入 Wi-Fi 配网页和 LCD 的珊瑚礁素材。
idf_component_register(SRCS "reef_main.cpp" "reef_lcd.cpp" "reef_http.cpp" "reef_network.cpp" "reef_mqtt.cpp" "reef_scene.cpp" "reef_assets.cpp"
         "reef_farm.cpp" "reef_farm_codec.cpp" "reef_farm_state.cpp" "reef_feeding.cpp" "reef_swim.cpp"
         "services/network_recovery.cpp" "services/mqtt_protocol.cpp" "services/bounded_json.c"
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES esp_lcd esp_driver_spi esp_driver_gpio esp_driver_uart esp_timer
                  esp_wifi esp_event esp_netif esp_http_server nvs_flash lwip mqtt json mbedtls
                  esp_app_format app_update esp_http_client spiffs
    EMBED_FILES "assets/wifi_setup.html"
                "assets/388966570388357120.rip"
                "assets/388970329772392449.rip"
                "assets/388967363699015681.rip")
