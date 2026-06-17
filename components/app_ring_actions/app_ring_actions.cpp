#include "app_ring_actions.hpp"

#include "app_audio_io.hpp"
#include "app_commands.hpp"
#include "app_shell.hpp"
#include "esp_log.h"

namespace app_ring_actions {
static const char *TAG = "app_ring_actions";

static esp_err_t run_ring_command(const char *command)
{
    if (!command || !command[0]) return ESP_OK;
    app_commands::StringOutput out;
    int rc = app_shell::run_line(command, out);
    ESP_LOGI(TAG, "ring command rc=%d output=%s", rc, out.str().c_str());
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t init()
{
    return app_audio_io::ch1817_set_ring_command_callback(run_ring_command);
}
}
