idf_component_register(
    SRCS "source_sendspin.cpp" "sendspin_store.cpp"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES audio decode board net config_store esp_timer esp_app_format espressif__mdns nvs_flash sendspin__sendspin-cpp
)
