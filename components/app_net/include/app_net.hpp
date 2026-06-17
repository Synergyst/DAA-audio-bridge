#pragma once

#include "esp_err.h"
#include "esp_netif.h"

namespace app_net {

struct Status {
    bool link_up;
    bool got_ip;
    char ip[16];
    char netmask[16];
    char gateway[16];
    char mac[18];
};

esp_err_t init();
Status get_status();
esp_netif_t *get_primary_netif();

} // namespace app_net
