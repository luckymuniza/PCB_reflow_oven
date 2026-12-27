idf_component_register(SRCS "main.c"
                            "thermocouple.c"
                            "sample_store.c"
                            "wifi_sta.c"
                            "web_server.c"
                            "profile_store.c"
                            "heater.c"
                            "controller.c"
                    INCLUDE_DIRS "."
                    EMBED_FILES "index.html"
                    REQUIRES esp_adc
                            esp_timer
                            esp_driver_gpio
                            esp_driver_spi
                            esp_wifi
                            esp_netif
                            esp_event
                            esp_http_server
                            nvs_flash)
