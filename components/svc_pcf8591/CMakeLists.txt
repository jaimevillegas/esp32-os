idf_component_register(SRCS "svc_pcf8591.c" INCLUDE_DIRS "include"
                       REQUIRES esp_driver_i2c
                       PRIV_REQUIRES freertos log)
