idf_component_register(SRCS "ota_update.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_https_ota app_update esp_app_format esp_partition esp_http_client json smqtt esp_timer)

target_link_libraries(${COMPONENT_LIB} INTERFACE "-u us_firmware_sku_desc")
