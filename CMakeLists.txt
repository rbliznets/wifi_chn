idf_component_register(SRCS "WiFiStation.cpp"
                            "tasks/COTATask.cpp"
                    INCLUDE_DIRS "include"
                    REQUIRES task nvs_flash esp_wifi lwip dataformat esp_https_ota esp_http_client app_update mbedtls)
