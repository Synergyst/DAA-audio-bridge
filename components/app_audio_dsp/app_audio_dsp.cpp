#include "app_audio_dsp.hpp"

#include <cstring>

namespace app_audio_dsp {

struct EffectSlot {
    bool used = false;
    bool enabled = false;
    EffectDef def = {};
};

static EffectSlot s_effects[MAX_EFFECTS];
static const char *s_chain[MAX_CHAIN_EFFECTS] = {};

static EffectSlot *find_effect(const char *name)
{
    if (!name) return nullptr;
    for (auto &slot : s_effects) {
        if (slot.used && strcmp(slot.def.name, name) == 0) return &slot;
    }
    return nullptr;
}

static esp_err_t passthrough(app_audio_buffers::sample_t *samples, size_t frames, uint8_t channels, ContentType type, void *ctx)
{
    (void)samples; (void)frames; (void)channels; (void)type; (void)ctx;
    return ESP_OK;
}

esp_err_t register_effect(const EffectDef &def)
{
    if (!def.name || !def.description) return ESP_ERR_INVALID_ARG;
    if (find_effect(def.name)) return ESP_OK;
    for (auto &slot : s_effects) {
        if (!slot.used) {
            slot.used = true;
            slot.enabled = false;
            slot.def = def;
            if (!slot.def.process) slot.def.process = passthrough;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t set_effect_enabled(const char *name, bool enabled)
{
    EffectSlot *slot = find_effect(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    slot->enabled = enabled;
    return ESP_OK;
}

esp_err_t chain_add(const char *effect_name)
{
    if (!find_effect(effect_name)) return ESP_ERR_NOT_FOUND;
    for (auto *name : s_chain) {
        if (name && strcmp(name, effect_name) == 0) return ESP_OK;
    }
    for (auto &name : s_chain) {
        if (!name) {
            name = effect_name;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t chain_remove(const char *effect_name)
{
    for (auto &name : s_chain) {
        if (name && strcmp(name, effect_name) == 0) {
            name = nullptr;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t process_chain(app_audio_buffers::sample_t *samples, size_t frames, uint8_t channels, ContentType type)
{
    if (!samples) return ESP_ERR_INVALID_ARG;
    if (type == ContentType::DTMF) return ESP_OK;
    for (const auto *name : s_chain) {
        if (!name) continue;
        EffectSlot *slot = find_effect(name);
        if (slot && slot->enabled && slot->def.process) {
            esp_err_t err = slot->def.process(samples, frames, channels, type, slot->def.ctx);
            if (err != ESP_OK) return err;
        }
    }
    return ESP_OK;
}

size_t list_effects(EffectInfo *out, size_t max_count)
{
    size_t total = 0;
    for (const auto &slot : s_effects) {
        if (!slot.used) continue;
        if (out && total < max_count) {
            out[total] = EffectInfo{.name = slot.def.name, .description = slot.def.description, .enabled = slot.enabled};
        }
        ++total;
    }
    return total;
}

size_t chain_length()
{
    size_t total = 0;
    for (const auto *name : s_chain) {
        if (name) ++total;
    }
    return total;
}

esp_err_t validate(char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    size_t effects = 0;
    size_t enabled = 0;
    size_t chain = 0;
    size_t missing = 0;
    for (const auto &slot : s_effects) {
        if (!slot.used) continue;
        ++effects;
        if (slot.enabled) ++enabled;
    }
    for (const auto *name : s_chain) {
        if (!name) continue;
        ++chain;
        if (!find_effect(name)) ++missing;
    }
    size_t active_chain_effects = 0;
    for (const auto *name : s_chain) {
        if (!name) continue;
        EffectSlot *slot = find_effect(name);
        if (slot && slot->enabled) ++active_chain_effects;
    }
    snprintf(buf, len,
             "validation=%s\neffects=%u\nenabled_effects=%u\nchain_length=%u\nmissing_chain_effects=%u\nactive_chain_effects=%u\nprocessing_ready=%s\nprocessing_active=%s\n",
             missing == 0 ? "pass" : "fail",
             (unsigned)effects,
             (unsigned)enabled,
             (unsigned)chain,
             (unsigned)missing,
             (unsigned)active_chain_effects,
             missing == 0 ? "yes" : "no",
             active_chain_effects > 0 ? "yes" : "no");
    return missing == 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

const char *content_type_name(ContentType type)
{
    switch (type) {
    case ContentType::VOICE: return "voice";
    case ContentType::DTMF: return "dtmf";
    case ContentType::TONE: return "tone";
    case ContentType::RAW: return "raw";
    case ContentType::UNKNOWN: return "unknown";
    default: return "unknown";
    }
}

extern "C" void app_audio_dsp_register_builtin_effects(void);
extern "C" void app_audio_dsp_register_builtin_effects(void)
{
    register_effect(EffectDef{.name = "passthrough", .description = "No-op passthrough effect", .process = passthrough, .ctx = nullptr});
    set_effect_enabled("passthrough", true);
    chain_add("passthrough");
}

} // namespace app_audio_dsp
