#include "app_services.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include "nvs.h"
#include "nvs_flash.h"

namespace app_services {

static constexpr size_t MAX_SERVICES = 32;

struct Slot {
    bool used;
    ServiceDef def;
    State state;
    bool enabled;
};

static Slot s_services[MAX_SERVICES] = {};
static constexpr const char *NVS_NS = "services";
static esp_err_t persist_one(const Slot &slot);

static uint32_t fnv1a32(const char *text)
{
    uint32_t hash = 2166136261u;
    if (!text) {
        return hash;
    }
    while (*text) {
        hash ^= static_cast<uint8_t>(*text++);
        hash *= 16777619u;
    }
    return hash;
}

static std::string enabled_key_for_service(const char *name)
{
    char key[16];
    snprintf(key, sizeof(key), "en_%08" PRIx32, fnv1a32(name));
    return std::string(key);
}

static Slot *find_slot(const char *name)
{
    if (!name) {
        return nullptr;
    }
    for (auto &slot : s_services) {
        if (slot.used && strcmp(slot.def.name, name) == 0) {
            return &slot;
        }
    }
    return nullptr;
}

static esp_err_t set_enabled_no_persist(const char *name, bool enabled)
{
    Slot *slot = find_slot(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    slot->enabled = enabled;
    return ESP_OK;
}


esp_err_t register_service(const ServiceDef &def)
{
    if (!def.name || !def.description) {
        return ESP_ERR_INVALID_ARG;
    }
    if (find_slot(def.name)) {
        return ESP_ERR_INVALID_STATE;
    }
    for (auto &slot : s_services) {
        if (!slot.used) {
            slot.used = true;
            slot.def = def;
            slot.state = State::STOPPED;
            slot.enabled = false;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t start(const char *name)
{
    Slot *slot = find_slot(name);
    if (!slot) {
        return ESP_ERR_NOT_FOUND;
    }
    if (slot->state == State::RUNNING) {
        return ESP_OK;
    }
    slot->state = State::STARTING;
    esp_err_t err = slot->def.start ? slot->def.start() : ESP_OK;
    slot->state = (err == ESP_OK) ? State::RUNNING : State::ERROR;
    return err;
}

esp_err_t stop(const char *name)
{
    Slot *slot = find_slot(name);
    if (!slot) {
        return ESP_ERR_NOT_FOUND;
    }
    if (slot->state == State::STOPPED) {
        return ESP_OK;
    }
    slot->state = State::STOPPING;
    esp_err_t err = slot->def.stop ? slot->def.stop() : ESP_OK;
    slot->state = (err == ESP_OK) ? State::STOPPED : State::ERROR;
    return err;
}

esp_err_t restart(const char *name)
{
    esp_err_t err = stop(name);
    if (err != ESP_OK) {
        return err;
    }
    return start(name);
}

esp_err_t enable(const char *name)
{
    Slot *slot = find_slot(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    slot->enabled = true;
    return persist_one(*slot);
}

esp_err_t disable(const char *name)
{
    Slot *slot = find_slot(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    slot->enabled = false;
    return persist_one(*slot);
}


static esp_err_t persist_one(const Slot &slot)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    std::string key = enabled_key_for_service(slot.def.name);
    err = nvs_set_u8(h, key.c_str(), slot.enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t save_persisted_state()
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    for (const auto &slot : s_services) {
        if (!slot.used) continue;
        std::string key = enabled_key_for_service(slot.def.name);
        err = nvs_set_u8(h, key.c_str(), slot.enabled ? 1 : 0);
        if (err != ESP_OK) {
            nvs_close(h);
            return err;
        }
    }
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t load_persisted_state()
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return ESP_OK;
    }
    for (auto &slot : s_services) {
        if (!slot.used) continue;
        uint8_t v = 0;
        std::string key = enabled_key_for_service(slot.def.name);
        if (nvs_get_u8(h, key.c_str(), &v) == ESP_OK) {
            slot.enabled = v != 0;
        }
    }
    nvs_close(h);
    return ESP_OK;
}

esp_err_t seed_default_state()
{
    // First-boot seed: enable the baseline audio stack so the hardware comes up automatically.
    set_enabled_no_persist("audio", true);
    set_enabled_no_persist("audio.io", true);
    set_enabled_no_persist("audio.io.adc", true);
    set_enabled_no_persist("audio.io.dac", true);
    set_enabled_no_persist("audio.io.mcp3202.0", true);
    set_enabled_no_persist("audio.io.mcp4922.0", true);
    set_enabled_no_persist("audio.io.ch1817", true);
    set_enabled_no_persist("audio.router", true);
    set_enabled_no_persist("audio.patchbay", true);
    set_enabled_no_persist("audio.dsp", true);
    set_enabled_no_persist("audio.modules", true);
    set_enabled_no_persist("audio.dtmf", true);
    set_enabled_no_persist("audio.tone", true);
    set_enabled_no_persist("audio.recorder", true);
    return save_persisted_state();
}


esp_err_t ensure_enabled(const char *name)
{
    Slot *slot = find_slot(name);
    if (!slot) return ESP_ERR_NOT_FOUND;
    if (slot->enabled) return ESP_OK;
    slot->enabled = true;
    return persist_one(*slot);
}

bool is_enabled(const char *name)
{
    Slot *slot = find_slot(name);
    return slot && slot->enabled;
}

State state(const char *name)
{
    Slot *slot = find_slot(name);
    return slot ? slot->state : State::ERROR;
}

const char *state_name(State state_value)
{
    switch (state_value) {
    case State::STOPPED: return "stopped";
    case State::STARTING: return "starting";
    case State::RUNNING: return "running";
    case State::STOPPING: return "stopping";
    case State::ERROR: return "error";
    default: return "unknown";
    }
}

size_t list(ServiceInfo *out, size_t max_count)
{
    size_t total = 0;
    for (const auto &slot : s_services) {
        if (!slot.used) {
            continue;
        }
        if (out && total < max_count) {
            out[total] = ServiceInfo{.name = slot.def.name, .description = slot.def.description, .state = slot.state, .enabled = slot.enabled};
        }
        ++total;
    }
    return total;
}

esp_err_t get_status_text(const char *name, char *buf, size_t len)
{
    Slot *slot = find_slot(name);
    if (!slot || !buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (slot->def.status) {
        char tmp[512] = {};
        esp_err_t err = slot->def.status(tmp, sizeof(tmp));
        if (err != ESP_OK) return err;
        snprintf(buf, len, "name=%s\nstate=%s\nenabled=%s\n%s", slot->def.name, state_name(slot->state), slot->enabled ? "yes" : "no", tmp);
        return ESP_OK;
    }
    snprintf(buf, len, "name=%s\nstate=%s\nenabled=%s\ndescription=%s\n", slot->def.name, state_name(slot->state), slot->enabled ? "yes" : "no", slot->def.description);
    return ESP_OK;
}

esp_err_t get_config_text(const char *name, char *buf, size_t len)
{
    Slot *slot = find_slot(name);
    if (!slot || !buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (slot->def.config) {
        char tmp[768] = {};
        esp_err_t err = slot->def.config(tmp, sizeof(tmp));
        if (err != ESP_OK) return err;
        snprintf(buf, len, "name=%s\nenabled=%s\n%s", slot->def.name, slot->enabled ? "yes" : "no", tmp);
        return ESP_OK;
    }
    snprintf(buf, len, "name=%s\nenabled=%s\nconfig=none\n", slot->def.name, slot->enabled ? "yes" : "no");
    return ESP_OK;
}

esp_err_t get_validate_text(const char *name, char *buf, size_t len)
{
    Slot *slot = find_slot(name);
    if (!slot || !buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!slot->def.validate) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    char tmp[768] = {};
    esp_err_t err = slot->def.validate(tmp, sizeof(tmp));
    if (err != ESP_OK) {
        return err;
    }
    snprintf(buf, len, "name=%s\nstate=%s\nenabled=%s\n%s", slot->def.name, state_name(slot->state), slot->enabled ? "yes" : "no", tmp);
    return ESP_OK;
}

} // namespace app_services
