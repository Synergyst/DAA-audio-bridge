#pragma once

#include <cstddef>

#include "esp_err.h"

namespace app_services {

enum class State {
    STOPPED,
    STARTING,
    RUNNING,
    STOPPING,
    ERROR,
};

using ServiceCallback = esp_err_t (*)();
using ServiceTextCallback = esp_err_t (*)(char *buf, size_t len);
using ServiceValidateCallback = esp_err_t (*)(char *buf, size_t len);

struct ServiceDef {
    const char *name = nullptr;
    const char *description = nullptr;
    ServiceCallback start = nullptr;
    ServiceCallback stop = nullptr;
    ServiceTextCallback status = nullptr;
    ServiceTextCallback config = nullptr;
    ServiceValidateCallback validate = nullptr;
};

struct ServiceInfo {
    const char *name;
    const char *description;
    State state;
    bool enabled;
};

esp_err_t register_service(const ServiceDef &def);
esp_err_t start(const char *name);
esp_err_t stop(const char *name);
esp_err_t restart(const char *name);
State state(const char *name);
bool is_enabled(const char *name);
esp_err_t enable(const char *name);
esp_err_t disable(const char *name);
esp_err_t load_persisted_state();
esp_err_t save_persisted_state();
esp_err_t seed_default_state();
esp_err_t ensure_enabled(const char *name);
const char *state_name(State state);
size_t list(ServiceInfo *out, size_t max_count);
esp_err_t get_status_text(const char *name, char *buf, size_t len);
esp_err_t get_config_text(const char *name, char *buf, size_t len);
esp_err_t get_validate_text(const char *name, char *buf, size_t len);

} // namespace app_services
