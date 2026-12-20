set(embed "")
if(CONFIG_OTA_USE_LOCAL_CERT)
    # 手元の試験サーバー用。main/ca_cert.pem を自分で作って置く（8.6）
    set(embed "ca_cert.pem")
endif()
idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
                       EMBED_TXTFILES ${embed}
                       REQUIRES board mqtt esp_https_ota esp_http_client app_update mbedtls esp_timer
                                app_wifi sht31)
