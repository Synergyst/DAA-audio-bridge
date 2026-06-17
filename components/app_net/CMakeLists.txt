idf_component_register(SRCS "app_net.cpp"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif esp_eth esp_event ethernet_init)
