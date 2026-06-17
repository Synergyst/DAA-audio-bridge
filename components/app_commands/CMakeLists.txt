idf_component_register(SRCS "app_commands.cpp"
                       INCLUDE_DIRS "include"
                       REQUIRES app_fs app_net app_services app_modules app_audio app_audio_graph app_audio_dsp app_audio_io console esp_system lwip esp_driver_gpio)
