idf_component_register(
    SRCS
        "main.c"
        "drivers/aht10.c"
        "services/config.c"
        "services/sensor_service.c"
        "services/wifi.c"
        "services/ble.c"
        "services/bemfa_mqtt.c"
        "services/provisioning.c"
    INCLUDE_DIRS
        "."
        "drivers"
        "services"
    REQUIRES
        driver esp_wifi esp_netif esp_event lwip nvs_flash bt json mqtt esp_timer
)
