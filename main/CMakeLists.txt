idf_component_register(SRCS "app_main.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES app_net app_fs app_console app_web app_audio app_ring_actions nvs_flash)
