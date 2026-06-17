#include "app_net.hpp"

#include <cstdlib>
#include <cstring>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_log.h"

extern "C" {
#include "ethernet_init.h"
}

namespace app_net {

static const char *TAG = "app_net";
static esp_netif_t *s_primary_eth_netif = nullptr;
static bool s_link_up = false;
static bool s_got_ip = false;
static char s_ip[16] = "0.0.0.0";
static char s_netmask[16] = "0.0.0.0";
static char s_gateway[16] = "0.0.0.0";
static char s_mac[18] = "00:00:00:00:00:00";
static bool s_initialized = false;

static void eth_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    uint8_t mac_addr[6] = {0};
    esp_eth_handle_t eth_handle = *static_cast<esp_eth_handle_t *>(event_data);

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
        s_link_up = true;
        esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, mac_addr);
        snprintf(s_mac, sizeof(s_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
        ESP_LOGI(TAG, "Ethernet Link Up");
        ESP_LOGI(TAG, "Ethernet HW Addr %s", s_mac);
        break;
    case ETHERNET_EVENT_DISCONNECTED:
        s_link_up = false;
        s_got_ip = false;
        ESP_LOGI(TAG, "Ethernet Link Down");
        break;
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Ethernet Started");
        break;
    case ETHERNET_EVENT_STOP:
        s_link_up = false;
        s_got_ip = false;
        ESP_LOGI(TAG, "Ethernet Stopped");
        break;
    default:
        break;
    }
}

static void got_ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    (void)event_id;
    auto *event = static_cast<ip_event_got_ip_t *>(event_data);
    const esp_netif_ip_info_t *ip_info = &event->ip_info;

    snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ip_info->ip));
    snprintf(s_netmask, sizeof(s_netmask), IPSTR, IP2STR(&ip_info->netmask));
    snprintf(s_gateway, sizeof(s_gateway), IPSTR, IP2STR(&ip_info->gw));
    s_got_ip = true;

    ESP_LOGI(TAG, "Ethernet Got IP Address");
    ESP_LOGI(TAG, "ETHIP:%s", s_ip);
    ESP_LOGI(TAG, "ETHMASK:%s", s_netmask);
    ESP_LOGI(TAG, "ETHGW:%s", s_gateway);
    printf("\nEthernet IP: %s\n", s_ip);
}

esp_err_t init()
{
    if (s_initialized) {
        return ESP_OK;
    }

    uint8_t eth_port_cnt = 0;
    esp_eth_handle_t *eth_handles = nullptr;
    ESP_RETURN_ON_ERROR(example_eth_init(&eth_handles, &eth_port_cnt), TAG, "example_eth_init failed");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop create failed");

    auto *eth_netifs = static_cast<esp_netif_t **>(calloc(eth_port_cnt, sizeof(esp_netif_t *)));
    auto *eth_netif_glues = static_cast<esp_eth_netif_glue_handle_t *>(calloc(eth_port_cnt, sizeof(esp_eth_netif_glue_handle_t)));
    ESP_RETURN_ON_FALSE(eth_netifs && eth_netif_glues, ESP_ERR_NO_MEM, TAG, "netif allocation failed");

    if (eth_port_cnt == 1) {
        esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
        eth_netifs[0] = esp_netif_new(&cfg);
        ESP_RETURN_ON_FALSE(eth_netifs[0], ESP_ERR_NO_MEM, TAG, "esp_netif_new failed");
        eth_netif_glues[0] = esp_eth_new_netif_glue(eth_handles[0]);
        ESP_RETURN_ON_ERROR(esp_netif_attach(eth_netifs[0], eth_netif_glues[0]), TAG, "netif attach failed");
        s_primary_eth_netif = eth_netifs[0];
    } else {
        esp_netif_inherent_config_t esp_netif_config = ESP_NETIF_INHERENT_DEFAULT_ETH();
        esp_netif_config_t cfg_spi = {
            .base = &esp_netif_config,
            .driver = NULL,
            .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH
        };
        char if_key_str[10];
        char if_desc_str[10];
        char num_str[3];
        for (int i = 0; i < eth_port_cnt; i++) {
            itoa(i, num_str, 10);
            strcat(strcpy(if_key_str, "ETH_"), num_str);
            strcat(strcpy(if_desc_str, "eth"), num_str);
            esp_netif_config.if_key = if_key_str;
            esp_netif_config.if_desc = if_desc_str;
            esp_netif_config.route_prio -= i * 5;
            eth_netifs[i] = esp_netif_new(&cfg_spi);
            ESP_RETURN_ON_FALSE(eth_netifs[i], ESP_ERR_NO_MEM, TAG, "esp_netif_new failed");
            eth_netif_glues[i] = esp_eth_new_netif_glue(eth_handles[i]);
            ESP_RETURN_ON_ERROR(esp_netif_attach(eth_netifs[i], eth_netif_glues[i]), TAG, "netif attach failed");
            if (i == 0) {
                s_primary_eth_netif = eth_netifs[i];
            }
        }
    }

    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &eth_event_handler, nullptr), TAG, "ETH handler register failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &got_ip_event_handler, nullptr), TAG, "IP handler register failed");

    for (int i = 0; i < eth_port_cnt; i++) {
        ESP_RETURN_ON_ERROR(esp_eth_start(eth_handles[i]), TAG, "esp_eth_start failed");
    }

    s_initialized = true;
    return ESP_OK;
}

Status get_status()
{
    Status status = {};
    status.link_up = s_link_up;
    status.got_ip = s_got_ip;
    strlcpy(status.ip, s_ip, sizeof(status.ip));
    strlcpy(status.netmask, s_netmask, sizeof(status.netmask));
    strlcpy(status.gateway, s_gateway, sizeof(status.gateway));
    strlcpy(status.mac, s_mac, sizeof(status.mac));
    return status;
}

esp_netif_t *get_primary_netif()
{
    return s_primary_eth_netif;
}

} // namespace app_net
