#pragma once

#include "esp_err.h"
#include "app_audio_io.hpp"

namespace app_audio {

esp_err_t init();
esp_err_t start();
esp_err_t stop();
app_audio_io::McpConfig default_mcp_config();
esp_err_t configure_mcp(const app_audio_io::McpConfig &cfg);

} // namespace app_audio
