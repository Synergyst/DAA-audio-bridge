#include "app_audio_graph.hpp"

#include <cstring>
#include <string>

namespace app_audio_graph {

struct Port {
    bool used = false;
    std::string name;
    PortDirection direction = PortDirection::SOURCE;
    bool enabled = false;
};

struct Route {
    bool used = false;
    std::string source;
    std::string sink;
    bool enabled = true;
};

static Port s_ports[MAX_PORTS];
static Route s_routes[MAX_ROUTES];

static Port *find_port(const char *name)
{
    if (!name) return nullptr;
    for (auto &port : s_ports) {
        if (port.used && port.name == name) return &port;
    }
    return nullptr;
}

esp_err_t register_port(const char *name, PortDirection direction)
{
    if (!name) return ESP_ERR_INVALID_ARG;
    Port *existing = find_port(name);
    if (existing) {
        existing->direction = direction;
        return ESP_OK;
    }
    for (auto &port : s_ports) {
        if (!port.used) {
            port.used = true;
            port.name = name;
            port.direction = direction;
            port.enabled = false;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t set_port_enabled(const char *name, bool enabled)
{
    Port *port = find_port(name);
    if (!port) return ESP_ERR_NOT_FOUND;
    port->enabled = enabled;
    return ESP_OK;
}

esp_err_t connect(const char *source, const char *sink)
{
    if (!find_port(source) || !find_port(sink)) return ESP_ERR_NOT_FOUND;
    for (const auto &route : s_routes) {
        if (route.used && route.source == source && route.sink == sink) return ESP_OK;
    }
    for (auto &route : s_routes) {
        if (!route.used) {
            route.used = true;
            route.source = source;
            route.sink = sink;
            route.enabled = true;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t disconnect(const char *source, const char *sink)
{
    for (auto &route : s_routes) {
        if (route.used && route.source == source && route.sink == sink) {
            route.used = false;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

size_t list_ports(PortInfo *out, size_t max_count)
{
    size_t total = 0;
    for (const auto &port : s_ports) {
        if (!port.used) continue;
        if (out && total < max_count) {
            out[total] = PortInfo{.name = port.name.c_str(), .direction = port.direction, .enabled = port.enabled};
        }
        ++total;
    }
    return total;
}

size_t list_routes(RouteInfo *out, size_t max_count)
{
    size_t total = 0;
    for (const auto &route : s_routes) {
        if (!route.used) continue;
        if (out && total < max_count) {
            out[total] = RouteInfo{.source = route.source.c_str(), .sink = route.sink.c_str(), .enabled = route.enabled};
        }
        ++total;
    }
    return total;
}

bool has_port(const char *name)
{
    return find_port(name) != nullptr;
}

esp_err_t validate(char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    size_t ports = 0;
    size_t enabled_ports = 0;
    size_t routes = 0;
    size_t enabled_routes = 0;
    size_t invalid_routes = 0;
    for (const auto &port : s_ports) {
        if (!port.used) continue;
        ++ports;
        if (port.enabled) ++enabled_ports;
    }
    for (const auto &route : s_routes) {
        if (!route.used) continue;
        ++routes;
        if (route.enabled) ++enabled_routes;
        if (!find_port(route.source.c_str()) || !find_port(route.sink.c_str())) ++invalid_routes;
    }
    snprintf(buf, len,
             "validation=pass\nports=%u\nenabled_ports=%u\nroutes=%u\nenabled_routes=%u\ninvalid_routes=%u\n",
             (unsigned)ports,
             (unsigned)enabled_ports,
             (unsigned)routes,
             (unsigned)enabled_routes,
             (unsigned)invalid_routes);
    return invalid_routes == 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

const char *direction_name(PortDirection direction)
{
    switch (direction) {
    case PortDirection::SOURCE: return "source";
    case PortDirection::SINK: return "sink";
    case PortDirection::PROCESSOR: return "processor";
    default: return "unknown";
    }
}

} // namespace app_audio_graph
