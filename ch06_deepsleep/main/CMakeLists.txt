idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
                       REQUIRES board mqtt esp_timer esp_wifi driver app_wifi sht31)
