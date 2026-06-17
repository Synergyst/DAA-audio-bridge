#pragma once

#include <cstddef>
#include <cstdint>

#include "app_audio_buffers.hpp"
#include "esp_err.h"

namespace app_audio_dsp {

static constexpr size_t MAX_EFFECTS = 16;
static constexpr size_t MAX_CHAIN_EFFECTS = 8;

enum class ContentType {
    UNKNOWN,
    VOICE,
    DTMF,
    TONE,
    RAW,
};

using EffectProcess = esp_err_t (*)(app_audio_buffers::sample_t *samples, size_t frames, uint8_t channels, ContentType type, void *ctx);

struct EffectDef {
    const char *name;
    const char *description;
    EffectProcess process;
    void *ctx;
};

struct EffectInfo {
    const char *name;
    const char *description;
    bool enabled;
};

esp_err_t register_effect(const EffectDef &def);
esp_err_t set_effect_enabled(const char *name, bool enabled);
esp_err_t chain_add(const char *effect_name);
esp_err_t chain_remove(const char *effect_name);
esp_err_t process_chain(app_audio_buffers::sample_t *samples, size_t frames, uint8_t channels, ContentType type);
size_t list_effects(EffectInfo *out, size_t max_count);
size_t chain_length();
esp_err_t validate(char *buf, size_t len);
const char *content_type_name(ContentType type);

} // namespace app_audio_dsp
