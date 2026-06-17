idf_component_register(SRCS "app_audio_io.cpp"
                       INCLUDE_DIRS "include"
                       REQUIRES app_audio_buffers app_audio_graph app_services esp_driver_gpio esp_driver_spi esp_timer nvs_flash)
