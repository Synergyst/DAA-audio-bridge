#pragma once

#include <cstddef>

#include "esp_err.h"

namespace app_modules {

using ModuleCallback = esp_err_t (*)();

struct ModuleDef {
    const char *name;
    const char *description;
    ModuleCallback enable;
    ModuleCallback disable;
};

struct ModuleInfo {
    const char *name;
    const char *description;
    bool enabled;
};

esp_err_t register_module(const ModuleDef &def);
esp_err_t enable(const char *name);
esp_err_t disable(const char *name);
bool is_enabled(const char *name);
size_t list(ModuleInfo *out, size_t max_count);
esp_err_t validate(char *buf, size_t len);

} // namespace app_modules
