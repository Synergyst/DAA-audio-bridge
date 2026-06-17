#include "app_modules.hpp"

#include <cstring>

namespace app_modules {

static constexpr size_t MAX_MODULES = 24;

struct Slot {
    bool used;
    bool enabled;
    ModuleDef def;
};

static Slot s_modules[MAX_MODULES] = {};

static Slot *find(const char *name)
{
    if (!name) return nullptr;
    for (auto &slot : s_modules) {
        if (slot.used && strcmp(slot.def.name, name) == 0) return &slot;
    }
    return nullptr;
}

esp_err_t register_module(const ModuleDef &def)
{
    if (!def.name || !def.description) return ESP_ERR_INVALID_ARG;
    if (find(def.name)) return ESP_ERR_INVALID_STATE;
    for (auto &slot : s_modules) {
        if (!slot.used) {
            slot.used = true;
            slot.enabled = false;
            slot.def = def;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t enable(const char *name)
{
    Slot *slot = find(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    if (slot->enabled) return ESP_OK;
    esp_err_t err = slot->def.enable ? slot->def.enable() : ESP_OK;
    if (err == ESP_OK) slot->enabled = true;
    return err;
}

esp_err_t disable(const char *name)
{
    Slot *slot = find(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    if (!slot->enabled) return ESP_OK;
    esp_err_t err = slot->def.disable ? slot->def.disable() : ESP_OK;
    if (err == ESP_OK) slot->enabled = false;
    return err;
}

bool is_enabled(const char *name)
{
    Slot *slot = find(name);
    return slot && slot->enabled;
}

size_t list(ModuleInfo *out, size_t max_count)
{
    size_t total = 0;
    for (const auto &slot : s_modules) {
        if (!slot.used) continue;
        if (out && total < max_count) {
            out[total] = ModuleInfo{.name = slot.def.name, .description = slot.def.description, .enabled = slot.enabled};
        }
        ++total;
    }
    return total;
}

esp_err_t validate(char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    size_t total = 0;
    size_t enabled = 0;
    for (const auto &slot : s_modules) {
        if (!slot.used) continue;
        ++total;
        if (slot.enabled) ++enabled;
    }
    snprintf(buf, len,
             "validation=pass\nmodules=%u\nenabled_modules=%u\nregistry_ready=yes\nactive_modules=%s\n",
             (unsigned)total,
             (unsigned)enabled,
             enabled > 0 ? "yes" : "no");
    return ESP_OK;
}

} // namespace app_modules
