idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
                       REQUIRES board mqtt esp_timer app_wifi sht31)
