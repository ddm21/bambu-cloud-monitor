// Example secrets header (compile-check template).
// For real use, copy .env.example to .env and run scripts/sync-env.ps1
// to generate firmware/bambu_mqtt_bridge/secrets.h (gitignored).
#pragma once

#define WIFI_SSID            "YOUR_WIFI_SSID"
#define WIFI_PASSWORD        "YOUR_WIFI_PASSWORD"

#define BAMBU_PRINTER_IP     "192.168.0.100"
#define BAMBU_SERIAL         "0300DA000000000"
#define BAMBU_ACCESS_CODE    "12345678"

#define BUNKERM_HOST         "mqtt.example.com"
#define BUNKERM_MQTT_PORT    1900
#define BUNKERM_USE_TLS      0
#define BUNKERM_ESP_USERNAME "esp32-bridge"
#define BUNKERM_ESP_PASSWORD "CHANGE_ME"
#define BUNKERM_TOPIC_PREFIX "bambu"
