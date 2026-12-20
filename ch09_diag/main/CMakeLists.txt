idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
                       REQUIRES board mqtt esp_netif esp_timer espcoredump esp_app_format app_wifi sht31)
