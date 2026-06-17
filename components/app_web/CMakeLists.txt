idf_component_register(SRCS "app_web.cpp"
                       INCLUDE_DIRS "include"
                       REQUIRES app_fs app_net app_commands app_shell app_audio app_audio_io app_audio_graph esp_http_server esp_timer)
