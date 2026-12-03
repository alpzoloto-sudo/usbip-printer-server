idf_component_register(SRCS "main.c" "usbip.c"
                       INCLUDE_DIRS "."
                       REQUIRES usb esp_wifi esp_netif esp_event nvs_flash esp_http_server json lwip)
