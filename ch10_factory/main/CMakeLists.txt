idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
                       REQUIRES board nvs_flash esp_wifi driver vfs esp_app_format app_wifi sht31)
