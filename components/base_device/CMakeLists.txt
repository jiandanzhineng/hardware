set(srcs "base_device.c" "device_identity.c" "device_serial_debug.c")

if(CONFIG_DEVICE_DIANJI)
    list(APPEND srcs "dianji.c")
endif()

if(CONFIG_DEVICE_TD01)
    list(APPEND srcs "TD01.c")
endif()

if(CONFIG_DEVICE_QTZ)
    list(APPEND srcs "qtz.c")
endif()

if(CONFIG_DEVICE_ZIDONGSUO)
    list(APPEND srcs "zidongsuo.c")
endif()

if(CONFIG_DEVICE_PJ01)
    list(APPEND srcs "pj01.c")
endif()

if(CONFIG_DEVICE_QIYA)
    list(APPEND srcs "qiya.c")
endif()

if(CONFIG_DEVICE_DZC01)
    list(APPEND srcs "DZC01.c")
endif()

if(CONFIG_DEVICE_CUNZHI01)
    list(APPEND srcs "CUNZHI01.c")
endif()

if(CONFIG_DEVICE_RT01)
    list(APPEND srcs "RT01.c")
endif()

if(CONFIG_DEVICE_DAN01)
    list(APPEND srcs "DAN01.c")
endif()

if(CONFIG_DEVICE_HX01)
    list(APPEND srcs "HX01.c" "hx01_dsp.c")
endif()

if(CONFIG_DEVICE_SK02)
    list(APPEND srcs "SK02.c")
endif()


idf_component_register(SRCS "${srcs}"
                        INCLUDE_DIRS "include"
                        REQUIRES "mqtt" "esp_wifi" "json" "button" "Battery" "nvs_flash" "app_update" "ota_update" "driver" "vfs" "esp_hw_support" "esp_adc")







