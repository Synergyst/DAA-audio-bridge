#include "app_audio_buffers.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace app_audio_buffers {

struct Tap {
    bool used = false;
    std::string name;
    int bus = -1;
    uint32_t read_index = 0;
    TapStats stats = {};
};

struct Bus {
    bool used = false;
    std::string name;
    Format format = {DEFAULT_SAMPLE_RATE, 1};
    size_t capacity_frames = 0;
    std::vector<sample_t> data;
    uint32_t write_index = 0;
    BusStats stats = {};
    Tap taps[MAX_TAPS_PER_BUS];
};

static Bus s_buses[MAX_BUSES];

static bool valid_bus(BusHandle bus)
{
    return bus >= 0 && static_cast<size_t>(bus) < MAX_BUSES && s_buses[bus].used;
}

esp_err_t create_bus(const char *name, Format format, size_t capacity_frames, BusHandle *out)
{
    if (!name || !out || format.channels == 0 || capacity_frames == 0) return ESP_ERR_INVALID_ARG;
    BusHandle existing = find_bus(name);
    if (existing >= 0) {
        *out = existing;
        return ESP_OK;
    }
    for (size_t i = 0; i < MAX_BUSES; ++i) {
        if (!s_buses[i].used) {
            s_buses[i].used = true;
            s_buses[i].name = name;
            s_buses[i].format = format;
            s_buses[i].capacity_frames = capacity_frames;
            s_buses[i].data.assign(capacity_frames * format.channels, 0);
            s_buses[i].write_index = 0;
            s_buses[i].stats = {};
            *out = static_cast<BusHandle>(i);
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

BusHandle find_bus(const char *name)
{
    if (!name) return -1;
    for (size_t i = 0; i < MAX_BUSES; ++i) {
        if (s_buses[i].used && s_buses[i].name == name) return static_cast<BusHandle>(i);
    }
    return -1;
}

esp_err_t write(BusHandle bus_h, const sample_t *samples, size_t frames)
{
    if (!valid_bus(bus_h) || !samples) return ESP_ERR_INVALID_ARG;
    Bus &bus = s_buses[bus_h];
    for (size_t f = 0; f < frames; ++f) {
        size_t dst_frame = bus.write_index % bus.capacity_frames;
        for (size_t ch = 0; ch < bus.format.channels; ++ch) {
            bus.data[dst_frame * bus.format.channels + ch] = samples[f * bus.format.channels + ch];
        }
        ++bus.write_index;
        ++bus.stats.frames_written;
        for (auto &tap : bus.taps) {
            if (tap.used && bus.write_index - tap.read_index > bus.capacity_frames) {
                tap.read_index = bus.write_index - bus.capacity_frames;
                ++tap.stats.frames_dropped;
                ++bus.stats.overruns;
            }
        }
    }
    return ESP_OK;
}

esp_err_t create_tap(BusHandle bus_h, const char *name, TapHandle *out)
{
    if (!valid_bus(bus_h) || !name || !out) return ESP_ERR_INVALID_ARG;
    Bus &bus = s_buses[bus_h];
    for (size_t i = 0; i < MAX_TAPS_PER_BUS; ++i) {
        if (!bus.taps[i].used) {
            bus.taps[i].used = true;
            bus.taps[i].name = name;
            bus.taps[i].bus = bus_h;
            bus.taps[i].read_index = bus.write_index;
            bus.taps[i].stats = {};
            *out = bus_h * 100 + static_cast<int>(i);
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t read(TapHandle tap_h, sample_t *samples, size_t max_frames, size_t *frames_read)
{
    if (!samples || !frames_read) return ESP_ERR_INVALID_ARG;
    int bus_h = tap_h / 100;
    int tap_i = tap_h % 100;
    if (!valid_bus(bus_h) || tap_i < 0 || tap_i >= static_cast<int>(MAX_TAPS_PER_BUS)) return ESP_ERR_INVALID_ARG;
    Bus &bus = s_buses[bus_h];
    Tap &tap = bus.taps[tap_i];
    if (!tap.used) return ESP_ERR_INVALID_ARG;
    uint32_t available = bus.write_index - tap.read_index;
    size_t to_read = std::min<size_t>(available, max_frames);
    for (size_t f = 0; f < to_read; ++f) {
        size_t src_frame = (tap.read_index + f) % bus.capacity_frames;
        for (size_t ch = 0; ch < bus.format.channels; ++ch) {
            samples[f * bus.format.channels + ch] = bus.data[src_frame * bus.format.channels + ch];
        }
    }
    tap.read_index += to_read;
    tap.stats.frames_read += to_read;
    *frames_read = to_read;
    return ESP_OK;
}

esp_err_t get_bus_stats(BusHandle bus, BusStats *out)
{
    if (!valid_bus(bus) || !out) return ESP_ERR_INVALID_ARG;
    *out = s_buses[bus].stats;
    return ESP_OK;
}

esp_err_t get_tap_stats(TapHandle tap, TapStats *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    int bus_h = tap / 100;
    int tap_i = tap % 100;
    if (!valid_bus(bus_h) || tap_i < 0 || tap_i >= static_cast<int>(MAX_TAPS_PER_BUS) || !s_buses[bus_h].taps[tap_i].used) return ESP_ERR_INVALID_ARG;
    *out = s_buses[bus_h].taps[tap_i].stats;
    return ESP_OK;
}

esp_err_t get_format(BusHandle bus, Format *out)
{
    if (!valid_bus(bus) || !out) return ESP_ERR_INVALID_ARG;
    *out = s_buses[bus].format;
    return ESP_OK;
}

size_t list_buses(const char **names, size_t max_count)
{
    size_t total = 0;
    for (const auto &bus : s_buses) {
        if (!bus.used) continue;
        if (names && total < max_count) names[total] = bus.name.c_str();
        ++total;
    }
    return total;
}

} // namespace app_audio_buffers
