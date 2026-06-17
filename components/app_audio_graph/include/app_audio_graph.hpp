#pragma once

#include <cstddef>

#include "esp_err.h"

namespace app_audio_graph {

static constexpr size_t MAX_PORTS = 32;
static constexpr size_t MAX_ROUTES = 64;

enum class PortDirection {
    SOURCE,
    SINK,
    PROCESSOR,
};

struct PortInfo {
    const char *name;
    PortDirection direction;
    bool enabled;
};

struct RouteInfo {
    const char *source;
    const char *sink;
    bool enabled;
};

esp_err_t register_port(const char *name, PortDirection direction);
esp_err_t set_port_enabled(const char *name, bool enabled);
esp_err_t connect(const char *source, const char *sink);
esp_err_t disconnect(const char *source, const char *sink);
size_t list_ports(PortInfo *out, size_t max_count);
size_t list_routes(RouteInfo *out, size_t max_count);
bool has_port(const char *name);
esp_err_t validate(char *buf, size_t len);
const char *direction_name(PortDirection direction);

} // namespace app_audio_graph
