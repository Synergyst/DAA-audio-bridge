#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"

#include "app_audio.hpp"
#include "app_console.hpp"
#include "app_fs.hpp"
#include "app_net.hpp"
#include "app_ring_actions.hpp"
#include "app_web.hpp"

static const char *TAG = "app_main";
static constexpr int BOOT_DELAY_MS = 5000;
static constexpr int POST_CONSOLE_DELAY_MS = 5000;

static void initialize_nvs()
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

extern "C" void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(BOOT_DELAY_MS));

    initialize_nvs();

    ESP_LOGI(TAG, "Starting console REPL");
    ESP_ERROR_CHECK(app_console::start());

    vTaskDelay(pdMS_TO_TICKS(POST_CONSOLE_DELAY_MS));
    printf("\nESP32-P4-ETH console ready. Type 'help' for commands.\n");

    ESP_ERROR_CHECK_WITHOUT_ABORT(app_fs::init());
    ESP_ERROR_CHECK(app_audio::init());
    ESP_ERROR_CHECK(app_ring_actions::init());
    ESP_ERROR_CHECK(app_net::init());
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_web::start());

    ESP_LOGI(TAG, "Application initialization complete");
}
