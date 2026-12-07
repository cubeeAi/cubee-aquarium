# 手机端继续使用上游已经打包的同一份 HTML、JavaScript 和字形。
idf_component_register(SRCS "reef_main.cpp" "reef_lcd.cpp" "reef_http.cpp" "reef_network.cpp" "reef_mqtt.cpp"
         "services/network_recovery.cpp" "services/mqtt_protocol.cpp" "services/bounded_json.c"
    PRIV_INCLUDE_DIRS "." "../../AquariumHome"
    PRIV_REQUIRES esp_lcd esp_driver_spi esp_driver_gpio esp_driver_uart esp_timer
                  esp_wifi esp_event esp_netif esp_http_server nvs_flash lwip mqtt json mbedtls
    EMBED_FILES "../../AquariumHome/index.html" "assets/wifi_setup.html")
